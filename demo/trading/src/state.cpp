// td_state: the shard's state service, as primary or replica (README section 2).
//
// Primary (--role primary, or a replica that took over): one thread, one
// XBuffer for the shard. It applies the feed and nothing else on the hot
// path. How its replica follows it is the replica's choice (its hello):
//
//   - replay (the default): the gateway feeds the replica the same packets
//     and the replica applies them itself. The primary touches nothing and
//     encodes nothing; it sends the replica a snapshot when it attaches (a
//     key delta of the whole state), then once a second its digest at a
//     period's sequence number, which the replica compares with its own at
//     the same one (a drift check; a full pass over the state on both sides,
//     which a deployment runs once a minute, or between two replicas).
//   - delta: the primary touches what it changes and writes one delta per
//     period with XDeltaOptions::touched_only (only the touched blocks are
//     compared); every 1,000th carries the library's digest of the image.
//     For readers that do not run the book logic, state updates that are not
//     deterministic, or a replica of another version (a rolling upgrade).
//
// On SIGTERM it hands over. Replay: it asks the gateway for a mark, which
// the gateway sends right after its next packet to the primary and the
// replica, so both hold the state at the same sequence number; the primary
// sends its digest at the mark. Delta: its last delta and its digest. Then
// the replica takes over at once. A `fenced` frame from the gateway (a newer
// primary took the feed) ends it with exit status 3.
//
// Replica (--role replica, --replicate replay|delta): gets the primary's
// state (replay: the newest checkpoint, or the primary's snapshot when there
// is none the gateway can follow, then the feed from the gateway from that
// sequence number; delta: the deltas), and serves everyone else: it
// publishes the state into shared memory every 10 ms (XShmPublisher), writes
// a compact checkpoint every --checkpoint-ms (save_compact_into), and relays
// shared deltas to its subscribers (one encoding for all of them; a joiner
// gets a key delta of the same stream; a replaying replica touches what it
// applies for them). At its first state it prefaults it; a delta replica also
// makes a standby buffer of the same size and limit and prefaults it. When
// the primary's link closes, or nothing came from it for --failover-ms, it
// takes over: it gives up the shared memory region and its subscribers, and
// its state becomes the primary's. Replay: its own buffer, as it is (it is
// up to date with the feed; touches and delta tracking stop). Delta: a copy into the standby
// (clone_into, E1's way: the order-id index comes with it, no rebuild). Then
// it connects to the gateway with the next epoch and its sequence number;
// the gateway sends the gap.
//
// Exit status: 0 after the session's end or a handover, 3 when fenced, 1 on
// an error.
#include "td/book.hpp"
#include "td/checkpoints.hpp"
#include "td/link.hpp"
#include "xbuffer_receiver.hpp"
#include "xbuffer_shm_publish.hpp"

#include <cstdarg>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>

using namespace td;

namespace {

struct Config {
    std::string name;
    std::uint16_t port = 0;
    std::string peer_host, gw_host;
    std::uint16_t peer_port = 0, gw_port = 0;
    Replicate replicate = Replicate::replay;  // how this node follows its primary as a replica
    std::string shm;                          // shared memory region (replica)
    std::string checkpoints;                  // checkpoint directory (replica)
    std::uint64_t checkpoint_ns = 10000000000u;
    std::uint64_t failover_ns = 250000000u;
    std::uint64_t publish_ns = 10000000u;
    std::uint64_t check_every = 1000;  // periods: a digest compared by primary and replica (1 s)
    std::uint64_t audit_every = 1000;  // periods: the primary's state against the exchange's order set
};

// An accepted link: a replica (of this primary) or a subscriber (of this replica).
struct Peer {
    Conn conn;
    Role role = Role::subscriber;
    Replicate replicate = Replicate::replay;  // a replica: how it follows
    bool ready = false;
    std::string name;
    std::uint64_t close_by = 0;
};

struct Takeover {
    std::string reason;
    Replicate replicate = Replicate::replay;  // how this node followed the old primary
    std::uint64_t seq = 0;                    // the state's sequence number when it took over
    std::uint64_t started_ns = 0;             // when the old primary was last heard from
    std::uint64_t detected_ns = 0;            // when this node decided
    std::uint64_t promote_us = 0;             // the state made the primary's (replay: handed over; delta: cloned)
    std::uint64_t gap_packets = 0, gap_messages = 0;
    bool active = false;  // catching up from the gateway
};

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

class Node {
public:
    Node(Config cfg, Role role, StatsFile& stats) : cfg_(std::move(cfg)), stats_(stats), primary_(role == Role::primary) {}

    int run();

private:
    // ---- Both roles -----------------------------------------------------------------
    void log(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void accept_peers();
    void on_peer_frame(Peer& p, std::uint8_t type, std::span<const std::byte> body);
    void drop_closed_peers();
    void write_stats();
    void connect_gateway();  // as the primary (epoch) or as a replaying replica
    void on_gateway_frame(std::uint8_t type, std::span<const std::byte> body);

    // ---- Primary --------------------------------------------------------------------
    void on_feed(const FeedHead& h, std::span<const std::byte> batches);
    void send_delta(Peer& r, std::uint64_t period, std::uint64_t sent_ns, bool digest);
    void send_snapshot(Peer& r);
    Peer* replica() {
        for (auto& p : peers_)
            if (p->role == Role::replica && p->ready && !p->conn.closing) return p.get();
        return nullptr;
    }
    void start_handover();
    int hand_over(bool final_delta);
    int finish_end(const End& e);

    // ---- Replica --------------------------------------------------------------------
    XBuffer<ShardState>& held() { return rw_ ? rw_->state() : state_; }
    std::uint64_t held_seq() { return held().read([](const ShardState& s) { return s.seq; }); }
    void connect_primary();
    void on_primary_frame(std::uint8_t type, std::span<const std::byte> body);
    void on_replica_feed_frame(std::uint8_t type, std::span<const std::byte> body);
    bool start_from_checkpoint();
    void on_first_state();
    void restart_from_snapshot(const char* why);
    void note_digest(std::map<std::uint64_t, std::uint64_t>& side, std::uint64_t seq, std::uint64_t d);
    void try_handover();
    void try_end(bool deadline_passed);
    void finish_replica_end(const End& e, std::uint64_t d);
    void relay(const DeltaHead& dh);
    void publish(bool force);
    void checkpoint();
    void promote(const std::string& reason);

    Config cfg_;
    StatsFile& stats_;
    bool primary_;
    std::uint64_t epoch_ = 0;
    int listener_ = -1;
    std::vector<std::unique_ptr<Peer>> peers_;
    std::string scratch_;
    bool done_ = false;  // the session ended (or this node handed over)
    int exit_status_ = 0;

    // The gateway link: the primary's feed, or a replaying replica's.
    Conn gw_;
    bool gw_ready_ = false;
    std::uint64_t gw_retry_ns_ = 0;

    // Primary
    std::optional<StateWriter> writer_;
    XDeltaBaseline replica_base_;
    std::uint64_t last_to_replica_ns_ = 0;
    bool handing_over_ = false;  // replay: waiting for the gateway's mark
    std::uint64_t handover_deadline_ns_ = 0;
    Takeover takeover_;
    std::uint64_t periods_ = 0, audits_ok_ = 0, audits_bad_ = 0, deltas_ = 0, delta_bytes_ = 0;
    Samples apply_us_, encode_us_;

    // Replica
    Conn up_;
    bool up_ready_ = false;
    std::uint64_t up_retry_ns_ = 0, last_heard_ns_ = 0;
    XReceiver<XLink::server_peer> rx_{state_capacity()};
    XBuffer<ShardState> state_;      // delta: the state the deltas apply to (and the snapshot, at first)
    std::optional<StateWriter> rw_;  // replay: the state, changed by the feed
    XBuffer<ShardState> standby_;
    XDeltaCursor cursor_;
    bool have_state_ = false;
    std::optional<XShmPublisher<ShardState>> pub_;
    std::uint64_t pub_retry_ns_ = 0, last_publish_ns_ = 0, last_checkpoint_ns_ = 0;
    XDeltaBaseline sub_base_;
    std::uint64_t applied_ = 0, resyncs_ = 0, digests_checked_ = 0, checkpoints_ = 0, checkpoint_bytes_ = 0;
    std::uint64_t subscribers_served_ = 0, packets_replayed_ = 0, checks_ok_ = 0, checks_bad_ = 0;
    std::uint64_t start_gap_packets_ = 0;  // replay: the gateway's packets before the first live one
    bool start_live_ = false;
    std::map<std::uint64_t, std::uint64_t> mine_, theirs_;  // replay: digests by sequence number
    std::optional<Handover> handover_;                      // replay: compared at the mark
    std::optional<End> gw_end_, primary_end_;               // replay: the end, from both sides
    std::uint64_t end_deadline_ns_ = 0;
    std::string promote_reason_;  // a takeover decided while a link's frames were being read
    Samples lag_us_, replay_us_, relay_us_, publish_us_, checkpoint_us_;
    std::string end_check_ = "none";
    std::uint64_t takeovers_ = 0;
};

void Node::log(const char* fmt, ...) {
    std::printf("node %s: ", cfg_.name.c_str());
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
    std::fflush(stdout);
}

// ---- The loop ---------------------------------------------------------------------------

int Node::run() {
    listener_ = listen_tcp(cfg_.port);
    if (listener_ < 0) {
        log("cannot listen on port %u", unsigned(cfg_.port));
        return 1;
    }
    if (primary_) {
        epoch_ = 1;
        writer_.emplace(StateWriter::open_state(0));
        log("primary, epoch 1, schema version %d: state opened (%zu bytes reserved and prefaulted)", kSchemaVersion,
            writer_->state().get_size());
        connect_gateway();
    } else {
        log("replica of %s:%u, by %s, schema version %d", cfg_.peer_host.c_str(), unsigned(cfg_.peer_port),
            replicate_name(cfg_.replicate), kSchemaVersion);
        if (cfg_.replicate == Replicate::replay && !start_from_checkpoint())
            stats_.put("start_from", std::string("snapshot"));
    }

    while (!done_) {
        const std::uint64_t now = now_ns();
        if (term_requested()) {
            if (!primary_) {
                log("stopped");
                break;
            }
            if (!handing_over_) start_handover();
            if (done_) break;
        }
        if (stats_requested()) {
            write_stats();
            log("statistics written");
        }
        if (handing_over_ && now > handover_deadline_ns_) {
            log("no mark from the gateway: handing over at seq %llu", ull(writer_->seq()));
            exit_status_ = hand_over(false);
            break;
        }
        if (!gw_.open() && now >= gw_retry_ns_ &&
            (primary_ || (have_state_ && cfg_.replicate == Replicate::replay && !gw_end_)))
            connect_gateway();
        // A primary tells its replica it lives (a replaying replica hears
        // nothing else from it for a second).
        if (Peer* r = primary_ ? replica() : nullptr; r && now - last_to_replica_ns_ > 20000000u) {
            const DeltaHead dh{writer_->seq(), 0, 0, 0, 0};
            r->conn.send(f_heartbeat, {bytes_of(dh)});
            last_to_replica_ns_ = now;
        }
        if (!primary_ && !up_.open() && now >= up_retry_ns_) connect_primary();
        if (!primary_ && have_state_) {
            // Only a replica its primary accepted watches it (one that
            // started from a checkpoint may not have reached it yet).
            if (up_ready_ && now - last_heard_ns_ > cfg_.failover_ns) {
                promote("timeout");
                continue;
            }
            publish(false);
            if (now - last_checkpoint_ns_ >= cfg_.checkpoint_ns) checkpoint();
        }
        if (!primary_ && (gw_end_ || primary_end_)) try_end(now > end_deadline_ns_);
        if (done_) break;

        PollSet ps;
        const std::size_t li = ps.add(listener_);
        const std::size_t gi = ps.add(gw_.fd, gw_.want_write());
        const std::size_t ui = ps.add(up_.fd, up_.want_write());
        for (auto& p : peers_) ps.add(p->conn.fd, p->conn.want_write());
        if (!ps.wait(primary_ ? 10 : 1)) return 1;

        if (ps.readable(li)) accept_peers();
        // The gateway link: the feed (both roles), marks, the end.
        if (gw_.open() && ps.readable(gi)) {
            const bool alive = gw_.read_some();
            const bool was_primary = primary_;
            gw_.frames([&](std::uint8_t type, std::span<const std::byte> body) {
                on_gateway_frame(type, body);
                return !done_ && primary_ == was_primary && gw_.open() && promote_reason_.empty();
            });
            if (done_) break;
            if (primary_ == was_primary && gw_.open() && (!alive || gw_.bad)) {
                gw_.close();
                gw_ready_ = false;
                gw_retry_ns_ = now_ns() + 100000000u;
                log("the gateway link closed; reconnecting");
            }
        }
        if (gw_.open() && !gw_.flush()) gw_.close();
        // The replica's link to its primary.
        if (!primary_ && up_.open() && ps.readable(ui)) {
            const bool alive = up_.read_some();
            up_.frames([&](std::uint8_t type, std::span<const std::byte> body) {
                on_primary_frame(type, body);
                return !done_ && !primary_ && up_.open() && promote_reason_.empty();
            });
            if (done_) break;
            if (!primary_ && up_.open() && (!alive || up_.bad)) {
                up_.close();
                if (have_state_ && up_ready_) {
                    if (promote_reason_.empty()) promote_reason_ = "primary lost";
                } else {
                    up_ready_ = false;
                    up_retry_ns_ = now_ns() + 100000000u;
                }
            }
        }
        if (up_.open() && !up_.flush()) up_.close();
        if (!promote_reason_.empty()) {
            const std::string reason = std::move(promote_reason_);
            promote_reason_.clear();
            promote(reason);
            continue;
        }
        for (std::size_t i = 0; i < peers_.size(); ++i) {
            Peer& p = *peers_[i];
            if (ps.readable(i + 3) && p.conn.open()) {
                const bool alive = p.conn.read_some();
                p.conn.frames([&](std::uint8_t type, std::span<const std::byte> body) {
                    on_peer_frame(p, type, body);
                    return !p.conn.closing;
                });
                if (!alive || p.conn.bad) {
                    p.conn.closing = true;
                    p.conn.out.clear();
                    p.conn.out_sent = 0;
                }
            }
            if (p.conn.open() && !p.conn.flush()) p.conn.closing = true;
        }
        drop_closed_peers();
    }
    write_stats();
    return exit_status_;
}

void Node::accept_peers() {
    for (int fd; (fd = accept_tcp(listener_)) >= 0;) {
        auto p = std::make_unique<Peer>();
        p->conn.fd = fd;
        p->conn.max_frame = 1 << 16;
        peers_.push_back(std::move(p));
    }
}

void Node::drop_closed_peers() {
    for (std::size_t i = 0; i < peers_.size();) {
        Peer& p = *peers_[i];
        if (p.conn.closing && p.close_by == 0) p.close_by = now_ns() + 1000000000u;
        // A subscriber that stopped reading: 32 MiB queued.
        if (p.conn.out.size() - p.conn.out_sent > (std::size_t(32) << 20)) {
            log("%s stopped reading, dropped", p.name.c_str());
            p.conn.closing = true;
            p.close_by = 1;
        }
        if (!p.conn.open() || (p.conn.closing && (!p.conn.want_write() || now_ns() > p.close_by))) {
            if (p.ready) log("%s %s left", role_name(p.role), p.name.c_str());
            p.conn.close();
            peers_.erase(peers_.begin() + std::ptrdiff_t(i));
        } else {
            ++i;
        }
    }
}

// A replica of this primary, or a subscriber of this replica, says hello.
void Node::on_peer_frame(Peer& p, std::uint8_t type, std::span<const std::byte> body) {
    if (type == f_resync && p.ready && p.role == Role::replica) {
        replica_base_ = XDeltaBaseline();
        log("replica %s asked for a key delta", p.name.c_str());
        return;
    }
    if (type != f_hello || p.ready) {
        send_refuse(p.conn, "unexpected frame");
        return;
    }
    LinkHello h;
    std::string ack, why;
    if (!accept_hello<ShardState>(body, cfg_.name, h, ack, why)) {
        log("refused %s: %s", name_of(h.name).c_str(), why.c_str());
        send_refuse(p.conn, why);
        return;
    }
    p.name = name_of(h.name);
    p.role = Role(h.role);
    if (p.role == Role::replica) {
        if (!primary_) return send_refuse(p.conn, "not the primary");
        if (replica()) return send_refuse(p.conn, "a replica is attached");
        if (h.replicate != std::uint32_t(Replicate::replay) && h.replicate != std::uint32_t(Replicate::delta))
            return send_refuse(p.conn, "unknown replication method");
        p.replicate = Replicate(h.replicate);
        send_ack<ShardState>(p.conn, Role::primary, epoch_, writer_->seq(), cfg_.name, ack);
        p.ready = true;
        if (p.replicate == Replicate::delta) {
            // A new stream: its first delta is a key delta, and from now on
            // the writer touches what it changes.
            replica_base_ = XDeltaBaseline();
            send_delta(p, periods_, now_ns(), false);
            log("replica %s attached (delta): key delta of %zu bytes at seq %llu", p.name.c_str(), scratch_.size(),
                ull(writer_->seq()));
        } else if (h.seq == 0) {
            send_snapshot(p);
            log("replica %s attached (replay): snapshot of %zu bytes at seq %llu", p.name.c_str(), scratch_.size(),
                ull(writer_->seq()));
        } else {
            log("replica %s attached (replay): from its checkpoint at seq %llu", p.name.c_str(), ull(h.seq));
        }
        return;
    }
    if (p.role != Role::subscriber) return send_refuse(p.conn, "unknown role");
    if (primary_) return send_refuse(p.conn, "primary: subscribe to a replica");
    if (!have_state_) return send_refuse(p.conn, "no state yet");
    const std::uint64_t seq = held_seq();
    send_ack<ShardState>(p.conn, Role::replica, epoch_, seq, cfg_.name, ack);
    // The joiner's key delta: the shared stream's recorded state, so that it
    // takes the stream's next delta with everyone else.
    std::string key;
    if (sub_base_.empty()) {
        XDeltaOptions o;
        o.touched_only = true;
        (void)held().save_delta_into(key, sub_base_, o);
    } else {
        sub_base_.key_delta_into(key);
    }
    DeltaHead dh{seq, 0, now_ns(), 1, 0};
    p.conn.send(f_delta, {bytes_of(dh), key});
    p.ready = true;
    ++subscribers_served_;
    log("subscriber %s joined: key delta of %zu bytes", p.name.c_str(), key.size());
}

// ---- The gateway link -------------------------------------------------------------------

void Node::connect_gateway() {
    gw_.close();
    gw_ready_ = false;
    gw_.fd = connect_tcp(cfg_.gw_host, cfg_.gw_port);
    if (gw_.fd < 0) {
        gw_retry_ns_ = now_ns() + 100000000u;
        return;
    }
    gw_.max_frame = std::size_t(1) << 20;
    if (primary_)
        send_hello<OrderUpdate, Fill>(gw_, Role::primary, epoch_, writer_->seq(), cfg_.name);
    else
        send_hello<OrderUpdate, Fill>(gw_, Role::replica, 0, held_seq(), cfg_.name);
}

void Node::on_gateway_frame(std::uint8_t type, std::span<const std::byte> body) {
    if (!primary_) return on_replica_feed_frame(type, body);
    switch (type) {
        case f_ack: {
            LinkAck a;
            std::string why;
            if (!read_ack<OrderUpdate, Fill>(body, a, why)) {
                log("gateway: %s", why.c_str());
                gw_.close();
                gw_retry_ns_ = now_ns() + 1000000000u;
                return;
            }
            gw_ready_ = true;
            log("primary, epoch %llu: the gateway feeds this node from seq %llu", ull(epoch_), ull(writer_->seq()));
            return;
        }
        case f_feed: {
            FeedHead h;
            if (!gw_ready_ || !read_head(body, h)) break;
            on_feed(h, after_head<FeedHead>(body));
            return;
        }
        case f_mark: {
            Mark m;
            if (!read_head(body, m)) break;
            if (!handing_over_) return;  // another node's handover
            exit_status_ = hand_over(false);
            done_ = true;
            return;
        }
        case f_end: {
            End e;
            if (!read_head(body, e)) break;
            exit_status_ = finish_end(e);
            done_ = true;
            return;
        }
        case f_fenced: {
            Fenced f{};
            (void)read_head(body, f);
            log("FENCED: epoch %llu has the feed; this primary (epoch %llu) stops", ull(f.epoch), ull(epoch_));
            stats_.put("fenced", std::uint64_t(1));
            exit_status_ = 3;
            done_ = true;
            return;
        }
        case f_refuse:
            log("the gateway refused: %.*s", int(body.size()), reinterpret_cast<const char*>(body.data()));
            gw_.close();
            gw_retry_ns_ = now_ns() + 1000000000u;
            return;
        default: break;
    }
    log("unexpected frame %u from the gateway", unsigned(type));
    gw_.close();
    gw_retry_ns_ = now_ns() + 100000000u;
}

// ---- Primary ----------------------------------------------------------------------------

void Node::on_feed(const FeedHead& h, std::span<const std::byte> batches) {
    Peer* r = replica();
    // Touches only for a delta replica: a replaying one gets the feed itself.
    writer_->set_touching(r && r->replicate == Replicate::delta);
    const std::uint64_t t0 = now_ns();
    if (!writer_->apply(batches)) log("the state recorded a failure: %s", to_string(writer_->state().error()));
    apply_us_.add(double(now_ns() - t0) / 1000.0);
    ++periods_;
    if (h.replay) {
        ++takeover_.gap_packets;
        takeover_.gap_messages += h.messages;
    } else if (takeover_.active) {
        // The first live packet: caught up. The state must be the exchange's.
        takeover_.active = false;
        const std::uint64_t now = now_ns();
        const bool same = writer_->state().read([](const ShardState& s) { return order_set(s); }) == h.ref;
        (same ? audits_ok_ : audits_bad_) += 1;
        const double detect_ms = double(takeover_.detected_ns - takeover_.started_ns) / 1e6;
        const double total_ms = double(now - takeover_.started_ns) / 1e6;
        const double catch_ms = double(now - takeover_.detected_ns) / 1e6 - double(takeover_.promote_us) / 1e3;
        const std::string k = "takeover" + std::to_string(takeovers_) + "_";
        stats_.put(k + "reason", takeover_.reason);
        stats_.put(k + "replicate", std::string(replicate_name(takeover_.replicate)));
        stats_.put(k + "seq", takeover_.seq);
        stats_.put(k + "detect_ms", detect_ms);
        stats_.put(k + "promote_ms", double(takeover_.promote_us) / 1e3);
        stats_.put(k + "catch_up_ms", catch_ms);
        stats_.put(k + "total_ms", total_ms);
        stats_.put(k + "gap_packets", takeover_.gap_packets);
        stats_.put(k + "gap_messages", takeover_.gap_messages);
        stats_.put(k + "state_matches_exchange", std::string(same ? "yes" : "NO"));
        write_stats();
        log("TAKEOVER reason=%s replicate=%s seq=%llu detect_ms=%.2f promote_ms=%.3f gap_packets=%llu "
            "gap_messages=%llu catch_up_ms=%.2f total_ms=%.2f state_matches_exchange=%s",
            takeover_.reason.c_str(), replicate_name(takeover_.replicate), ull(takeover_.seq), detect_ms,
            double(takeover_.promote_us) / 1e3, ull(takeover_.gap_packets), ull(takeover_.gap_messages), catch_ms,
            total_ms, same ? "yes" : "NO");
    } else if (h.period % cfg_.audit_every == 0) {
        const bool same = writer_->state().read([](const ShardState& s) { return order_set(s); }) == h.ref;
        (same ? audits_ok_ : audits_bad_) += 1;
        if (!same) log("AUDIT MISMATCH at period %llu", ull(h.period));
    }
    if (!r) return;
    const bool check = h.period % cfg_.check_every == 0;
    if (r->replicate == Replicate::delta) {
        send_delta(*r, h.period, h.sent_ns, check);
    } else if (check) {
        const Check c{writer_->seq(), h.period, writer_->state().read([](const ShardState& s) { return digest(s); })};
        r->conn.send(f_check, {bytes_of(c)});
        last_to_replica_ns_ = now_ns();
    }
}

void Node::send_delta(Peer& r, std::uint64_t period, std::uint64_t sent_ns, bool digest) {
    const std::uint64_t t0 = now_ns();
    const XDeltaStats st = writer_->delta_into(scratch_, replica_base_, digest);
    encode_us_.add(double(now_ns() - t0) / 1000.0);
    DeltaHead dh{writer_->seq(), period, sent_ns, st.key ? 1u : 0u, digest ? 1u : 0u};
    last_to_replica_ns_ = now_ns();
    if (st.empty) {
        r.conn.send(f_heartbeat, {bytes_of(dh)});
        return;
    }
    r.conn.send(f_delta, {bytes_of(dh), scratch_});
    ++deltas_;
    delta_bytes_ += scratch_.size();
}

// A replaying replica's start: the whole state as a key delta, once. It
// compares everything (no touches needed) and costs one pass over the image.
void Node::send_snapshot(Peer& r) {
    XDeltaBaseline once;
    (void)writer_->state().save_delta_into(scratch_, once, XDeltaOptions{});
    const DeltaHead dh{writer_->seq(), periods_, now_ns(), 1u, 0u};
    r.conn.send(f_delta, {bytes_of(dh), scratch_});
    last_to_replica_ns_ = now_ns();
}

// SIGTERM on the primary: a controlled handover to the replica (an upgrade,
// a host move). Replay: ask the gateway for a mark first (the handover
// happens at the mark, on_gateway_frame); delta: at once.
void Node::start_handover() {
    Peer* r = replica();
    if (r && r->replicate == Replicate::replay && gw_.open() && gw_ready_) {
        gw_.send(f_handover, {});
        handing_over_ = true;
        handover_deadline_ns_ = now_ns() + 1000000000u;
        log("handing over: the gateway marks its next packet");
        return;
    }
    exit_status_ = hand_over(r && r->replicate == Replicate::delta);
    done_ = true;
}

// No feed after this point: the last delta (delta), then the state's digest,
// which the replica compares before it takes over.
int Node::hand_over(bool final_delta) {
    gw_.close();
    Peer* r = replica();
    if (!r) {
        log("stopped (no replica to hand over to)");
        write_stats();
        return 0;
    }
    const std::uint64_t seq = writer_->seq();
    if (final_delta) send_delta(*r, periods_, now_ns(), true);
    const Handover ho{seq, writer_->state().read([](const ShardState& s) { return digest(s); }), epoch_};
    r->conn.send(f_handover, {bytes_of(ho)});
    const bool sent = r->conn.flush_all(2000);
    // Wait for the replica to close the link: it took over.
    const std::uint64_t until = now_ns() + 2000000000u;
    while (sent && r->conn.open() && now_ns() < until) {
        PollSet ps;
        ps.add(r->conn.fd);
        (void)ps.wait(10);
        if (ps.readable(0) && !r->conn.read_some()) break;
    }
    log("HANDOVER to %s at seq %llu (%s, digest %s)", r->name.c_str(), ull(seq), replicate_name(r->replicate),
        hex64(ho.digest).c_str());
    stats_.put("handover_seq", seq);
    write_stats();
    return 0;
}

// The gateway ended the session: the state must be the exchange's; the
// replica gets the state's digest (delta: after the last delta).
int Node::finish_end(const End& e) {
    const std::uint64_t seq = writer_->seq();
    const bool same = seq == e.seq &&
                      writer_->state().read([](const ShardState& s) { return order_set(s); }) == e.ref;
    end_check_ = same ? "ok" : "MISMATCH";
    const std::uint64_t d = writer_->state().read([](const ShardState& s) { return digest(s); });
    log("END at seq %llu: state %s the exchange's order set (digest %s)", ull(seq),
        same ? "equals" : "DIFFERS FROM", hex64(d).c_str());
    stats_.put("end_digest", hex64(d));
    if (Peer* r = replica()) {
        if (r->replicate == Replicate::delta) send_delta(*r, periods_, now_ns(), true);
        const End out{seq, e.ref, d, epoch_};
        r->conn.send(f_end, {bytes_of(out)});
        r->conn.closing = true;
        (void)r->conn.flush_all(2000);
    }
    return same ? 0 : 1;
}

// ---- Replica ----------------------------------------------------------------------------

void Node::connect_primary() {
    up_.close();
    up_ready_ = false;
    up_.fd = connect_tcp(cfg_.peer_host, cfg_.peer_port);
    if (up_.fd < 0) {
        up_retry_ns_ = now_ns() + 100000000u;
        return;
    }
    up_.max_frame = std::size_t(64) << 20;
    // A replaying replica that has a state (a checkpoint) needs no snapshot.
    send_hello<ShardState>(up_, Role::replica, 0, have_state_ ? held_seq() : 0, cfg_.name, cfg_.replicate);
}

void Node::on_primary_frame(std::uint8_t type, std::span<const std::byte> body) {
    last_heard_ns_ = now_ns();
    const bool replay = cfg_.replicate == Replicate::replay;
    switch (type) {
        case f_ack: {
            LinkAck a;
            std::string why;
            if (!read_ack<ShardState>(body, a, why)) {
                log("primary: %s", why.c_str());
                up_.close();
                up_retry_ns_ = now_ns() + 1000000000u;
                return;
            }
            epoch_ = a.epoch;
            up_ready_ = true;
            log("replica of %s (epoch %llu)", name_of(a.name).c_str(), ull(epoch_));
            return;
        }
        case f_delta: {
            DeltaHead dh;
            if (!up_ready_ || !read_head(body, dh)) break;
            if (replay && have_state_) break;  // a replaying replica gets one snapshot
            const XStatus r = rx_.apply_delta(state_, after_head<DeltaHead>(body), cursor_);
            if (!r) {
                ++resyncs_;
                log("delta refused (%s): asking for a key delta", r.error().message.c_str());
                cursor_.clear();
                up_.send(f_resync, {});
                return;
            }
            if (replay) {
                // The snapshot: from now on the feed changes the state, and
                // the writer touches what it applies for the subscribers.
                rw_.emplace(std::move(state_));
                rw_->set_touching(true);
                state_ = XBuffer<ShardState>();
                on_first_state();
                stats_.put("start_from", std::string("snapshot"));
                stats_.put("start_seq", dh.seq);
                connect_gateway();
                return;
            }
            ++applied_;
            if (dh.digest) ++digests_checked_;  // the image equals the primary's byte for byte
            if (dh.sent_ns && !dh.key) lag_us_.add(double(now_ns() - dh.sent_ns) / 1000.0);
            if (!have_state_) on_first_state();
            relay(dh);
            return;
        }
        case f_heartbeat: return;
        case f_check: {
            Check c;
            if (!read_head(body, c)) break;
            note_digest(theirs_, c.seq, c.digest);
            return;
        }
        case f_handover: {
            Handover ho;
            if (!read_head(body, ho)) break;
            handover_ = ho;
            if (replay) return try_handover();
            // Delta: the last delta came first; the state is the primary's now.
            const std::uint64_t d = held().read([](const ShardState& s) { return digest(s); });
            const bool same = d == ho.digest && held_seq() == ho.seq;
            stats_.put("handover_check", std::string(same ? "ok" : "MISMATCH"));
            log("HANDOVER received at seq %llu: digest %s", ull(ho.seq), same ? "equal" : "DIFFERS");
            handover_.reset();
            promote_reason_ = "handover";
            return;
        }
        case f_end: {
            End e;
            if (!read_head(body, e)) break;
            if (replay) {
                primary_end_ = e;
                if (!end_deadline_ns_) end_deadline_ns_ = now_ns() + 2000000000u;
                return try_end(false);
            }
            finish_replica_end(e, held().read([](const ShardState& s) { return digest(s); }));
            return;
        }
        case f_refuse:
            log("the primary refused: %.*s", int(body.size()), reinterpret_cast<const char*>(body.data()));
            up_.close();
            up_retry_ns_ = now_ns() + 500000000u;
            return;
        default: break;
    }
    log("unexpected frame %u from the primary", unsigned(type));
    up_.close();
    up_retry_ns_ = now_ns() + 100000000u;
}

// A replaying replica's feed: the same packets as the primary's, applied
// with the same code; a digest at every check period, and at a mark.
void Node::on_replica_feed_frame(std::uint8_t type, std::span<const std::byte> body) {
    switch (type) {
        case f_ack: {
            LinkAck a;
            std::string why;
            if (!read_ack<OrderUpdate, Fill>(body, a, why)) {
                log("gateway: %s", why.c_str());
                gw_.close();
                gw_retry_ns_ = now_ns() + 1000000000u;
                return;
            }
            gw_ready_ = true;
            log("replica: the gateway feeds this node from seq %llu", ull(held_seq()));
            return;
        }
        case f_feed: {
            FeedHead h;
            if (!gw_ready_ || !rw_ || !read_head(body, h)) break;
            const std::uint64_t t0 = now_ns();
            if (!rw_->apply(after_head<FeedHead>(body))) log("the state recorded a failure");
            const std::uint64_t t1 = now_ns();
            replay_us_.add(double(t1 - t0) / 1000.0);
            if (!h.replay) lag_us_.add(double(t1 - h.sent_ns) / 1000.0);
            ++packets_replayed_;
            if (!start_live_) {
                if (h.replay) {
                    ++start_gap_packets_;
                } else {
                    start_live_ = true;
                    stats_.put("start_gap_packets", start_gap_packets_);
                    log("caught up with the feed: %llu packets of gap replayed", ull(start_gap_packets_));
                }
            }
            const bool check = h.period % cfg_.check_every == 0;
            if (check) note_digest(mine_, rw_->seq(), rw_->state().read([](const ShardState& s) { return digest(s); }));
            relay(DeltaHead{rw_->seq(), h.period, h.sent_ns, 0, check ? 1u : 0u});
            try_handover();
            return;
        }
        case f_mark: {
            Mark m;
            if (!read_head(body, m) || !rw_) break;
            if (rw_->seq() == m.seq)
                note_digest(mine_, m.seq, rw_->state().read([](const ShardState& s) { return digest(s); }));
            try_handover();
            return;
        }
        case f_end: {
            End e;
            if (!read_head(body, e) || !rw_) break;
            gw_end_ = e;
            if (!end_deadline_ns_) end_deadline_ns_ = now_ns() + 2000000000u;
            gw_.close();
            return try_end(false);
        }
        case f_refuse: {
            const std::string why(reinterpret_cast<const char*>(body.data()), body.size());
            log("the gateway refused: %s", why.c_str());
            gw_.close();
            gw_retry_ns_ = now_ns() + 1000000000u;
            if (why.find("gap too old") != std::string::npos) restart_from_snapshot("the feed's gap is too old");
            return;
        }
        default: break;
    }
    log("unexpected frame %u from the gateway", unsigned(type));
    gw_.close();
    gw_retry_ns_ = now_ns() + 100000000u;
}

// A replaying replica that cannot get the packets after its state any more
// starts again from the primary's snapshot.
void Node::restart_from_snapshot(const char* why) {
    log("%s: starting again from the primary's snapshot", why);
    rw_.reset();
    state_ = XBuffer<ShardState>();
    cursor_.clear();
    have_state_ = false;
    start_live_ = false;
    start_gap_packets_ = 0;
    mine_.clear();
    theirs_.clear();
    pub_.reset();
    up_.close();
    up_retry_ns_ = now_ns() + 100000000u;
}

// The drift check: the primary's digest and this replica's at the same
// sequence number, whichever arrives second compares.
// This replica's digests stay a while (a handover compares at a mark); the
// primary's are dropped once compared.
void Node::note_digest(std::map<std::uint64_t, std::uint64_t>& side, std::uint64_t seq, std::uint64_t d) {
    const bool own = &side == &mine_;
    auto& other = own ? theirs_ : mine_;
    bool compared = false;
    if (auto it = other.find(seq); it != other.end()) {
        compared = true;
        if (it->second == d) {
            ++checks_ok_;
        } else {
            ++checks_bad_;
            log("DRIFT at seq %llu: the primary's digest differs from this replica's", ull(seq));
        }
        if (own) other.erase(it);
    }
    if (own || !compared) side[seq] = d;
    while (side.size() > 16) side.erase(side.begin());
}

// Replay: the handover is compared at the gateway's mark, which both the
// primary and this replica got right after the same packet.
void Node::try_handover() {
    if (!handover_ || !rw_) return;
    const Handover ho = *handover_;
    const std::uint64_t seq = rw_->seq();
    std::optional<std::uint64_t> mine;
    if (auto it = mine_.find(ho.seq); it != mine_.end()) mine = it->second;
    else if (seq == ho.seq) mine = rw_->state().read([](const ShardState& s) { return digest(s); });
    else if (seq < ho.seq) return;  // the mark comes after the next packet
    const std::string check = !mine ? "passed" : *mine == ho.digest ? "ok" : "MISMATCH";
    stats_.put("handover_check", check);
    log("HANDOVER received at seq %llu (this replica at %llu): digest %s", ull(ho.seq), ull(seq),
        check == "ok" ? "equal" : check == "passed" ? "not compared (the mark was missed)" : "DIFFERS");
    handover_.reset();
    promote_reason_ = "handover";
}

// Replay: the end comes from the gateway (this replica's state against the
// exchange's) and from the primary (its digest); both are compared.
void Node::try_end(bool deadline_passed) {
    if (!gw_end_ || (!primary_end_ && !deadline_passed)) {
        if (deadline_passed && !gw_end_ && primary_end_) {
            log("END: no end from the gateway");
            end_check_ = "MISMATCH";
            exit_status_ = 1;
            done_ = true;
        }
        return;
    }
    const End e = *gw_end_;
    std::uint64_t d = 0;
    const bool exchange = held().read([&](const ShardState& s) {
        d = digest(s);
        return s.seq == e.seq && order_set(s) == e.ref;
    });
    const bool primary = primary_end_ && primary_end_->seq == e.seq && primary_end_->digest == d;
    log("END at seq %llu: state %s the exchange's order set, digest %s the primary's", ull(e.seq),
        exchange ? "equals" : "DIFFERS FROM", primary ? "equals" : primary_end_ ? "DIFFERS FROM" : "not compared with");
    end_check_ = exchange && primary ? "ok" : "MISMATCH";
    finish_replica_end(e, d);
}

void Node::finish_replica_end(const End& e, std::uint64_t d) {
    if (cfg_.replicate == Replicate::delta) {
        end_check_ = d == e.digest ? "ok" : "MISMATCH";
        log("END at seq %llu: digest %s the primary's", ull(e.seq), d == e.digest ? "equals" : "DIFFERS FROM");
    }
    publish(true);
    checkpoint();
    const End out{e.seq, e.ref, d, e.epoch};
    for (auto& p : peers_)
        if (p->ready && p->role == Role::subscriber) {
            p->conn.send(f_end, {bytes_of(out)});
            p->conn.closing = true;
            (void)p->conn.flush_all(2000);
        }
    pub_.reset();
    (void)XShmPublisher<ShardState>::remove(cfg_.shm);
    exit_status_ = end_check_ == "ok" ? 0 : 1;
    done_ = true;
}

// The first state (the snapshot or the first key delta): the standby it
// takes over into and the services it runs, all set up before they are needed.
void Node::on_first_state() {
    have_state_ = true;
    held().prefault();
    if (cfg_.replicate == Replicate::delta) {
        standby_ = XBuffer<ShardState>::create(held().get_size(), state_capacity());
        standby_.prefault();
    }
    last_checkpoint_ns_ = last_publish_ns_ = now_ns();
    log("REPLICA READY at seq %llu (%s): state %zu bytes%s", ull(held_seq()), replicate_name(cfg_.replicate),
        held().get_size(), cfg_.replicate == Replicate::delta ? ", standby prefaulted" : "");
    publish(true);
}

// A replaying replica starts from the newest checkpoint: the compact wire,
// the worst day's room reserved again, the pages made resident; the gateway
// then sends the packets after it (it keeps more than a checkpoint interval
// of them). False: no checkpoint, so it asks the primary for a snapshot.
bool Node::start_from_checkpoint() {
    if (cfg_.checkpoints.empty()) return false;
    const auto all = read_manifest(cfg_.checkpoints);
    if (all.empty()) return false;
    const Checkpoint& c = all.rbegin()->second;
    const std::uint64_t t0 = now_ns();
    XBuffer<ShardState> buf;
    if (!load_checkpoint(cfg_.checkpoints, c, buf)) {
        log("checkpoint %s does not load", c.file.c_str());
        return false;
    }
    (void)buf.edit([](ShardState& s) { StateWriter::reserve_worst_day(s); });
    rw_.emplace(std::move(buf));
    rw_->set_touching(true);
    on_first_state();
    const double ms = double(now_ns() - t0) / 1e6;
    log("started from checkpoint %s (seq %llu) in %.2f ms", c.file.c_str(), ull(c.seq), ms);
    stats_.put("start_from", std::string("checkpoint"));
    stats_.put("start_seq", c.seq);
    stats_.put("start_ms", ms);
    return true;
}

// The subscribers' shared delta: one encoding of what this period changed,
// sent to every subscriber. The replica's buffer has the blocks to compare
// as touches: the blocks each applied delta wrote (delta), or the writer's
// touches as it replays the feed (replay).
void Node::relay(const DeltaHead& dh) {
    bool any = false;
    for (auto& p : peers_)
        if (p->ready && p->role == Role::subscriber && !p->conn.closing) any = true;
    if (!any) return;
    const std::uint64_t t0 = now_ns();
    XDeltaOptions o;
    o.touched_only = true;
    o.digest = dh.digest != 0;
    const XDeltaStats st = held().save_delta_into(scratch_, sub_base_, o);
    relay_us_.add(double(now_ns() - t0) / 1000.0);
    if (st.empty) return;
    const DeltaHead out{dh.seq, dh.period, dh.sent_ns, st.key ? 1u : 0u, dh.digest};
    for (auto& p : peers_)
        if (p->ready && p->role == Role::subscriber && !p->conn.closing) p->conn.send(f_delta, {bytes_of(out), scratch_});
}

void Node::publish(bool force) {
    if (cfg_.shm.empty() || !have_state_) return;
    const std::uint64_t now = now_ns();
    if (!pub_) {
        if (now < pub_retry_ns_) return;
        if (auto created = XShmPublisher<ShardState>::create(cfg_.shm, XShmOptions{3, 16, std::size_t(4) << 20}))
            pub_.emplace(std::move(*created));
        else if (auto taken = XShmPublisher<ShardState>::open(cfg_.shm))
            pub_.emplace(std::move(*taken));
        if (!pub_) {
            pub_retry_ns_ = now + 100000000u;  // the old writer still runs
            return;
        }
        log("shared memory %s: this replica is its writer", cfg_.shm.c_str());
        force = true;
    }
    if (!force && now - last_publish_ns_ < cfg_.publish_ns) return;
    last_publish_ns_ = now;
    const auto r = pub_->publish(held());
    publish_us_.add(double(now_ns() - now) / 1000.0);
    if (!r) log("publication failed: %s", r.error().message.c_str());
}

// A compact checkpoint (V3): the live objects only, written to a temporary
// file and renamed, and a manifest line with its digest for the replay tool.
void Node::checkpoint() {
    if (cfg_.checkpoints.empty() || !have_state_) return;
    const std::uint64_t t0 = now_ns();
    last_checkpoint_ns_ = t0;
    held().save_compact_into(scratch_);
    const std::uint64_t seq = held_seq();
    const std::uint64_t d = held().read([](const ShardState& s) { return digest(s); });
    char name[64];
    std::snprintf(name, sizeof name, "ckpt-%020llu.xb", ull(seq));
    const std::string path = cfg_.checkpoints + "/" + name, tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f || std::fwrite(scratch_.data(), 1, scratch_.size(), f) != scratch_.size() || std::fclose(f) != 0 ||
        std::rename(tmp.c_str(), path.c_str()) != 0) {
        log("checkpoint %s not written", path.c_str());
        return;
    }
    const std::uint64_t us = (now_ns() - t0) / 1000u;
    if (std::FILE* m = std::fopen((cfg_.checkpoints + "/manifest.tsv").c_str(), "a")) {
        std::fprintf(m, "%llu\t%s\t%s\t%zu\t%llu\t%s\n", ull(seq), hex64(d).c_str(), name, scratch_.size(), ull(us),
                     cfg_.name.c_str());
        std::fclose(m);
    }
    checkpoint_us_.add(double(us));
    ++checkpoints_;
    checkpoint_bytes_ = scratch_.size();
    log("checkpoint %s: %zu bytes in %.2f ms", name, scratch_.size(), double(us) / 1000.0);
}

// The takeover: this replica becomes the primary.
void Node::promote(const std::string& reason) {
    takeover_ = Takeover{};
    takeover_.reason = reason;
    takeover_.replicate = cfg_.replicate;
    takeover_.started_ns = last_heard_ns_;
    takeover_.detected_ns = now_ns();
    takeover_.seq = held_seq();
    // Readers and subscribers go to the next replica: give up the region
    // (the next replica takes it over) and refuse the subscribers.
    pub_.reset();
    for (auto& p : peers_)
        if (p->role == Role::subscriber) send_refuse(p->conn, "promoted: this node is the primary now");
    up_.close();
    // Replay: the replica's own buffer, up to date with the feed, becomes the
    // primary's (no copy; touches stop, and so does its delta tracking: the
    // touch log it kept for its subscribers would otherwise go on recording
    // what the primary writes, XIdIndex's and the allocator's writes included,
    // with no delta to end a period). Delta: a copy into the standby made and
    // prefaulted at the first state (clone_into; a copy has no touch log).
    const std::uint64_t t0 = now_ns();
    if (rw_) {
        writer_.emplace(std::move(rw_->state()));
        writer_->state().stop_delta_tracking();
    } else {
        const XStatus copied = state_.try_clone_into(standby_);
        if (!copied) {
            log("takeover failed: %s", copied.error().message.c_str());
            exit_status_ = 1;
            done_ = true;
            return;
        }
        writer_.emplace(std::move(standby_));
    }
    writer_->set_touching(false);
    takeover_.promote_us = (now_ns() - t0) / 1000u;
    rw_.reset();
    state_ = XBuffer<ShardState>();
    cursor_.clear();
    have_state_ = false;
    handover_.reset();
    primary_ = true;
    ++epoch_;
    ++takeovers_;
    takeover_.active = true;
    log("taking over (%s) at seq %llu: %s in %.3f ms, epoch %llu", reason.c_str(), ull(takeover_.seq),
        takeover_.replicate == Replicate::replay ? "the replica's buffer handed over" : "state cloned into the standby",
        double(takeover_.promote_us) / 1e3, ull(epoch_));
    connect_gateway();  // closes the replica's feed link and connects as the primary
}

void Node::write_stats() {
    stats_.put("name", cfg_.name);
    stats_.put("role", std::string(primary_ ? "primary" : "replica"));
    stats_.put("replicate", std::string(replicate_name(cfg_.replicate)));
    stats_.put("epoch", epoch_);
    stats_.put("takeovers", takeovers_);
    stats_.put("end_check", end_check_);
    if (writer_) {
        stats_.put("seq", writer_->seq());
        stats_.put("periods", periods_);
        stats_.put("apply_us_p50", apply_us_.percentile(0.5));
        stats_.put("apply_us_p99", apply_us_.percentile(0.99));
        stats_.put("encode_us_p50", encode_us_.percentile(0.5));
        stats_.put("encode_us_p99", encode_us_.percentile(0.99));
        stats_.put("deltas", deltas_);
        stats_.put("delta_bytes_avg", deltas_ ? delta_bytes_ / deltas_ : 0);
        stats_.put("audits_ok", audits_ok_);
        stats_.put("audits_bad", audits_bad_);
        stats_.put("unknown_orders", std::uint64_t(writer_->unknown_orders()));
        stats_.put("refused", std::uint64_t(writer_->refused()));
        stats_.put("index_growths", std::uint64_t(writer_->index_growths()));
    }
    stats_.put("deltas_applied", applied_);
    stats_.put("resyncs", resyncs_);
    stats_.put("digests_checked", digests_checked_);
    stats_.put("packets_replayed", packets_replayed_);
    stats_.put("replay_us_p50", replay_us_.percentile(0.5));
    stats_.put("replay_us_p99", replay_us_.percentile(0.99));
    stats_.put("checks_ok", checks_ok_);
    stats_.put("checks_bad", checks_bad_);
    stats_.put("lag_us_p50", lag_us_.percentile(0.5));
    stats_.put("lag_us_p99", lag_us_.percentile(0.99));
    stats_.put("relay_us_p99", relay_us_.percentile(0.99));
    stats_.put("publications", std::uint64_t(publish_us_.count()));
    stats_.put("publish_us_p50", publish_us_.percentile(0.5));
    stats_.put("publish_us_p99", publish_us_.percentile(0.99));
    stats_.put("checkpoints", checkpoints_);
    stats_.put("checkpoint_bytes", checkpoint_bytes_);
    stats_.put("checkpoint_us_max", checkpoint_us_.max());
    stats_.put("subscribers_served", subscribers_served_);
    stats_.put("schema", std::uint64_t(kSchemaVersion));
    // The rolling upgrade's checks (README section 5): version 2's field on its
    // own, and in a version-1 node, the quotes holding bytes in their spare.
    if (XBuffer<ShardState>* state = writer_ ? &writer_->state() : have_state_ ? &held() : nullptr) {
#if TD_SCHEMA_V2
        stats_.put("trades", state->read([](const ShardState& s) { return trades(s); }));
#else
        stats_.put("spare_quotes", state->read([](const ShardState& s) { return quotes_with_spare_bytes(s); }));
#endif
    }
    stats_.write();
}

}  // namespace

int main(int argc, char** argv) {
    const Args args(argc, argv);
    Config cfg;
    cfg.name = args.str("name", "A");
    cfg.port = std::uint16_t(args.num("port", 7401));
    if (!parse_host_port(args.str("peer", "127.0.0.1:7402"), cfg.peer_host, cfg.peer_port) ||
        !parse_host_port(args.str("gateway", "127.0.0.1:7400"), cfg.gw_host, cfg.gw_port)) {
        std::fprintf(stderr, "td_state: --peer and --gateway are host:port\n");
        return 2;
    }
    cfg.shm = args.str("shm");
    cfg.checkpoints = args.str("checkpoints");
    cfg.checkpoint_ns = args.num("checkpoint-ms", 10000) * 1000000u;
    cfg.failover_ns = args.num("failover-ms", 250) * 1000000u;
    const std::string role = args.str("role", "replica");
    const std::string replicate = args.str("replicate", "replay");
    if (role != "primary" && role != "replica") {
        std::fprintf(stderr, "td_state: --role primary or replica\n");
        return 2;
    }
    if (replicate != "replay" && replicate != "delta") {
        std::fprintf(stderr, "td_state: --replicate replay or delta\n");
        return 2;
    }
    cfg.replicate = replicate == "delta" ? Replicate::delta : Replicate::replay;
    StatsFile stats(args.str("stats"));
    install_signals();
    Node node(cfg, role == "primary" ? Role::primary : Role::replica, stats);
    return node.run();
}

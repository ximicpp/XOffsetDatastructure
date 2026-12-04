// td_gateway: the feed gateway (README section 2).
//
// It decodes the exchange's protocol once (here a synthetic exchange) into
// fixed-size messages, one packet per 1 ms period, and sends each packet to
// the state primary and to every replica that replays the feed (the same
// bytes on each link, in the same order). The session opens when the first
// primary connects (the state service is up before the open), and from then
// on the periods run on the gateway's clock whether anyone listens or not.
//
// The primary of the highest epoch has the feed: a primary that connects
// with a newer epoch takes it over, the one it replaces gets `fenced` and is
// dropped, and one with an older epoch is fenced at once. This is the demo's
// fencing point: a primary that was only stalled (not dead) cannot change
// the state any further once its replica took over. The gateway keeps the
// last --retain packets and sends a new primary or replica those after the
// sequence number its state holds (the gap fill).
//
// A primary that hands over asks for a mark (an empty `handover` frame): the
// gateway sends a `mark` right after its next packet to the primary and the
// replicas, so that all of them compare their state at the same sequence
// number.
//
// Every packet is also written to --feed-log (the recording the replay tool
// reads with the replica's checkpoints). SIGTERM ends the session: an `end`
// frame with the last sequence number and the exchange's order set goes to
// the primary and the replicas.
#include "td/book.hpp"
#include "td/link.hpp"

#include <cstdio>
#include <deque>
#include <memory>

using namespace td;

namespace {

struct Retained {
    std::uint64_t last_seq;
    std::string frame;        // the whole feed frame, as sent
    std::uint64_t fills = 0;  // executions in the packet
};

struct Link {
    Conn conn;
    Role role = Role::primary;
    bool ready = false;  // hello accepted
    std::uint64_t epoch = 0;
    std::uint64_t close_by = 0;  // a link being closed waits this long for its last frames
    std::string name;
};

}  // namespace

int main(int argc, char** argv) {
    const Args args(argc, argv);
    const auto port = std::uint16_t(args.num("port", 7400));
    const std::string bind = args.str("bind", "127.0.0.1");
    const std::string log_path = args.str("feed-log");
    const std::uint64_t seed = args.num("seed", 20261203);
    const std::size_t open_orders = args.num("open-orders", 4000);
    const std::size_t per_period = args.num("messages", 48);
    const std::uint64_t period_ns = args.num("period-us", 1000) * 1000u;
    const std::size_t retain = args.num("retain", 16384);
    StatsFile stats(args.str("stats"));
    install_signals();

    const int listener = listen_tcp(port, bind);
    if (listener < 0) {
        std::fprintf(stderr, "gateway: cannot listen on %s:%u\n", bind.c_str(), unsigned(port));
        return 1;
    }
    std::FILE* log = log_path.empty() ? nullptr : std::fopen(log_path.c_str(), "wb");
    if (!log_path.empty() && !log) {
        std::fprintf(stderr, "gateway: cannot write %s\n", log_path.c_str());
        return 1;
    }
    std::printf("gateway: listening on %s:%u, %zu messages per %.3f ms period\n", bind.c_str(), unsigned(port),
                per_period, double(period_ns) / 1e6);
    std::fflush(stdout);

    Exchange exchange(seed, open_orders);
    std::deque<Retained> recent;
    std::vector<std::unique_ptr<Link>> conns;  // connected, hello pending or accepted
    Link* feed = nullptr;                       // the primary of the highest epoch
    std::uint64_t epoch = 0, seq = 0, period = 0, next_ns = 0;
    std::uint64_t fenced = 0, gap_fills = 0, gap_packets = 0, late_periods = 0, max_late_us = 0, marks = 0;
    // The executions after the current epoch's primary took the feed (its
    // state's sequence number), for the rolling upgrade's check of version 2's
    // trade count (README section 5).
    std::uint64_t epoch_from_seq = 0, epoch_fills = 0;
    bool open = false, mark_next = false;

    // A packet (or a mark, an end) goes to the primary that has the feed and
    // to every replica that replays it.
    auto to_followers = [&](const std::string& frame) {
        for (auto& c : conns)
            if (c->ready && !c->conn.closing && (c.get() == feed || c->role == Role::replica)) {
                c->conn.out.append(frame);
                if (!c->conn.flush()) c->conn.closing = true;  // it leaves now, not after the next wait
            }
    };

    auto produce = [&](std::uint64_t now) {
        FeedHead head{};
        head.period = period;
        const auto events = exchange.events(period == 0 ? open_orders : per_period, period == 0);
        std::string body = make_packet(head, seq, events);
        FeedHead h;
        std::memcpy(&h, body.data(), sizeof h);
        h.ref = exchange.ref();
        h.sent_ns = now;
        std::memcpy(body.data(), &h, sizeof h);
        Retained r{h.last_seq, {}, 0};
        for (const ExchangeEvent& e : events) r.fills += e.type == 'E' ? 1u : 0u;
        if (epoch) epoch_fills += r.fills;
        append_frame(r.frame, f_feed, {body});
        if (log) std::fwrite(r.frame.data(), 1, r.frame.size(), log);
        to_followers(r.frame);
        if (mark_next) {
            mark_next = false;
            ++marks;
            const Mark m{h.last_seq, h.period};
            std::string f;
            append_frame(f, f_mark, {bytes_of(m)});
            to_followers(f);
            std::printf("gateway: handover mark after seq %llu\n", static_cast<unsigned long long>(h.last_seq));
            std::fflush(stdout);
        }
        recent.push_back(std::move(r));
        if (recent.size() > retain) recent.pop_front();
        ++period;
    };

    // The first retained packet after a state's sequence number (recent.size():
    // none), or -1 when the packets after it are not all here any more (the
    // first one must start at or before after + 1).
    auto gap_from = [&](std::uint64_t after) -> std::ptrdiff_t {
        for (std::size_t i = 0; i < recent.size(); ++i)
            if (recent[i].last_seq > after) {
                FeedHead first;
                std::memcpy(&first, recent[i].frame.data() + 8, sizeof first);
                return first.first_seq <= after + 1 ? std::ptrdiff_t(i) : -1;
            }
        return std::ptrdiff_t(recent.size());
    };
    // Those packets again, marked as a gap fill.
    auto send_gap = [&](Link& p, std::size_t from) {
        std::size_t sent = 0;
        for (std::size_t i = from; i < recent.size(); ++i) {
            const std::size_t at = p.conn.out.size();
            p.conn.out.append(recent[i].frame);
            FeedHead fh;
            std::memcpy(&fh, p.conn.out.data() + at + 8, sizeof fh);
            fh.replay = 1;
            std::memcpy(p.conn.out.data() + at + 8, &fh, sizeof fh);
            ++sent;
        }
        if (sent) {
            ++gap_fills;
            gap_packets += sent;
        }
        return sent;
    };

    // A hello: a primary (fence what is older, send the gap) or a replica
    // that replays the feed (send the gap; no epoch: it only reads).
    auto on_hello = [&](Link& p, std::span<const std::byte> body) {
        LinkHello h;
        std::string ack, why;
        if (!accept_hello<OrderUpdate, Fill>(body, "gateway", h, ack, why)) {
            send_refuse(p.conn, why);
            return;
        }
        p.name = name_of(h.name);
        p.role = Role(h.role);
        if (p.role != Role::primary && p.role != Role::replica) {
            send_refuse(p.conn, "the gateway feeds a primary and its replicas");
            return;
        }
        if (h.seq > seq) {
            send_refuse(p.conn, "the state is ahead of the feed");
            return;
        }
        const std::ptrdiff_t from = gap_from(h.seq);
        if (p.role == Role::replica) {
            if (from < 0) {
                send_refuse(p.conn, "gap too old: start from the primary's snapshot");
                return;
            }
            send_ack<OrderUpdate, Fill>(p.conn, Role::primary, epoch, seq, "gateway", ack);
            const std::size_t sent = send_gap(p, std::size_t(from));
            p.ready = true;
            std::printf("gateway: replica %s replays the feed from seq %llu; %zu packets of gap sent again\n",
                        p.name.c_str(), static_cast<unsigned long long>(h.seq), sent);
            std::fflush(stdout);
            return;
        }
        if (h.epoch < epoch || (h.epoch == epoch && feed && feed != &p)) {
            const Fenced f{epoch};
            p.conn.send(f_fenced, {bytes_of(f)});
            p.conn.closing = true;
            ++fenced;
            std::printf("gateway: %s (epoch %llu) fenced: epoch %llu has the feed\n", p.name.c_str(),
                        static_cast<unsigned long long>(h.epoch), static_cast<unsigned long long>(epoch));
            return;
        }
        if (from < 0) {
            send_refuse(p.conn, "gap too old: start from a replica's state");
            return;
        }
        if (feed && feed != &p) {
            const Fenced f{h.epoch};
            feed->conn.send(f_fenced, {bytes_of(f)});
            feed->conn.closing = true;
            ++fenced;
            std::printf("gateway: %s (epoch %llu) fenced by %s (epoch %llu)\n", feed->name.c_str(),
                        static_cast<unsigned long long>(feed->epoch), p.name.c_str(),
                        static_cast<unsigned long long>(h.epoch));
        }
        epoch = h.epoch;
        p.epoch = h.epoch;
        p.ready = true;
        feed = &p;
        send_ack<OrderUpdate, Fill>(p.conn, Role::primary, epoch, seq, "gateway", ack);
        epoch_from_seq = h.seq;
        epoch_fills = 0;
        for (std::size_t i = std::size_t(from); i < recent.size(); ++i) epoch_fills += recent[i].fills;
        const std::size_t sent = send_gap(p, std::size_t(from));
        mark_next = false;
        std::printf("gateway: %s (epoch %llu) has the feed from seq %llu; %zu packets of gap sent again\n",
                    p.name.c_str(), static_cast<unsigned long long>(epoch), static_cast<unsigned long long>(h.seq),
                    sent);
        if (!open) {
            open = true;
            next_ns = now_ns();
            std::printf("gateway: the session opens\n");
        }
        std::fflush(stdout);
    };

    bool ending = false;
    std::uint64_t end_deadline = 0;
    for (;;) {
        if (term_requested() && !ending) {
            ending = true;
            end_deadline = now_ns() + 2000000000u;
            const End e{seq, exchange.ref(), 0, epoch};
            std::string f;
            append_frame(f, f_end, {bytes_of(e)});
            to_followers(f);
            for (auto& c : conns)
                if (c->ready && (c.get() == feed || c->role == Role::replica)) c->conn.closing = true;
            std::printf("gateway: the session ends at seq %llu (%llu periods)\n", static_cast<unsigned long long>(seq),
                        static_cast<unsigned long long>(period));
            std::fflush(stdout);
        }
        if (ending) {
            bool pending = false;
            for (auto& c : conns)
                if (c->conn.open() && c->conn.want_write()) pending = true;
            if (!pending || now_ns() > end_deadline) break;
        }

        // Produce the periods that are due (a late wakeup catches up: the
        // exchange's time does not wait).
        const std::uint64_t now = now_ns();
        if (open && !ending) {
            if (now >= next_ns + period_ns) {
                ++late_periods;
                max_late_us = (std::max)(max_late_us, (now - next_ns) / 1000u);
            }
            while (now >= next_ns && !ending) {
                produce(now);
                next_ns += period_ns;
            }
        }

        PollSet ps;
        const std::size_t li = ps.add(listener);
        for (auto& c : conns) ps.add(c->conn.fd, c->conn.want_write());
        const std::uint64_t wait_ns = open && !ending ? (next_ns > now_ns() ? next_ns - now_ns() : 0) : 50000000u;
        if (wait_ns >= 1000000u) {
            if (!ps.wait(int(wait_ns / 1000000u))) break;
        } else {
            if (!ps.wait(0)) break;
            if (wait_ns > 0) sleep_ns(wait_ns);
        }

        if (ps.readable(li))
            for (int fd; (fd = accept_tcp(listener)) >= 0;) {
                auto p = std::make_unique<Link>();
                p->conn.fd = fd;
                p->conn.max_frame = 1 << 16;
                conns.push_back(std::move(p));
            }
        for (std::size_t i = 0; i < conns.size(); ++i) {
            Link& p = *conns[i];
            if (i + 1 < ps.items.size() && ps.readable(i + 1)) {
                const bool alive = p.conn.read_some();
                p.conn.frames([&](std::uint8_t type, std::span<const std::byte> body) {
                    if (type == f_hello && !p.ready) {
                        on_hello(p, body);
                    } else if (type == f_handover && &p == feed) {
                        mark_next = true;  // the primary hands over: mark after the next packet
                    } else {
                        send_refuse(p.conn, "unexpected frame");
                    }
                    return !p.conn.closing;
                });
                if (!alive || p.conn.bad) p.conn.closing = true, p.conn.out.clear(), p.conn.out_sent = 0;
            }
            if (p.conn.open() && !p.conn.flush()) p.conn.closing = true, p.conn.out.clear(), p.conn.out_sent = 0;
        }
        // Drop the links that are done.
        for (std::size_t i = 0; i < conns.size();) {
            Link& p = *conns[i];
            if (p.conn.closing && p.close_by == 0) p.close_by = now_ns() + 1000000000u;  // a stopped peer: 1 s
            if (p.conn.closing && (!p.conn.want_write() || now_ns() > p.close_by)) {
                if (feed == &p) {
                    feed = nullptr;
                    mark_next = false;
                    std::printf("gateway: %s (epoch %llu) left\n", p.name.c_str(),
                                static_cast<unsigned long long>(p.epoch));
                    std::fflush(stdout);
                } else if (p.ready && p.role == Role::replica) {
                    std::printf("gateway: replica %s left\n", p.name.c_str());
                    std::fflush(stdout);
                }
                p.conn.close();
                conns.erase(conns.begin() + std::ptrdiff_t(i));
            } else {
                ++i;
            }
        }
        // A slow primary or replica: 64 MiB queued means it stopped reading.
        for (auto& c : conns)
            if (c->conn.open() && !c->conn.closing && c->conn.out.size() > (std::size_t(64) << 20)) {
                std::printf("gateway: %s stopped reading, dropped\n", c->name.c_str());
                c->conn.out.clear();
                c->conn.out_sent = 0;
                c->conn.closing = true;
            }
        if (log && period % 100 == 0) std::fflush(log);
    }

    if (log) std::fclose(log);
    stats.put("periods", period);
    stats.put("last_seq", seq);
    stats.put("ref", hex64(exchange.ref()));
    stats.put("resting", std::uint64_t(exchange.resting()));
    stats.put("epoch", epoch);
    stats.put("fenced", fenced);
    stats.put("epoch_from_seq", epoch_from_seq);
    stats.put("epoch_fills", epoch_fills);
    stats.put("gap_fills", gap_fills);
    stats.put("gap_packets", gap_packets);
    stats.put("marks", marks);
    stats.put("late_periods", late_periods);
    stats.put("max_late_us", max_late_us);
    stats.write();
    std::printf("gateway: %llu periods, last seq %llu, %zu orders resting; fenced %llu, gap fills %llu (%llu packets)\n",
                static_cast<unsigned long long>(period), static_cast<unsigned long long>(seq), exchange.resting(),
                static_cast<unsigned long long>(fenced), static_cast<unsigned long long>(gap_fills),
                static_cast<unsigned long long>(gap_packets));
    return 0;
}

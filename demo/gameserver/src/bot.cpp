// gs_bot: load generator and end-to-end check for the game server demo
// (demo/gameserver/README.md).
//
// Each bot is a game client over TCP: protocol and schema handshake, a login
// ticket signed with the gateway's secret, then it keeps a replica of its
// player and city (key delta at login, small deltas after), chooses valid
// commands from that replica and sends them at a set rate, one in flight at a
// time (--window N: up to N, sent at the rate without waiting for the answers;
// the extra ones are always collect). Every command carries a sequence number
// and must get an answer: the
// ack flag on its last delta, or a result code. The latency of a command is
// the time from its first send to that answer.
//
// The protocol side of a bot (ClientSession: handshake, login, replicas,
// sequence rules) does not touch sockets; the Runner owns the connections.
//
// During the run some bots drop their connection and resume their session
// with the token, and some players are migrated to another logic node (POST
// /migrate on the gateway's admin port) while their bot keeps playing. At the
// end every bot logs out and the bot reads a random sample of the players back
// from Redis and compares the player and city saves with the replicas, field
// by field.
//
// Fault scenarios add: --switch (bots log in through a second gateway while
// their first connection stays open: the servers must close it), --slow
// (clients that ask for key deltas and never read: the gateway must close
// them), --schedule (load segments, latency per segment) and
// --expect-login-fail (every login must be refused with that reason).
//
// The report also has what the rolling-upgrade and config-reload scenarios
// check: connections the servers closed while the bots played, saves with
// vip_level set, and the farm upgrade price per level seen in each segment.
//
// The run fails (exit status 1) when a hostile-client check fails, a command
// times out or ends without an answer, the servers refuse a command the
// replica says is valid, fewer than --min-completion of the target commands
// complete (bots x rate x seconds, less an --outage-ms window), a migration
// does not complete, or a save differs from its replica.
#include "gs/admin.hpp"
#include "gs/auth.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "gs/redis.hpp"
#include "xoffset_handshake.hpp"
#include "xoffset_receiver.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <poll.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gs {
namespace {

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

struct Options {
    std::string gateway = "127.0.0.1:7000";
    std::string gateway_admin;  // host:port of the gateway's admin port (migrations)
    std::string redis = "127.0.0.1:6379";
    std::string secret_file;    // the login ticket secret, the gateway's
    std::uint32_t bots = 100;
    std::uint64_t first_player = 100000;
    double seconds = 10;
    double rate = 10;  // commands per second per bot
    std::uint32_t window = 1;  // commands in flight per bot: above 1 the bots send at the rate without waiting
    std::uint32_t nodes = 2;
    std::uint32_t reconnects = 0;  // session resumes spread over the run
    std::uint32_t migrations = 0;  // players moved to another node during the run
    std::uint32_t verify = 200;    // players (player and city saves) read back from Redis at the end
    std::string report;            // JSON report path
    bool hostile = true;           // run the hostile-client checks first
    double min_completion = 0.95;  // of the target commands
    int settle_ms = 3000;          // after logout: the logic nodes save, the write-behind thread writes
    int login_timeout_s = 30;      // the measurement starts when every bot is in, or after this
    std::uint64_t outage_from_ms = 0, outage_to_ms = 0;  // a window (from the measurement start) left out of the target
    std::uint64_t seed = 12345;
    std::string gateway2;            // --switch: the other gateway
    std::uint32_t switch_n = 0;      // bots that log in through gateway2 at --switch-at-ms, their connection left open
    std::uint64_t switch_at_ms = 4000;
    std::uint32_t slow = 0;          // clients that send --slow-rate resync requests a second and never read
    double slow_rate = 200;
    std::uint64_t slow_at_ms = 0;    // from the measurement start
    std::vector<std::pair<double, double>> schedule;  // (rate, seconds) segments in place of --rate and --seconds
    int expect_login_fail = -1;      // >= 0: every login must be refused with this LoginFail
};

std::string make_login(std::string_view secret, std::uint64_t player, std::uint64_t token, std::uint64_t expiry) {
    std::string b;
    put_u64(b, player);
    put_u64(b, token);
    put_u64(b, expiry);
    const Digest mac = sign_ticket(secret, player, expiry);
    b.append(reinterpret_cast<const char*>(mac.data()), mac.size());
    return b;
}

std::string make_hello(std::uint32_t version) {
    std::string h;
    put_u32(h, version);
    h += make_schema_hello<game::Player, game::City, game::Command>("bot-2.0");
    return h;
}

// ---- The protocol side of one client --------------------------------------------

// What every session adds to; the Runner reports it.
struct Stats {
    bool measuring = false;  // completions count (and their latency) only while measuring
    Histogram latency;
    std::uint64_t sent = 0, completed = 0, timeouts = 0, unresolved = 0, errors = 0, apply_failures = 0;
    std::uint64_t handled_on_resume = 0;  // in flight at a reconnect, below last_seq: it ran
    std::uint64_t resent_same_seq = 0;    // in flight at a reconnect, above last_seq: sent again
    std::uint64_t rolled_back = 0;        // in flight when the state went back: not applied
    std::uint64_t stale_refused = 0;      // chosen from the replica before a rollback, then refused: not an error
    std::uint64_t resends = 0;            // sent again with a new seq after busy / retry_later / rate_limited
    std::uint64_t results[kResultCodes] = {};
    std::uint64_t login_failures[kLoginFailCodes] = {};
    std::uint64_t downlinks = 0, key_deltas = 0, small_deltas = 0, small_delta_bytes = 0, key_delta_bytes = 0;
    std::uint64_t resyncs = 0;
    std::uint64_t relogins_seen = 0;    // g_login_ok on a live connection: the gateway logged the session in again
    std::uint64_t rollback_logins = 0;  // logins of a session with client state that said rolled_back
    std::uint64_t kicked = 0;           // first connections the servers closed after a --switch
    std::uint64_t kick_messages = 0;    // "logged in elsewhere" on those connections
    std::uint64_t drops = 0;            // connections the servers closed while the bot played (not after a --switch)
    // --schedule: the segment being sent now, and per segment (by first send).
    std::size_t segment = 0;
    std::vector<Histogram> seg_latency;
    std::vector<std::uint64_t> seg_completed;
    // The farm upgrade price per level the servers charged (seen in the
    // replica: gold before and after an upgrade that was alone in flight),
    // the lowest and highest per segment; 0: none seen.
    std::vector<std::int64_t> seg_price_min, seg_price_max;
};

using Send = std::function<void(std::uint8_t type, std::string_view body)>;

class ClientSession {
public:
    ClientSession(std::uint64_t id, const std::string& secret, Stats& stats) : player(id), secret_(secret), stats_(stats) {}

    enum Stage { off, hello, login, live };

    void connected(const Send& out) {
        stage_ = hello;
        out(c_hello, make_hello(kProtocolVersion));
    }
    // The connection is gone; the token and the in-flight command stay for the resume.
    void disconnected() { stage_ = off; }

    // False: close the connection.
    bool on_frame(std::uint8_t type, std::string_view body, std::uint64_t now, const Send& out);

    bool ready() const { return stage_ == live && !player_cursor_.empty() && !city_cursor_.empty(); }
    bool in_flight() const { return !cmds_.empty(); }
    std::size_t in_flight_count() const { return cmds_.size(); }
    Stage stage() const { return stage_; }

    // A command (its wire) with the next seq; ready(). Several can be in
    // flight: each has its own seq, and seqs go up in the order of sending.
    void send_command(std::string wire, std::uint64_t now, const Send& out, bool farm_upgrade = false) {
        const bool alone = cmds_.empty();
        Command& c = cmds_.emplace_back();
        c.wire = std::move(wire);
        c.first_sent_us = now;
        c.measured = stats_.measuring;
        c.segment = stats_.segment;
        if (farm_upgrade && alone) {
            c.priced = true;
            c.gold_before = player_view.read([](const game::Player& p) { return p.gold; });
            c.farm_before = city_view.read([](const game::City& v) {
                auto it = v.buildings.find(std::uint32_t(game::Building::farm));
                return it == v.buildings.end() ? 0 : it->second;
            });
        }
        ++stats_.sent;
        transmit(c, now, out);
    }
    // Timeouts, and the resends a result asked for. `out` is null while
    // disconnected: the commands wait for the resume, which settles them.
    void tick(std::uint64_t now, const Send* out) {
        if (cmds_.empty() || !out || !ready()) return;
        for (std::size_t i = 0; i < cmds_.size();) {
            Command& c = cmds_[i];
            if (c.resend_at_us) {
                if (now >= c.resend_at_us) {
                    ++stats_.resends;
                    transmit(c, now, *out);
                }
            } else if (now - c.sent_us > 5'000'000) {
                ++stats_.timeouts;
                cmds_.erase(cmds_.begin() + std::ptrdiff_t(i));
                continue;
            }
            ++i;
        }
    }
    void abandon() {  // the run ended with commands still in flight
        stats_.unresolved += cmds_.size();
        cmds_.clear();
    }
    void logout(const Send& out) { out(c_logout, {}); }

    const std::uint64_t player;
    std::uint64_t token = 0;
    std::uint32_t node = 0;
    bool saw_rollback_login = false;  // a login of this session (not a new one) said rolled_back
    TypedXBuffer<game::Player> player_view =
        TypedXBuffer<game::Player>::create(1024, XBuffer::maximum_capacity(kPlayerLimit));
    TypedXBuffer<game::City> city_view = TypedXBuffer<game::City>::create(512, XBuffer::maximum_capacity(kCityLimit));
    bool city_key_seen = false;  // set on each key delta of the city (the last stream of a login or a migration)

private:
    struct Command {
        bool measured = false;
        bool saw_rollback = false;  // the state went back while it was in flight
        bool priced = false;        // a farm upgrade sent with nothing else in flight: its price is recorded
        std::int64_t gold_before = 0;
        std::int32_t farm_before = 0;
        std::size_t segment = 0;
        std::string wire;
        std::uint32_t seq = 0;
        std::uint64_t first_sent_us = 0, sent_us = 0, resend_at_us = 0;
    };

    void transmit(Command& c, std::uint64_t now, const Send& out) {
        c.seq = next_seq_++;
        c.resend_at_us = 0;
        send_seq(c, now, out);
    }
    void send_seq(Command& c, std::uint64_t now, const Send& out) {
        c.sent_us = now;
        std::string head;
        put_u32(head, c.seq);
        head += c.wire;
        out(c_command, head);
    }
    // The command waiting for the answer to `seq` (not one waiting to be sent again).
    Command* waiting(std::uint32_t seq) {
        for (Command& c : cmds_)
            if (!c.resend_at_us && c.seq == seq) return &c;
        return nullptr;
    }
    void complete(Command& c, std::uint64_t now, bool timed) {
        // A farm upgrade that nothing else ran beside: the gold it cost.
        const std::int64_t cost =
            c.priced ? c.gold_before - player_view.read([](const game::Player& p) { return p.gold; }) : 0;
        if (cost > 0 && timed && !c.saw_rollback && c.segment < stats_.seg_price_min.size()) {
            const std::int64_t per_level = cost / (c.farm_before + 1);
            std::int64_t& lo = stats_.seg_price_min[c.segment];
            std::int64_t& hi = stats_.seg_price_max[c.segment];
            lo = lo == 0 ? per_level : std::min(lo, per_level);
            hi = std::max(hi, per_level);
        }
        for (Command& other : cmds_) other.priced = false;  // this one's effect lands while they are in flight
        if (c.measured && stats_.measuring) {
            ++stats_.completed;
            if (timed) stats_.latency.record(now - c.first_sent_us);
            if (c.segment < stats_.seg_latency.size()) {
                ++stats_.seg_completed[c.segment];
                if (timed) stats_.seg_latency[c.segment].record(now - c.first_sent_us);
            }
        }
        cmds_.erase(cmds_.begin() + (&c - cmds_.data()));
    }
    // last_seq from a login answer (reconnected) or a key delta (sequence rule 3).
    void settle(std::uint32_t last_seq, bool rolled_back, bool reconnected, bool fresh, const Send& out,
                std::uint64_t now);

    const std::string& secret_;
    Stats& stats_;
    Stage stage_ = off;
    XReceiver<XLink::from_server> rx_{XBuffer::maximum_capacity(kPlayerLimit)};
    XDeltaCursor player_cursor_, city_cursor_;
    bool resyncing_[2] = {false, false};
    std::uint32_t next_seq_ = 1;
    std::vector<Command> cmds_;  // in flight, in the order of first sending
};

void ClientSession::settle(std::uint32_t last_seq, bool rolled_back, bool reconnected, bool fresh, const Send& out,
                           std::uint64_t now) {
    if (next_seq_ <= last_seq) next_seq_ = last_seq + 1;  // seqs never go down
    std::vector<std::uint32_t> again;  // seqs sent again, in seq order once the loop is done
    for (std::size_t i = 0; i < cmds_.size();) {
        Command& c = cmds_[i];
        if (rolled_back) {
            // Waiting to be sent again (it was turned away), or forwarded before
            // the player was loaded again: it did not apply, and its wire was
            // chosen from a state that is gone, so it is not sent again.
            // In a new session its outcome is only in the key deltas.
            if (c.resend_at_us || c.seq <= last_seq || (reconnected && fresh)) {
                ++stats_.rolled_back;
                cmds_.erase(cmds_.begin() + std::ptrdiff_t(i));
                continue;
            }
            c.saw_rollback = true;
            if (reconnected) again.push_back(c.seq);  // lost with the old connection, never forwarded
            ++i;  // otherwise forwarded after the load: its answer comes
            continue;
        }
        // Turned away before: it goes again with a new seq whatever happened.
        if (!reconnected || c.resend_at_us) {
            ++i;
            continue;
        }
        if (c.seq <= last_seq) {  // handled; its answer went with the old connection
            ++stats_.handled_on_resume;
            complete(c, now, false);
            continue;
        }
        again.push_back(c.seq);  // never arrived: the same seq again
        ++i;
    }
    // A lower seq after a higher one would be taken for a duplicate.
    std::sort(again.begin(), again.end());
    for (const std::uint32_t seq : again) {
        ++stats_.resent_same_seq;
        send_seq(*waiting(seq), now, out);
    }
}

bool ClientSession::on_frame(std::uint8_t type, std::string_view body, std::uint64_t now, const Send& out) {
    Reader r{body};
    switch (type) {
        case g_ack:
            if (stage_ != hello || !read_schema_ack<game::Player, game::City, game::Command>(std::string(body))) break;
            out(c_login, make_login(secret_, player, token, unix_seconds() + 3600));
            stage_ = login;
            return true;
        case g_login_ok: {
            token = r.u64();
            node = r.u32();
            const std::uint32_t last_seq = r.u32();
            const std::uint8_t flags = r.u8();
            if (!r.ok || (stage_ != login && stage_ != live)) break;
            // On a live connection: the gateway logged the session in again
            // (rule 3); commands in flight on its old link are lost.
            const bool again = stage_ == live;
            const bool fresh = !again && !(flags & login_resumed);
            if (again) ++stats_.relogins_seen;
            if ((flags & login_rolled_back) && !fresh) {
                ++stats_.rollback_logins;
                saw_rollback_login = true;
            }
            stage_ = live;
            settle(last_seq, flags & login_rolled_back, true, fresh, out, now);
            return true;
        }
        case g_login_fail: {
            const std::uint8_t why = r.u8();
            if (why < kLoginFailCodes) ++stats_.login_failures[why];
            if (LoginFail(why) == LoginFail::bad_ticket || LoginFail(why) == LoginFail::expired_ticket) ++stats_.errors;
            return false;  // the gateway closes; the runner reconnects later
        }
        case g_downlink: {
            const auto stream = Stream(r.u8());
            const std::uint8_t flags = r.u8();
            const std::uint32_t seq = (flags & (delta_key | delta_ack)) ? r.u32() : 0;
            if (!r.ok || stage_ != live || std::uint8_t(stream) > 1) break;
            const std::string delta(r.rest());
            const bool is_player = stream == Stream::player;
            const bool key = flags & delta_key;
            ++stats_.downlinks;
            if (resyncing_[std::uint8_t(stream)] && !key) return true;  // waiting for the key delta
            const XStatus s = is_player ? rx_.apply_delta(player_view, delta, player_cursor_)
                                        : rx_.apply_delta(city_view, delta, city_cursor_);
            if (!s) {  // out of step: ask for key deltas, keep the connection
                ++stats_.apply_failures;
                ++stats_.resyncs;
                resyncing_[0] = resyncing_[1] = true;
                out(c_resync, {});
                return true;
            }
            if (key) {
                resyncing_[std::uint8_t(stream)] = false;
                ++stats_.key_deltas;
                stats_.key_delta_bytes += delta.size();
                if (!is_player) city_key_seen = true;
            } else {
                ++stats_.small_deltas;
                stats_.small_delta_bytes += delta.size();
            }
            Command* c = (flags & delta_ack) ? waiting(seq) : nullptr;
            if (c) {
                complete(*c, now, true);
            } else if (key) {
                settle(seq, flags & delta_rolled_back, false, false, out, now);
            }
            return true;
        }
        case g_result: {
            const std::uint32_t seq = r.u32();
            const std::uint8_t code = r.u8();
            if (!r.ok || code >= kResultCodes) break;
            ++stats_.results[code];
            Command* c = waiting(seq);
            if (!c) return true;  // an older send's answer
            switch (Result(code)) {
                case Result::accepted: complete(*c, now, true); break;
                case Result::duplicate: complete(*c, now, false); break;  // it ran before
                case Result::busy:
                case Result::retry_later:
                case Result::rate_limited:  // not run: again, with a new seq (rule 4)
                    c->resend_at_us = now + 50'000 + (c->first_sent_us + seq) % 50'000;
                    break;
                case Result::malformed:
                case Result::refused:
                    // The replica said it was valid: the servers disagree,
                    // unless the state went back after it was chosen.
                    if (c->saw_rollback) ++stats_.stale_refused;
                    else ++stats_.errors;
                    cmds_.erase(cmds_.begin() + (c - cmds_.data()));
                    break;
            }
            return true;
        }
        case g_pong: return true;
        case g_error: ++stats_.errors; return true;  // the gateway closes after it
        default: break;
    }
    ++stats_.errors;
    return false;
}

// ---- Hostile clients: what a cheater or a broken client sends -----------------

// A blocking client on a raw socket, for the checks below.
class RawClient {
public:
    RawClient(const std::string& host, std::uint16_t port, int rcvbuf = 0) : fd_(connect_tcp(host, port, rcvbuf)) {}
    ~RawClient() {
        if (fd_ >= 0) ::close(fd_);
    }
    RawClient(const RawClient&) = delete;
    RawClient& operator=(const RawClient&) = delete;
    bool ok() const { return fd_ >= 0 && !failed_; }
    // False once a send failed (the server closed the connection).
    bool send_raw(const std::string& bytes) {
        std::size_t pos = 0;
        while (fd_ >= 0 && !failed_ && pos < bytes.size()) {
            const ssize_t n = ::send(fd_, bytes.data() + pos, bytes.size() - pos, 0);
            if (n > 0) pos += std::size_t(n);
            else if (n < 0 && (errno == EAGAIN || errno == EINTR)) wait(POLLOUT, 1000);
            else failed_ = true;
        }
        return ok();
    }
    bool send_frame(std::uint8_t type, std::string_view body) {
        std::string f;
        append_frame(f, type, {}, body);
        return send_raw(f);
    }
    // The next frame within `ms`; type 0 on timeout, 255 when the server closed.
    std::uint8_t read_frame(std::string& body, int ms) {
        const std::uint64_t until = now_us() + std::uint64_t(ms) * 1000;
        for (;;) {
            if (in_.size() >= 5) {
                Reader r{std::string_view(in_).substr(0, 4)};
                const std::uint32_t len = r.u32();
                if (in_.size() - 4 >= len) {
                    const std::uint8_t type = std::uint8_t(in_[4]);
                    body.assign(in_, 5, len - 1);
                    in_.erase(0, 4 + std::size_t(len));
                    return type;
                }
            }
            const std::uint64_t now = now_us();
            if (now >= until) return 0;
            if (!wait(POLLIN, int((until - now) / 1000) + 1)) continue;
            char buf[65536];
            const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) return 255;
            if (n > 0) in_.append(buf, std::size_t(n));
        }
    }
    // Skip frames until `type` arrives; false on timeout or close.
    bool expect(std::uint8_t type, std::string& body, int ms = 2000) {
        for (;;) {
            const std::uint8_t t = read_frame(body, ms);
            if (t == type) return true;
            if (t == 0 || t == 255) return false;
        }
    }
    bool closed_by_server(int ms = 2000) {
        std::string body;
        for (;;) {
            const std::uint8_t t = read_frame(body, ms);
            if (t == 255) return true;
            if (t == 0) return false;
        }
    }

private:
    bool wait(short ev, int ms) {
        pollfd p{fd_, ev, 0};
        return ::poll(&p, 1, ms) > 0;
    }
    int fd_;
    bool failed_ = false;
    std::string in_;
};

std::string command_wire(std::uint64_t player, game::CommandKind kind) {
    auto b = TypedXBuffer<game::Command>::create(256, XBuffer::maximum_capacity(kCommandLimit));
    b.root().player_id() = player;
    b.root().kind() = std::uint32_t(kind);
    return b.save_verified(XSaveOptions{.emission = XWireEmission::dense});
}

std::string seq_frame(std::uint32_t seq, const std::string& wire) {
    std::string f;
    put_u32(f, seq);
    return f + wire;
}

// The result code of `seq`, or -1: an ack delta for it is kAck, a timeout -1.
constexpr int kAck = 100;
int answer_of(RawClient& c, std::uint32_t seq, int ms = 1000) {
    std::string body;
    for (;;) {
        const std::uint8_t t = c.read_frame(body, ms);
        if (t == 0 || t == 255) return -1;
        Reader r{body};
        if (t == g_result) {
            const std::uint32_t s = r.u32();
            const std::uint8_t code = r.u8();
            if (r.ok && s == seq) return code;
        } else if (t == g_downlink) {
            r.u8();
            const std::uint8_t flags = r.u8();
            const std::uint32_t s = (flags & (delta_key | delta_ack)) ? r.u32() : 0;
            if (r.ok && (flags & delta_ack) && s == seq) return kAck;
        }
    }
}

// The g_login_fail reason after a login, or -1 when something else came.
int login_fail_of(RawClient& c) {
    std::string body;
    if (!c.expect(g_login_fail, body)) return -1;
    return body.empty() ? -1 : std::uint8_t(body[0]);
}

// Each check prints its outcome; returns the number that failed.
int hostile_checks(const std::string& host, std::uint16_t port, const std::string& secret, std::uint64_t player) {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        std::fprintf(stderr, "hostile: %-66s %s\n", what, ok ? "ok" : "FAILED");
        failed += !ok;
    };
    std::string body;
    const std::uint64_t later = unix_seconds() + 600;
    {
        RawClient c(host, port);
        c.send_frame(c_login, make_login(secret, player, 0, later));
        check(c.closed_by_server(), "a login before the hello: connection closed");
    }
    {
        RawClient c(host, port);
        std::string f;
        put_u32(f, 1u << 30);  // claims a 1 GiB frame
        put_u8(f, c_command);
        c.send_raw(f);
        check(c.closed_by_server(), "a frame longer than the client limit: closed before buffering");
    }
    {
        RawClient c(host, port);
        std::string h;
        put_u32(h, kProtocolVersion);
        c.send_frame(c_hello, h + "not a schema hello");
        check(c.closed_by_server(), "a malformed schema hello: refused and closed");
    }
    {
        RawClient c(host, port);
        c.send_frame(c_hello, make_hello(kProtocolVersion + 1));
        check(c.expect(g_error, body) && c.closed_by_server(), "another protocol version: refused and closed");
    }
    auto login_as = [&](RawClient& c, const std::string& login) {
        c.send_frame(c_hello, make_hello(kProtocolVersion));
        if (!c.expect(g_ack, body)) return false;
        c.send_frame(c_login, login);
        return true;
    };
    {
        RawClient c(host, port);
        std::string forged = make_login(secret, player, 0, later);
        forged.back() = char(forged.back() ^ 1);
        check(login_as(c, forged) && login_fail_of(c) == int(LoginFail::bad_ticket) && c.closed_by_server(),
              "a forged ticket: refused (bad_ticket) and closed");
    }
    {
        RawClient c(host, port);
        check(login_as(c, make_login(secret, player, 0, unix_seconds() - 60)) &&
                  login_fail_of(c) == int(LoginFail::expired_ticket) && c.closed_by_server(),
              "an expired ticket: refused (expired_ticket) and closed");
    }
    {
        RawClient c(host, port);
        std::string other = make_login(secret, player + 1, 0, later);  // another player's ticket ...
        for (int i = 0; i < 8; ++i) other[std::size_t(i)] = char((player >> (8 * i)) & 0xFF);  // ... naming this one
        check(login_as(c, other) && login_fail_of(c) == int(LoginFail::bad_ticket),
              "another player's ticket under this player's id: refused");
    }
    RawClient c(host, port);
    bool live = login_as(c, make_login(secret, player, 0, later)) && c.expect(g_login_ok, body);
    std::uint32_t seq = 0;
    if (live) {
        Reader r{body};
        r.u64();
        r.u32();
        seq = r.u32();
    }
    // Both key deltas of the login.
    live = live && c.expect(g_downlink, body) && c.expect(g_downlink, body);
    check(live, "the same connection logs in normally");
    if (!live) return failed + 1;
    const std::string wire = command_wire(player, game::CommandKind::collect);
    c.send_frame(c_command, seq_frame(++seq, wire.substr(0, wire.size() - 8)));
    check(answer_of(c, seq) == int(Result::malformed), "a truncated command: refused by the bounds check (malformed)");
    c.send_frame(c_command, seq_frame(++seq, command_wire(player + 1, game::CommandKind::collect)));
    check(answer_of(c, seq) == int(Result::refused), "a command naming another player: refused");
    c.send_frame(c_command, seq_frame(++seq, command_wire(player, game::CommandKind(99))));
    check(answer_of(c, seq) == int(Result::refused), "an unknown command kind: refused");
    c.send_frame(c_command, seq_frame(++seq, std::string(200, '\x7f')));
    check(answer_of(c, seq) == int(Result::malformed), "200 bytes of garbage as a command: malformed");
    c.send_frame(c_command, seq_frame(++seq, wire));
    check(answer_of(c, seq) == kAck, "a valid command afterwards: applied, its delta carries the ack");
    c.send_frame(c_command, seq_frame(seq, wire));
    check(answer_of(c, seq) == int(Result::duplicate), "the same seq again (a replay): duplicate, not run");
    c.send_frame(c_resync, {});
    check(c.expect(g_downlink, body) && c.expect(g_downlink, body), "a resync request: key deltas, still connected");
    // A burst over the gateway's rate: every command gets an answer.
    constexpr int kBurst = 300;
    const std::uint32_t first = seq + 1;
    std::string burst;
    for (int i = 0; i < kBurst; ++i) {
        std::string b = seq_frame(++seq, wire);
        append_frame(burst, c_command, {}, b);
    }
    c.send_raw(burst);
    int answered = 0, limited = 0;
    for (;;) {
        const std::uint8_t t = c.read_frame(body, 2000);
        if (t == 0 || t == 255) break;
        Reader r{body};
        if (t == g_result) {
            const std::uint32_t s = r.u32();
            const std::uint8_t code = r.u8();
            if (r.ok && s >= first && s <= seq) {
                ++answered;
                limited += code == std::uint8_t(Result::rate_limited);
            }
        } else if (t == g_downlink) {
            r.u8();
            const std::uint8_t flags = r.u8();
            const std::uint32_t s = (flags & (delta_key | delta_ack)) ? r.u32() : 0;
            if (r.ok && (flags & delta_ack) && s >= first && s <= seq) ++answered;
        }
        if (answered == kBurst) break;
    }
    check(answered == kBurst && limited > 0, "300 commands at once: every one answered, the excess rate_limited");
    std::fprintf(stderr, "hostile: burst: %d of %d answered, %d rate_limited\n", answered, kBurst, limited);
    c.send_frame(c_logout, {});
    return failed;
}

// Clients that ask for key deltas `rate` times a second and never read (a 4
// KiB receive window): the gateway must close them (kClientOutLimit) and keep
// its memory. Runs on its own thread from `start` until `stop`; counts the
// clients that logged in and those the gateway closed.
struct SlowClients {
    std::atomic<std::uint32_t> started{0}, closed{0};
    void run(const std::string& host, std::uint16_t port, const std::string& secret, std::uint64_t first_player,
             std::uint32_t n, double rate, const std::atomic<bool>& stop) {
        std::vector<std::unique_ptr<RawClient>> clients;
        std::string body;
        for (std::uint32_t i = 0; i < n && !stop; ++i) {
            auto c = std::make_unique<RawClient>(host, port, 4096);
            c->send_frame(c_hello, make_hello(kProtocolVersion));
            if (!c->expect(g_ack, body)) continue;
            c->send_frame(c_login, make_login(secret, first_player + i, 0, unix_seconds() + 3600));
            if (!c->expect(g_login_ok, body, 5000)) continue;
            ++started;
            clients.push_back(std::move(c));  // from here on it never reads
        }
        const auto every = std::chrono::microseconds(std::uint64_t(1e6 / std::max(rate, 1.0)));
        std::vector<bool> open(clients.size(), true);
        std::uint32_t still = std::uint32_t(clients.size());
        while (!stop && still) {
            for (std::size_t i = 0; i < clients.size(); ++i)
                if (open[i] && !clients[i]->send_frame(c_resync, {})) {
                    open[i] = false;
                    --still;
                    ++closed;
                }
            std::this_thread::sleep_for(every);
        }
    }
};

// --expect-login-fail: every login is refused with that reason (one at a time).
int expect_refusals(const Options& o, const std::string& host, std::uint16_t port, const std::string& secret) {
    std::uint32_t refused = 0, other = 0;
    std::string body;
    for (std::uint32_t i = 0; i < o.bots; ++i) {
        RawClient c(host, port);
        c.send_frame(c_hello, make_hello(kProtocolVersion));
        int why = -1;
        if (c.expect(g_ack, body)) {
            c.send_frame(c_login, make_login(secret, o.first_player + i, 0, unix_seconds() + 3600));
            for (;;) {
                const std::uint8_t t = c.read_frame(body, 10000);
                if (t == g_login_fail && !body.empty()) why = std::uint8_t(body[0]);
                if (t == g_login_fail || t == g_login_ok || t == 0 || t == 255) break;
            }
        }
        if (why == o.expect_login_fail) ++refused;
        else ++other;
    }
    const char* name = login_fail_name(LoginFail(o.expect_login_fail));
    std::printf("logins refused with %s: %u of %u\n%s\n", name, refused, o.bots, other ? "FAILED" : "OK");
    if (!o.report.empty())
        if (FILE* f = std::fopen(o.report.c_str(), "w")) {
            std::fprintf(f, "{\"bots\":%u,\"refused\":%u,\"reason\":\"%s\"}\n", o.bots, refused, name);
            std::fclose(f);
        }
    return other ? 1 : 0;
}

// ---- The runner: sockets, timing, the scenario --------------------------------------

struct Bot {
    explicit Bot(std::uint64_t player, const std::string& secret, Stats& stats) : s(player, secret, stats) {}
    ClientSession s;
    std::uint64_t conn = 0;
    std::uint64_t next_us = 0;
    std::uint64_t next_ping_us = 0;
    std::uint64_t reconnect_start_us = 0;  // nonzero while resuming
    std::uint64_t migrate_start_us = 0;    // nonzero while waiting for the new owner's key delta
    std::uint64_t next_connect_us = 0;     // after a refused connect or login: wait before the next try
    std::uint64_t old_conn = 0;            // --switch: the first connection, left open for the servers to close
    int gw = 0;                            // 0: --gateway, 1: --gateway2
    bool logged_out = false;
    bool closing = false;                  // the bot closes its connection itself (not a drop)
};

class Runner {
public:
    explicit Runner(Options o) : opt_(std::move(o)), rng_(opt_.seed) {}
    int run();

private:
    bool connect(Bot& b);
    Send sender(std::uint64_t conn) {
        return [this, conn](std::uint8_t type, std::string_view body) {
            if (Conn* c = loop_.find(conn)) loop_.send(*c, type, body);
        };
    }
    void on_frame(Conn& c, std::uint8_t type, std::string_view body);
    std::string choose_command(Bot& b, int& kind);
    bool request_migration(Bot& b);
    void switch_gateways(std::uint64_t now);
    double rate_now(std::uint64_t now);  // the rate of the segment `now` is in (sets stats_.segment)
    void tick();
    void verify();
    void write_report();

    Options opt_;
    std::string secret_;
    Loop loop_;
    std::mt19937_64 rng_;
    Stats stats_;
    std::vector<std::unique_ptr<Bot>> bots_;
    TypedXBuffer<game::Command> out_ = TypedXBuffer<game::Command>::create(256, XBuffer::maximum_capacity(kCommandLimit));
    std::string wire_;
    std::string host_, admin_host_, host2_;
    std::uint16_t port_ = 0, admin_port_ = 0, port2_ = 0;
    std::uint32_t switched_ = 0;
    bool switch_done_ = false;
    SlowClients slow_;
    std::atomic<bool> slow_stop_{false};
    std::thread slow_thread_;

    enum Phase { logging_in, measuring, draining, logging_out, done } phase_ = logging_in;
    std::uint64_t start_us_ = 0, measure_start_us_ = 0, measure_end_us_ = 0, phase_until_us_ = 0;
    std::uint64_t next_event_us_ = 0, event_every_us_ = 0;
    std::uint32_t reconnects_done_ = 0, migrations_done_ = 0, migration_requests_failed_ = 0;
    std::size_t rr_ = 0;
    std::size_t last_segment_ = 0;

    Histogram login_, reconnect_, migrate_;
    std::uint64_t up_bytes_ = 0, down_bytes_ = 0, closed_bytes_in_ = 0, closed_bytes_out_ = 0;
    std::uint64_t verified_ = 0, verify_checked_ = 0, verify_missing_ = 0;
    std::uint64_t vip_set_ = 0;  // saves checked whose vip_level is set (a release-2 server ran collect)
    std::uint64_t kind_counts_[5] = {};
    std::uint64_t logged_in_ = 0;
    double login_all_s_ = -1;  // when every bot was in; -1: not all of them
    double target_ = 0;
};

bool Runner::connect(Bot& b) {
    const int fd = b.gw ? connect_tcp(host2_, port2_) : connect_tcp(host_, port_);
    if (fd < 0) return false;
    Conn& c = loop_.adopt(fd, Framing::client, kServerFrameLimit);
    c.user = &b;
    b.conn = c.id;
    b.s.connected(sender(c.id));
    return true;
}

void Runner::on_frame(Conn& c, std::uint8_t type, std::string_view body) {
    Bot& b = *static_cast<Bot*>(c.user);
    if (c.id == b.old_conn) {  // the connection left behind by --switch: only its end matters
        if (type == g_error) ++stats_.kick_messages;
        return;
    }
    const std::uint64_t now = now_us();
    b.s.city_key_seen = false;
    if (!b.s.on_frame(type, body, now, sender(c.id))) {
        b.closing = true;
        loop_.close(c);
        b.next_connect_us = now + 200'000 + rng_() % 300'000;
        return;
    }
    if (b.s.ready()) {
        if (b.reconnect_start_us) {
            reconnect_.record(now - b.reconnect_start_us);
            b.reconnect_start_us = 0;
        }
        if (b.migrate_start_us && b.s.city_key_seen) {  // the new owner's key deltas arrived
            migrate_.record(now - b.migrate_start_us);
            b.migrate_start_us = 0;
        }
    }
}

std::string Runner::choose_command(Bot& b, int& kind) {
    // Choose a command the rules accept, from the replica.
    const auto [gold, alliance, name0] = b.s.player_view.read([](const game::Player& p) {
        return std::tuple<std::int64_t, std::uint64_t, char>(p.gold, p.alliance_id,
                                                             p.name.view().empty() ? ' ' : p.name.view().back());
    });
    const std::int32_t farm = b.s.city_view.read([](const game::City& c) {
        auto it = c.buildings.find(std::uint32_t(game::Building::farm));
        return it == c.buildings.end() ? 0 : it->second;
    });
    auto cmd = out_.reset();
    cmd.player_id() = b.s.player;
    // With commands in flight the replica may not show their effect yet:
    // only a command that is valid in any state (collect).
    const std::uint64_t roll = b.s.in_flight() ? 100 : rng_() % 100;
    kind = 0;
    if (alliance == 0 && roll < 2) {
        kind = 3;
        cmd.kind() = std::uint32_t(game::CommandKind::join_alliance);
        cmd.arg() = std::int64_t(1 + rng_() % kAllianceCount);
    } else if (roll < 12) {
        kind = 2;
        cmd.kind() = std::uint32_t(game::CommandKind::rename);
        cmd.text() = "bot" + std::to_string(b.s.player) + (name0 == 'a' ? "b" : "a");
    } else if (roll < 22 && farm < kFarmMaxLevel && gold >= std::int64_t(farm + 1) * kFarmGoldPerLevel) {
        kind = 1;
        cmd.kind() = std::uint32_t(game::CommandKind::upgrade_building);
        cmd.target() = std::uint32_t(game::Building::farm);
    } else {
        cmd.kind() = std::uint32_t(game::CommandKind::collect);
    }
    if (!out_.try_save_verified_into(wire_, XSaveOptions{.emission = XWireEmission::dense})) return {};
    return wire_;
}

// POST /migrate on the gateway's admin port (an operator action).
bool Runner::request_migration(Bot& b) {
    const std::uint32_t to = (b.s.node + 1) % opt_.nodes;
    const int status = admin_call(admin_host_, admin_port_, "POST",
                                  "/migrate?player=" + std::to_string(b.s.player) + "&to=" + std::to_string(to));
    if (status != 202) {
        ++migration_requests_failed_;
        std::fprintf(stderr, "bot: migration of %llu to node %u: status %d\n", ull(b.s.player), to, status);
        return false;
    }
    b.s.node = to;
    return true;
}

// --switch: these bots log in through the other gateway, a new session,
// while their first connection stays open: the logic node takes the player
// over and the first gateway must close that connection (l_kick).
void Runner::switch_gateways(std::uint64_t now) {
    switch_done_ = true;
    for (auto& bp : bots_) {
        if (switched_ >= opt_.switch_n) break;
        Bot& b = *bp;
        if (b.gw != 0 || !b.s.ready() || b.migrate_start_us || b.reconnect_start_us) continue;
        b.old_conn = b.conn;
        b.conn = 0;
        b.gw = 1;
        b.s.disconnected();
        b.s.token = 0;
        ++switched_;
        if (!connect(b)) b.next_connect_us = now + 100'000;
    }
    std::fprintf(stderr, "bot: %u bots log in through the other gateway\n", switched_);
}

double Runner::rate_now(std::uint64_t now) {
    if (opt_.schedule.empty() || phase_ != measuring) return opt_.rate;
    double t = double(now - measure_start_us_) / 1e6;
    for (std::size_t i = 0; i < opt_.schedule.size(); ++i) {
        if (t < opt_.schedule[i].second || i + 1 == opt_.schedule.size()) {
            stats_.segment = i;
            return opt_.schedule[i].first;
        }
        t -= opt_.schedule[i].second;
    }
    return opt_.rate;
}

void Runner::tick() {
    const std::uint64_t now = now_us();
    const double rate = rate_now(now);
    const std::uint64_t interval = rate > 0 ? std::uint64_t(1e6 / rate) : 0;
    if (phase_ == measuring && stats_.segment != last_segment_) {
        // A new --schedule segment: spread the bots over its interval again.
        // A bot that falls behind sends at once, so after a segment the bots
        // could not keep up with they would all send in the same tick.
        last_segment_ = stats_.segment;
        for (auto& b : bots_) b->next_us = now + rng_() % (interval ? interval : 1);
    }
    if (opt_.switch_n && !switch_done_ && phase_ == measuring && now - measure_start_us_ >= opt_.switch_at_ms * 1000)
        switch_gateways(now);
    std::size_t ready = 0;
    for (auto& bp : bots_) {
        Bot& b = *bp;
        if (b.logged_out) continue;
        Conn* c = loop_.find(b.conn);
        if (b.s.stage() == ClientSession::off || !c) {  // dropped: resume with the token
            if (phase_ == logging_out || phase_ == done) continue;
            b.s.tick(now, nullptr);
            if (!b.reconnect_start_us) b.reconnect_start_us = now;
            if (now < b.next_connect_us) continue;
            if (!connect(b)) b.next_connect_us = now + 100'000 + rng_() % 200'000;  // the gateway is down: back off
            continue;
        }
        const Send out = sender(b.conn);
        b.s.tick(now, &out);
        if (!b.s.ready()) continue;
        ++ready;
        if (now >= b.next_ping_us) {
            std::string t;
            put_u64(t, now);
            out(c_ping, t);
            b.next_ping_us = now + 2'000'000;
        }
        if (phase_ == measuring && b.s.in_flight_count() < opt_.window && interval && now >= b.next_us) {
            int kind = 0;
            std::string wire = choose_command(b, kind);
            if (wire.empty()) {
                ++stats_.errors;
            } else {
                ++kind_counts_[kind];
                b.s.send_command(std::move(wire), now, out, kind == 1);
            }
            b.next_us = std::max(b.next_us + interval, now);
        }
    }

    switch (phase_) {
        case logging_in:
            if (ready == bots_.size() || now - start_us_ > std::uint64_t(opt_.login_timeout_s) * 1'000'000) {
                logged_in_ = ready;
                if (ready == bots_.size()) login_all_s_ = double(now - start_us_) / 1e6;
                std::fprintf(stderr, "bot: %zu of %zu bots logged in after %.1f s\n", ready, bots_.size(),
                             double(now - start_us_) / 1e6);
                std::fprintf(stderr, "bot: measuring\n");
                phase_ = measuring;
                stats_.measuring = true;
                measure_start_us_ = now;
                measure_end_us_ = now + std::uint64_t(opt_.seconds * 1e6);
                for (auto& b : bots_) b->next_us = now + rng_() % (interval ? interval : 1);
                if (opt_.slow)
                    slow_thread_ = std::thread([this] {
                        const std::uint64_t until = now_us() + opt_.slow_at_ms * 1000;
                        while (!slow_stop_ && now_us() < until) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        slow_.run(host_, port_, secret_, opt_.first_player + opt_.bots + 1000, opt_.slow, opt_.slow_rate,
                                  slow_stop_);
                    });
                const std::uint32_t events = opt_.reconnects + opt_.migrations;
                event_every_us_ = events ? std::uint64_t(opt_.seconds * 1e6 * 0.8) / events : 0;
                next_event_us_ = now + std::uint64_t(opt_.seconds * 1e6 * 0.1);
            }
            break;
        case measuring:
            if (event_every_us_ && now >= next_event_us_) {
                next_event_us_ += event_every_us_;
                Bot& b = *bots_[rr_++ % bots_.size()];
                Conn* c = loop_.find(b.conn);
                if (c && b.s.ready()) {
                    const bool migrate = migrations_done_ < opt_.migrations &&
                                         (reconnects_done_ >= opt_.reconnects || (migrations_done_ <= reconnects_done_));
                    if (migrate && opt_.nodes > 1) {
                        ++migrations_done_;
                        if (request_migration(b)) b.migrate_start_us = now;
                    } else if (reconnects_done_ < opt_.reconnects) {
                        b.reconnect_start_us = now;
                        b.closing = true;
                        loop_.close(*c);  // the next tick resumes it
                        ++reconnects_done_;
                    }
                }
            }
            if (now >= measure_end_us_) {
                phase_ = draining;
                phase_until_us_ = now + 5'000'000;
                slow_stop_ = true;
            }
            break;
        case draining: {
            bool any = false;
            for (auto& b : bots_) any = any || b->s.in_flight();
            if (!any || now >= phase_until_us_) {
                measure_end_us_ = now;
                for (auto& bp : bots_) {
                    bp->s.abandon();  // still no answer: unresolved
                    if (Conn* c = loop_.find(bp->conn)) {
                        bp->s.logout(sender(c->id));
                        bp->logged_out = true;
                    }
                }
                stats_.measuring = false;
                phase_ = logging_out;
                phase_until_us_ = now + std::uint64_t(opt_.settle_ms) * 1000;
            }
            break;
        }
        case logging_out:
            if (now >= phase_until_us_) {
                phase_ = done;
                loop_.stop();
            }
            break;
        case done: break;
    }
}

// Every field of the save against the replica.
bool same_player(const game::Player& s, const game::Player& v) {
    if (s.player_id != v.player_id || s.alliance_id != v.alliance_id || s.city_id != v.city_id || s.gold != v.gold ||
        s.food != v.food || s.level != v.level || s.name.view() != v.name.view() || s.vip_level != v.vip_level ||
        s.heroes.size() != v.heroes.size() || s.items.size() != v.items.size())
        return false;
    for (std::size_t i = 0; i < s.heroes.size(); ++i) {
        const game::Hero &a = s.heroes[i], &b = v.heroes[i];
        if (a.id != b.id || a.level != b.level || a.star != b.star) return false;
    }
    for (const auto& [item, count] : s.items) {
        auto it = v.items.find(item);
        if (it == v.items.end() || it->second != count) return false;
    }
    return true;
}

bool same_city(const game::City& s, const game::City& v) {
    if (s.city_id != v.city_id || s.owner_id != v.owner_id || s.x != v.x || s.y != v.y || s.level != v.level ||
        s.buildings.size() != v.buildings.size())
        return false;
    for (const auto& [building, level] : s.buildings) {
        auto it = v.buildings.find(building);
        if (it == v.buildings.end() || it->second != level) return false;
    }
    return true;
}

void Runner::verify() {
    Redis redis;
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(opt_.redis, host, port) || !redis.connect(host, port)) {
        std::fprintf(stderr, "bot: cannot connect to redis for the check\n");
        verify_checked_ = std::min<std::size_t>(opt_.verify, bots_.size());
        return;
    }
    // Saves are the servers' own data: an operator tool reads them at the
    // trusted tier.
    XReceiver<XLink::server_peer> rx(XBuffer::maximum_capacity(kPlayerLimit));
    // A random sample over all bots, so every node and shard is in it.
    std::vector<std::size_t> order(bots_.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::mt19937_64 pick(opt_.seed ^ 0x9e3779b97f4a7c15ull);
    const std::size_t n = std::min<std::size_t>(opt_.verify, bots_.size());
    for (std::size_t i = 0; i < n; ++i) std::swap(order[i], order[i + pick() % (order.size() - i)]);
    for (std::size_t i = 0; i < n; ++i) {
        ClientSession& b = bots_[order[i]]->s;
        ++verify_checked_;
        auto pbytes = redis.get(player_key(b.player));
        auto cbytes = redis.get(city_key(b.player));
        if (!pbytes || !cbytes) {
            ++verify_missing_;
            std::fprintf(stderr, "bot: no save of %llu in redis\n", ull(b.player));
            continue;
        }
        auto ps = rx.load_typed<game::Player>(*pbytes);
        auto cs = rx.load_typed<game::City>(*cbytes);
        if (!ps || !cs) {
            std::fprintf(stderr, "bot: save of %llu refused by the receiver\n", ull(b.player));
            continue;
        }
        const bool player_same =
            ps->read([&](const game::Player& s) { return b.player_view.read([&](const game::Player& v) { return same_player(s, v); }); });
        vip_set_ += ps->read([](const game::Player& s) { return s.vip_level != 0; });
        const bool city_same =
            cs->read([&](const game::City& s) { return b.city_view.read([&](const game::City& v) { return same_city(s, v); }); });
        verified_ += player_same && city_same;
        if (!player_same || !city_same)
            std::fprintf(stderr, "bot: save of %llu differs from its replica (%s%s)\n", ull(b.player),
                         player_same ? "" : "player ", city_same ? "" : "city");
    }
}

void Runner::write_report() {
    const Stats& s = stats_;
    const double secs = double(measure_end_us_ - measure_start_us_) / 1e6;
    const double thr = secs > 0 ? double(s.completed) / secs : 0;
    const double up_per = s.sent ? double(up_bytes_) / double(s.sent) : 0;
    const double down_per = s.completed ? double(down_bytes_) / double(s.completed) : 0;
    const double small_avg = s.small_deltas ? double(s.small_delta_bytes) / double(s.small_deltas) : 0;
    const double key_avg = s.key_deltas ? double(s.key_delta_bytes) / double(s.key_deltas) : 0;
    auto res = [&](Result r) { return ull(s.results[std::size_t(r)]); };
    std::uint64_t rolled_back_bots = 0;
    for (auto& b : bots_) rolled_back_bots += b->s.saw_rollback_login;
    std::printf("\n== gs_bot report ==\n");
    std::printf("bots %u, target %.1f cmd/s each, measured %.1f s\n", opt_.bots, opt_.rate, secs);
    std::printf("commands: sent %llu, completed %llu (%.0f/s), timeouts %llu, unresolved at the end %llu\n",
                ull(s.sent), ull(s.completed), thr, ull(s.timeouts), ull(s.unresolved));
    std::printf("  mix: collect %llu, upgrade %llu, rename %llu, join alliance %llu\n", ull(kind_counts_[0]),
                ull(kind_counts_[1]), ull(kind_counts_[2]), ull(kind_counts_[3]));
    std::printf("  results: accepted %llu, duplicate %llu, retry_later %llu, busy %llu, rate_limited %llu, "
                "refused %llu, malformed %llu; resent with a new seq %llu\n",
                res(Result::accepted), res(Result::duplicate), res(Result::retry_later), res(Result::busy),
                res(Result::rate_limited), res(Result::refused), res(Result::malformed), ull(s.resends));
    std::printf("  in flight at a reconnect: %llu had run, %llu sent again with their seq; %llu dropped by a rollback, "
                "%llu refused after one\n",
                ull(s.handled_on_resume), ull(s.resent_same_seq), ull(s.rolled_back), ull(s.stale_refused));
    std::printf("  logged in again by the gateway (on a live connection): %llu; logins that rolled the state back: "
                "%llu (%llu bots)\n",
                ull(s.relogins_seen), ull(s.rollback_logins), ull(rolled_back_bots));
    for (std::size_t i = 0; i < s.seg_latency.size(); ++i)
        std::printf("  segment %zu (%.0f cmd/s for %.0f s): completed %llu, p50 %llu us, p99 %llu us, farm upgrade "
                    "%lld..%lld gold per level\n",
                    i, opt_.schedule[i].first, opt_.schedule[i].second, ull(s.seg_completed[i]),
                    ull(s.seg_latency[i].percentile(0.5)), ull(s.seg_latency[i].percentile(0.99)),
                    static_cast<long long>(s.seg_price_min[i]), static_cast<long long>(s.seg_price_max[i]));
    if (opt_.switch_n)
        std::printf("switch: %u bots logged in through the other gateway; the servers closed %llu first connections "
                    "(%llu said logged in elsewhere)\n",
                    switched_, ull(s.kicked), ull(s.kick_messages));
    if (opt_.slow)
        std::printf("slow clients: %u logged in, %u closed by the gateway\n", slow_.started.load(), slow_.closed.load());
    std::printf("latency first send -> answer (us): p50 %llu p90 %llu p99 %llu p99.9 %llu max %llu mean %.0f\n",
                ull(s.latency.percentile(0.5)), ull(s.latency.percentile(0.9)), ull(s.latency.percentile(0.99)),
                ull(s.latency.percentile(0.999)), ull(s.latency.max()), s.latency.mean());
    std::printf("login -> both key deltas (us): p50 %llu p99 %llu max %llu\n", ull(login_.percentile(0.5)),
                ull(login_.percentile(0.99)), ull(login_.max()));
    std::printf("deltas: %llu small (%.1f B avg), %llu key (%.1f B avg)\n", ull(s.small_deltas), small_avg,
                ull(s.key_deltas), key_avg);
    std::printf("bytes on the client links: up %.1f B/command, down %.1f B/command (frames included)\n", up_per,
                down_per);
    std::printf("session resumes: %u, resume -> key deltas (us) p50 %llu max %llu\n", reconnects_done_,
                ull(reconnect_.percentile(0.5)), ull(reconnect_.max()));
    std::printf("migrations: %u requested (%u refused by the gateway), %llu completed, request -> new owner's key "
                "deltas (us) p50 %llu max %llu\n",
                migrations_done_, migration_requests_failed_, ull(migrate_.count()), ull(migrate_.percentile(0.5)),
                ull(migrate_.max()));
    std::printf("errors %llu, delta apply failures %llu (resyncs %llu), login failures %llu\n", ull(s.errors),
                ull(s.apply_failures), ull(s.resyncs),
                ull(s.login_failures[std::size_t(LoginFail::unavailable)] + s.login_failures[std::size_t(LoginFail::full)] +
                    s.login_failures[std::size_t(LoginFail::storage_unavailable)]));
    std::printf("saves checked against replicas (player and city, every field): %llu of %llu match, %llu missing; "
                "vip_level set in %llu\n",
                ull(verified_), ull(verify_checked_), ull(verify_missing_), ull(vip_set_));
    std::printf("connections the servers closed while the bots played: %llu\n", ull(s.drops));
    std::printf("logins: %llu of %u bots in%s\n", ull(logged_in_), opt_.bots,
                login_all_s_ >= 0 ? (" after " + std::to_string(login_all_s_).substr(0, 5) + " s").c_str() : "");
    std::printf("completion: %llu of a target of %.0f commands (%.1f%%, minimum %.1f%%)\n", ull(s.completed), target_,
                target_ > 0 ? 100.0 * double(s.completed) / target_ : 0.0, 100.0 * opt_.min_completion);

    if (opt_.report.empty()) return;
    FILE* f = std::fopen(opt_.report.c_str(), "w");
    if (!f) return;
    std::fprintf(f,
                 "{\"bots\":%u,\"rate_per_bot\":%.2f,\"seconds\":%.2f,\"sent\":%llu,\"completed\":%llu,"
                 "\"throughput\":%.1f,\"timeouts\":%llu,\"unresolved\":%llu,"
                 "\"latency_us\":{\"p50\":%llu,\"p90\":%llu,\"p99\":%llu,\"p999\":%llu,\"max\":%llu,\"mean\":%.1f},"
                 "\"results\":{\"accepted\":%llu,\"duplicate\":%llu,\"retry_later\":%llu,\"busy\":%llu,"
                 "\"rate_limited\":%llu,\"refused\":%llu,\"malformed\":%llu},\"resends\":%llu,"
                 "\"handled_on_resume\":%llu,\"resent_same_seq\":%llu,\"rolled_back\":%llu,\"stale_refused\":%llu,"
                 "\"small_deltas\":%llu,\"small_delta_avg_bytes\":%.1f,\"key_deltas\":%llu,\"key_delta_avg_bytes\":%.1f,"
                 "\"up_bytes_per_command\":%.1f,\"down_bytes_per_command\":%.1f,"
                 "\"resumes\":%u,\"resume_p50_us\":%llu,\"migrations\":%u,\"migrations_completed\":%llu,"
                 "\"migrate_p50_us\":%llu,\"errors\":%llu,\"apply_failures\":%llu,\"verified\":%llu,\"verify_checked\":%llu,"
                 "\"verify_missing\":%llu,\"logged_in\":%llu,\"login_all_s\":%.2f,\"target\":%.0f,"
                 "\"relogins_seen\":%llu,\"rollback_logins\":%llu,\"rolled_back_bots\":%llu,\"switched\":%u,"
                 "\"kicked\":%llu,\"slow_started\":%u,\"slow_closed\":%u,\"drops\":%llu,\"vip_set\":%llu,"
                 "\"segments\":[",
                 opt_.bots, opt_.rate, secs, ull(s.sent), ull(s.completed), thr, ull(s.timeouts), ull(s.unresolved),
                 ull(s.latency.percentile(0.5)), ull(s.latency.percentile(0.9)), ull(s.latency.percentile(0.99)),
                 ull(s.latency.percentile(0.999)), ull(s.latency.max()), s.latency.mean(), res(Result::accepted),
                 res(Result::duplicate), res(Result::retry_later), res(Result::busy), res(Result::rate_limited),
                 res(Result::refused), res(Result::malformed), ull(s.resends), ull(s.handled_on_resume),
                 ull(s.resent_same_seq), ull(s.rolled_back), ull(s.stale_refused), ull(s.small_deltas), small_avg, ull(s.key_deltas), key_avg,
                 up_per, down_per, reconnects_done_, ull(reconnect_.percentile(0.5)), migrations_done_,
                 ull(migrate_.count()), ull(migrate_.percentile(0.5)), ull(s.errors), ull(s.apply_failures),
                 ull(verified_), ull(verify_checked_), ull(verify_missing_), ull(logged_in_), login_all_s_, target_,
                 ull(s.relogins_seen), ull(s.rollback_logins), ull(rolled_back_bots), switched_, ull(s.kicked),
                 slow_.started.load(), slow_.closed.load(), ull(s.drops), ull(vip_set_));
    for (std::size_t i = 0; i < s.seg_latency.size(); ++i)
        std::fprintf(f,
                     "%s{\"rate\":%.1f,\"seconds\":%.1f,\"completed\":%llu,\"p50\":%llu,\"p99\":%llu,"
                     "\"price_min\":%lld,\"price_max\":%lld}",
                     i ? "," : "", opt_.schedule[i].first, opt_.schedule[i].second, ull(s.seg_completed[i]),
                     ull(s.seg_latency[i].percentile(0.5)), ull(s.seg_latency[i].percentile(0.99)),
                     static_cast<long long>(s.seg_price_min[i]), static_cast<long long>(s.seg_price_max[i]));
    std::fprintf(f, "]}\n");
    std::fclose(f);
}

int Runner::run() {
    if (!parse_host_port(opt_.gateway, host_, port_)) return 2;
    if (opt_.switch_n && !parse_host_port(opt_.gateway2, host2_, port2_)) {
        std::fprintf(stderr, "gs_bot: --switch needs --gateway2 h:p\n");
        return 2;
    }
    if (opt_.migrations && !parse_host_port(opt_.gateway_admin, admin_host_, admin_port_)) {
        std::fprintf(stderr, "gs_bot: --migrations needs --gateway-admin h:p\n");
        return 2;
    }
    std::string error;
    if (!read_secret_file(opt_.secret_file, secret_, error)) {
        std::fprintf(stderr, "gs_bot: %s\n", error.c_str());
        return 2;
    }
    if (opt_.expect_login_fail >= 0) return expect_refusals(opt_, host_, port_, secret_);
    stats_.seg_latency.resize(opt_.schedule.size());
    stats_.seg_completed.resize(opt_.schedule.size());
    stats_.seg_price_min.resize(opt_.schedule.size());
    stats_.seg_price_max.resize(opt_.schedule.size());
    int hostile_failed = 0;
    if (opt_.hostile) hostile_failed = hostile_checks(host_, port_, secret_, opt_.first_player + opt_.bots + 1);
    loop_.on_frame([this](Conn& c, std::uint8_t t, std::string_view b) {
        Bot& bot = *static_cast<Bot*>(c.user);
        const bool was_ready = bot.s.ready();
        on_frame(c, t, b);
        if (!was_ready && bot.s.ready() && phase_ == logging_in) login_.record(now_us() - start_us_);
    });
    loop_.on_close([this](Conn& c) {
        closed_bytes_in_ += c.bytes_in;
        closed_bytes_out_ += c.bytes_out;
        Bot& b = *static_cast<Bot*>(c.user);
        if (b.conn == c.id) {
            if (!b.closing && !b.logged_out && phase_ <= draining) ++stats_.drops;
            b.closing = false;
            b.s.disconnected();
        }
        if (b.old_conn == c.id) {  // closed by the servers after a --switch
            ++stats_.kicked;
            b.old_conn = 0;
        }
    });
    start_us_ = now_us();
    for (std::uint32_t i = 0; i < opt_.bots; ++i) {
        auto b = std::make_unique<Bot>(opt_.first_player + i, secret_, stats_);
        b->s.node = home_node(b->s.player, opt_.nodes);
        if (!connect(*b)) {
            std::fprintf(stderr, "bot: cannot connect to %s\n", opt_.gateway.c_str());
            return 1;
        }
        bots_.push_back(std::move(b));
    }
    // Byte counts of the measurement window: snapshot at its start and end.
    std::uint64_t in0 = 0, out0 = 0;
    bool snap = false;
    loop_.run(5, [&] {
        tick();
        auto totals = [&](std::uint64_t& in, std::uint64_t& out) {
            in = closed_bytes_in_;
            out = closed_bytes_out_;
            for (auto& b : bots_)
                if (Conn* c = loop_.find(b->conn)) {
                    in += c->bytes_in;
                    out += c->bytes_out;
                }
        };
        if (phase_ == measuring && !snap) {
            totals(in0, out0);
            snap = true;
        }
        if (phase_ == logging_out && snap) {
            std::uint64_t in1 = 0, out1 = 0;
            totals(in1, out1);
            down_bytes_ = in1 - in0;
            up_bytes_ = out1 - out0;
            snap = false;
        }
    });
    slow_stop_ = true;
    if (slow_thread_.joinable()) slow_thread_.join();
    verify();
    if (!opt_.schedule.empty()) {
        target_ = 0;
        for (auto& [rate, secs] : opt_.schedule) target_ += double(opt_.bots) * rate * secs;
    } else {
        double window_s = opt_.seconds;
        if (opt_.outage_to_ms > opt_.outage_from_ms)
            window_s -= double(std::min<std::uint64_t>(opt_.outage_to_ms, std::uint64_t(opt_.seconds * 1000)) -
                               std::min<std::uint64_t>(opt_.outage_from_ms, std::uint64_t(opt_.seconds * 1000))) / 1000.0;
        target_ = double(opt_.bots) * opt_.rate * std::max(0.0, window_s);
    }
    write_report();
    if (opt_.hostile)
        std::printf("hostile-client checks: %s\n", hostile_failed ? "FAILED (see the bot log)" : "all passed");
    const Stats& s = stats_;
    std::vector<std::string> why;
    if (hostile_failed) why.push_back("hostile-client checks");
    if (s.errors) why.push_back("errors");
    if (s.timeouts) why.push_back("timeouts");
    if (s.unresolved) why.push_back("commands without an answer");
    if (s.completed == 0 || double(s.completed) < opt_.min_completion * target_) why.push_back("completion below the minimum");
    if (verified_ != verify_checked_) why.push_back("saves differ from the replicas");
    if (migrate_.count() != migrations_done_) why.push_back("migrations not completed");
    if (s.kicked != switched_) why.push_back("first connections still open after a switch");
    std::string text;
    for (const std::string& w : why) text += (text.empty() ? "" : ", ") + w;
    std::printf("%s%s\n", why.empty() ? "OK" : "FAILED: ", text.c_str());
    return why.empty() ? 0 : 1;
}

const char* const kUsage =
    "usage: gs_bot --auth-secret-file FILE [--gateway h:p] [--gateway-admin h:p] [--redis h:p] [--bots N]\n"
    "              [--first-player ID] [--seconds S] [--rate CMDS] [--window N] [--nodes N] [--reconnects N]\n"
    "              [--migrations N] [--verify N] [--report FILE] [--hostile 0|1] [--min-completion F]\n"
    "              [--settle-ms MS] [--login-timeout-s S] [--outage-ms FROM,TO] [--seed N]\n"
    "              [--switch N --gateway2 h:p [--switch-at-ms MS]] [--slow N [--slow-rate R] [--slow-at-ms MS]]\n"
    "              [--schedule RATE:SECONDS,...] [--expect-login-fail REASON]\n";

}  // namespace
}  // namespace gs

int main(int argc, char** argv) {
    gs::Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--gateway") o.gateway = v;
        else if (k == "--gateway-admin") o.gateway_admin = v;
        else if (k == "--redis") o.redis = v;
        else if (k == "--auth-secret-file") o.secret_file = v;
        else if (k == "--bots") o.bots = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--first-player") o.first_player = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--seconds") o.seconds = std::atof(v.c_str());
        else if (k == "--rate") o.rate = std::atof(v.c_str());
        else if (k == "--window") o.window = std::max<std::uint32_t>(1, std::uint32_t(std::strtoul(v.c_str(), nullptr, 10)));
        else if (k == "--nodes") o.nodes = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--reconnects") o.reconnects = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--migrations") o.migrations = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--verify") o.verify = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--report") o.report = v;
        else if (k == "--hostile") o.hostile = v != "0";
        else if (k == "--min-completion") o.min_completion = std::atof(v.c_str());
        else if (k == "--settle-ms") o.settle_ms = std::atoi(v.c_str());
        else if (k == "--login-timeout-s") o.login_timeout_s = std::atoi(v.c_str());
        else if (k == "--seed") o.seed = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--gateway2") o.gateway2 = v;
        else if (k == "--switch") o.switch_n = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--switch-at-ms") o.switch_at_ms = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--slow") o.slow = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--slow-rate") o.slow_rate = std::atof(v.c_str());
        else if (k == "--slow-at-ms") o.slow_at_ms = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--schedule") {
            o.schedule.clear();
            double total = 0;
            for (const char* p = v.c_str(); *p;) {
                char* end = nullptr;
                const double rate = std::strtod(p, &end);
                if (*end != ':') break;
                const double secs = std::strtod(end + 1, &end);
                o.schedule.emplace_back(rate, secs);
                total += secs;
                p = *end == ',' ? end + 1 : end;
            }
            o.seconds = total;
            if (!o.schedule.empty()) o.rate = o.schedule.front().first;
        } else if (k == "--expect-login-fail") {
            for (int i = 1; i < int(gs::kLoginFailCodes); ++i)
                if (v == gs::login_fail_name(gs::LoginFail(i))) o.expect_login_fail = i;
            if (o.expect_login_fail < 0) {
                std::fprintf(stderr, "gs_bot: unknown login failure %s\n", v.c_str());
                return 2;
            }
        } else if (k == "--outage-ms" && v.find(',') != std::string::npos) {
            o.outage_from_ms = std::strtoull(v.c_str(), nullptr, 10);
            o.outage_to_ms = std::strtoull(v.c_str() + v.find(',') + 1, nullptr, 10);
        } else {
            std::fprintf(stderr, "%s", gs::kUsage);
            return 2;
        }
    }
    if (o.secret_file.empty()) {
        std::fprintf(stderr, "gs_bot: --auth-secret-file is required\n%s", gs::kUsage);
        return 2;
    }
    gs::Runner r(o);
    return r.run();
}

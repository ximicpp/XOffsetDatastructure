// Game server demo: the protocol side of a game client (README "Client
// core"). It touches no socket and throws nothing: the owner feeds it the
// bytes (or frames) the gateway sent, takes the bytes it wants sent, and
// tells it when the connection opens and drops. Inside are the handshake,
// the login with a ticket, the session resume with the token, the replicas
// of the player and the city (key delta at login, small deltas after), and
// the commands in flight with their sequence numbers (protocol.hpp, rules
// 1-5). It uses only the library's entries that report failures as XStatus
// / XResult (try_create, try_save_verified_into, XReceiver::apply_delta, the
// handshake functions) and edit(), which fails softly without exceptions, so
// it builds with -fno-exceptions and MSVC /EHs-c- (the Windows gs_client).
//
//   ClientSession          the state machine; the same for every release
//   ClientCore<PlayerT>    with the player replica of one release:
//                          game::Player (current) or game_v1::Player (the
//                          previous release, which never sees vip_level)
//   CommandWriter          a command wire, written without exceptions
//
// gs_bot runs thousands of these over one event loop, gs_client one over a
// blocking socket (POSIX or Winsock).
#ifndef GS_CLIENT_CORE_HPP
#define GS_CLIENT_CORE_HPP

#include "gs/auth.hpp"
#include "gs/game.hpp"  // the schema (examples/game_server), the protocol
#include "gs/wire.hpp"
#include "xbuffer_handshake.hpp"
#include "xbuffer_receiver.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gs {

// A login ticket from the login service (auth.hpp). In the demo the clients
// sign their own with the secret file the gateway reads.
struct Ticket {
    std::uint64_t player = 0;
    std::uint64_t expiry = 0;  // Unix seconds
    Digest mac{};
};

inline Ticket sign_login_ticket(std::string_view secret, std::uint64_t player, std::uint64_t expiry) {
    return Ticket{player, expiry, sign_ticket(secret, player, expiry)};
}

// What happened to a command; the owner hears it through on_done.
enum class Outcome : std::uint8_t {
    applied,      // the ack flag on its last delta: it ran, the replica has its effect
    accepted,     // g_result accepted: it ran, nothing changed at that moment
    duplicate,    // g_result duplicate: an earlier send of it ran
    handled,      // seq <= last_seq of a login answer or a key delta: it ran, its answer was not seen
    rolled_back,  // the state went back while it was in flight: it did not apply and is not sent again
    refused,      // g_result refused or malformed
    timed_out,    // no answer within the timeout
    abandoned,    // still in flight when the owner gave up (abandon)
};

struct CommandDone {
    std::uint64_t tag = 0;  // what the owner passed to send_command
    std::uint32_t seq = 0;
    Outcome outcome = Outcome::applied;
    Result code = Result::accepted;  // the result code for refused (refused or malformed)
    bool saw_rollback = false;       // the state went back after it was chosen
    std::uint64_t first_sent_us = 0, now_us = 0;
    // Ran, and answered on this connection: its latency is first send -> now.
    bool timed() const { return outcome == Outcome::applied || outcome == Outcome::accepted; }
    // Ran (whether or not its answer was seen).
    bool ran() const { return timed() || outcome == Outcome::duplicate || outcome == Outcome::handled; }
};

// Protocol counters; any number of sessions may add to one.
struct ClientCounters {
    std::uint64_t sent = 0, timeouts = 0, unresolved = 0, errors = 0, apply_failures = 0;
    // Deltas whose result differed from the server's digest (a server that
    // sends digests: a change its rules did not touch, or a replica changed
    // here). Among apply_failures.
    std::uint64_t digest_mismatches = 0;
    std::uint64_t handled_on_resume = 0;  // in flight at a reconnect, below last_seq: it ran
    // In flight on a live session, at or below a key delta's last_seq: it ran,
    // and its answer was on a delta this session did not apply (a former
    // owner's dropped after a migration, or one skipped while resyncing).
    std::uint64_t handled_on_key = 0;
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
};

// What a client shows and chooses its next command from (the same fields in
// every release).
struct ReplicaSummary {
    std::int64_t gold = 0;
    std::uint64_t alliance = 0;
    std::string name;
    std::int32_t farm = 0;  // farm level
    std::int32_t vip = -1;  // -1: the release has no vip_level
};

struct ClientOptions {
    std::string label = "client-2.0";              // in the schema hello
    std::uint64_t answer_timeout_us = 5'000'000;   // a command with no answer by then: timed_out
    std::uint64_t ping_every_us = 2'000'000;       // while live
    std::uint64_t retry_delay_us = 50'000;         // after busy / retry_later / rate_limited, plus up to as much again
};

// The current release has vip_level; game_v1::Player keeps those bytes spare.
template <typename PlayerT>
constexpr bool has_vip_level = requires(const PlayerT& p) { p.vip_level; };

// Every field of a save against a replica; a release without vip_level
// (game_v1) compares the others.
template <typename ReplicaT>
bool same_player(const game::Player& s, const ReplicaT& v) {
    if (s.player_id != v.player_id || s.alliance_id != v.alliance_id || s.city_id != v.city_id || s.gold != v.gold ||
        s.food != v.food || s.level != v.level || s.name.view() != v.name.view() ||
        s.heroes.size() != v.heroes.size() || s.items.size() != v.items.size())
        return false;
    if constexpr (has_vip_level<ReplicaT>)
        if (s.vip_level != v.vip_level) return false;
    for (decltype(s.heroes.size()) i = 0; i < s.heroes.size(); ++i) {
        const game::Hero &a = s.heroes[i], &b = v.heroes[i];
        if (a.id != b.id || a.level != b.level || a.star != b.star) return false;
    }
    for (const auto& [item, count] : s.items) {
        auto it = v.items.find(item);
        if (it == v.items.end() || it->second != count) return false;
    }
    return true;
}

inline bool same_city(const game::City& s, const game::City& v) {
    if (s.city_id != v.city_id || s.owner_id != v.owner_id || s.x != v.x || s.y != v.y || s.level != v.level ||
        s.buildings.size() != v.buildings.size())
        return false;
    for (const auto& [building, level] : s.buildings) {
        auto it = v.buildings.find(building);
        if (it == v.buildings.end() || it->second != level) return false;
    }
    return true;
}

// ---- The state machine ---------------------------------------------------------

class ClientSession {
public:
    enum class Stage : std::uint8_t { off, hello, login, live };
    using OnDone = std::function<void(const CommandDone&)>;

    virtual ~ClientSession() = default;
    ClientSession(const ClientSession&) = delete;
    ClientSession& operator=(const ClientSession&) = delete;

    // False when a replica could not be created (status() says why).
    bool ok() const { return status_.code() == XErrc::ok; }
    const XStatus& status() const { return status_; }

    void set_ticket(const Ticket& t) { ticket_ = t; }
    std::uint64_t player() const { return ticket_.player; }
    // Called for each command that ends, while the session still holds it; it
    // must not call back into the session.
    void on_done(OnDone f) { on_done_ = std::move(f); }

    // The connection is open: the hello is queued.
    void connected(std::uint64_t now) {
        stage_ = Stage::hello;
        resyncing_[0] = resyncing_[1] = false;
        next_ping_us_ = now + options_.ping_every_us;
        std::string h;
        put_u32(h, kProtocolVersion);
        h += hello();
        queue(c_hello, h);
    }
    // The connection is gone; the token and the commands in flight stay for
    // the resume, which settles them. Unsent output is dropped.
    void disconnected() {
        stage_ = Stage::off;
        out_.clear();
    }
    // A new session at the next login (the token is forgotten).
    void forget_token() { token_ = 0; }

    // Bytes from the gateway, in any pieces. False: close the connection (a
    // protocol error, a refused login, a frame over the limit).
    bool receive(std::string_view bytes, std::uint64_t now) {
        in_.append(bytes.data(), bytes.size());
        bool bad = false, keep = true;
        const std::size_t used = split_frames(in_, kServerFrameLimit, bad, [&](std::uint8_t type, std::string_view body) {
            keep = on_frame(type, body, now);
            return keep;
        });
        in_.erase(0, used);
        if (bad) ++counters_->errors;
        return keep && !bad;
    }
    // One frame (an owner whose transport splits frames itself). False: close.
    bool on_frame(std::uint8_t type, std::string_view body, std::uint64_t now);

    // The bytes to send now; the owner clears what it wrote.
    std::string& output() { return out_; }

    bool ready() const { return stage_ == Stage::live && !player_cursor_.empty() && !city_cursor_.empty(); }
    Stage stage() const { return stage_; }
    bool in_flight() const { return !cmds_.empty(); }
    std::size_t in_flight_count() const { return cmds_.size(); }
    std::uint64_t token() const { return token_; }
    std::uint32_t node() const { return node_; }
    void set_node(std::uint32_t n) { node_ = n; }  // where the owner expects the player (after a migration it asked for)
    bool saw_rollback_login() const { return saw_rollback_login_; }  // a login of this session said rolled_back
    std::uint64_t city_keys() const { return city_keys_; }          // key deltas of the city so far (a login, a migration)

    // A command wire with the next seq; only when ready(). Several can be in
    // flight: each has its own seq, and seqs go up in the order of sending.
    std::uint32_t send_command(std::string_view wire, std::uint64_t now, std::uint64_t tag = 0) {
        Command& c = cmds_.emplace_back();
        c.wire.assign(wire.data(), wire.size());
        c.tag = tag;
        c.first_sent_us = now;
        ++counters_->sent;
        transmit(c, now);
        return c.seq;
    }
    // Timeouts, the resends a result asked for, pings. While disconnected the
    // commands wait for the resume.
    void tick(std::uint64_t now) {
        if (!ready()) return;
        if (now >= next_ping_us_) {
            std::string t;
            put_u64(t, now);
            queue(c_ping, t);
            next_ping_us_ = now + options_.ping_every_us;
        }
        for (std::size_t i = 0; i < cmds_.size();) {
            Command& c = cmds_[i];
            if (c.resend_at_us) {
                if (now >= c.resend_at_us) {
                    ++counters_->resends;
                    transmit(c, now);
                }
            } else if (now - c.sent_us > options_.answer_timeout_us) {
                ++counters_->timeouts;
                finish(i, Outcome::timed_out, now);
                continue;
            }
            ++i;
        }
    }
    // The owner stops waiting: every command in flight ends as abandoned.
    void abandon(std::uint64_t now) {
        counters_->unresolved += cmds_.size();
        while (!cmds_.empty()) finish(cmds_.size() - 1, Outcome::abandoned, now);
    }
    void logout() { queue(c_logout, {}); }
    // Asks for key deltas of both streams (the state looks wrong to the owner).
    void resync() {
        ++counters_->resyncs;
        resyncing_[0] = resyncing_[1] = true;
        queue(c_resync, {});
    }

    // Not const: the library reads a buffer through a non-const handle.
    virtual ReplicaSummary summary() = 0;
    // Every field of the saves against the replicas.
    virtual bool same_as(const game::Player& player_save, const game::City& city_save) = 0;
    // The replicas' wires (try_save_verified_into).
    virtual XStatus save_replicas(std::string& player_wire, std::string& city_wire) = 0;
    virtual bool previous_release() const = 0;  // game_v1::Player

    XBuffer<game::City>& city_replica() { return *city_; }

protected:
    ClientSession(ClientCounters& counters, ClientOptions options)
        : counters_(&counters), options_(std::move(options)) {
        auto city = XBuffer<game::City>::try_create(512, maximum_capacity(kCityLimit));
        if (!city) status_ = XStatus(city.error());
        else city_.emplace(std::move(*city));
    }
    virtual std::string hello() const = 0;
    virtual bool ack_ok(std::string_view ack) const = 0;
    virtual XStatus apply_player(const std::string& delta) = 0;

    XStatus status_;
    ClientOptions options_;
    XReceiver<XLink::from_server> rx_{maximum_capacity(kPlayerLimit)};
    std::optional<XBuffer<game::City>> city_;
    XDeltaCursor player_cursor_, city_cursor_;

private:
    struct Command {
        std::uint64_t tag = 0;
        bool saw_rollback = false;
        std::string wire;
        std::uint32_t seq = 0;
        std::uint64_t first_sent_us = 0, sent_us = 0, resend_at_us = 0;
    };

    void queue(std::uint8_t type, std::string_view body) {
        if (stage_ != Stage::off) append_frame(out_, type, {}, body);
    }
    void transmit(Command& c, std::uint64_t now) {
        c.seq = next_seq_++;
        c.resend_at_us = 0;
        send_seq(c, now);
    }
    void send_seq(Command& c, std::uint64_t now) {
        c.sent_us = now;
        std::string head;
        put_u32(head, c.seq);
        if (stage_ != Stage::off) append_frame(out_, c_command, head, c.wire);
    }
    // The command waiting for the answer to `seq` (not one waiting to be sent again).
    std::size_t waiting(std::uint32_t seq) const {
        for (std::size_t i = 0; i < cmds_.size(); ++i)
            if (!cmds_[i].resend_at_us && cmds_[i].seq == seq) return i;
        return npos;
    }
    void finish(std::size_t i, Outcome how, std::uint64_t now, Result code = Result::accepted) {
        const Command& c = cmds_[i];
        if (on_done_) {
            CommandDone d;
            d.tag = c.tag;
            d.seq = c.seq;
            d.outcome = how;
            d.code = code;
            d.saw_rollback = c.saw_rollback;
            d.first_sent_us = c.first_sent_us;
            d.now_us = now;
            on_done_(d);
        }
        cmds_.erase(cmds_.begin() + std::ptrdiff_t(i));
    }
    // last_seq from a login answer (reconnected) or a key delta (rule 3).
    void settle(std::uint32_t last_seq, bool rolled_back, bool reconnected, bool fresh, std::uint64_t now);

    static constexpr std::size_t npos = ~std::size_t{0};

    ClientCounters* counters_;
    OnDone on_done_;
    Ticket ticket_;
    Stage stage_ = Stage::off;
    std::uint64_t token_ = 0;
    std::uint32_t node_ = 0;
    bool saw_rollback_login_ = false;
    std::uint64_t city_keys_ = 0;
    std::uint64_t next_ping_us_ = 0;
    bool resyncing_[2] = {false, false};
    std::uint32_t next_seq_ = 1;
    std::vector<Command> cmds_;  // in flight, in the order of first sending
    std::string in_, out_, delta_;
};

inline void ClientSession::settle(std::uint32_t last_seq, bool rolled_back, bool reconnected, bool fresh,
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
                ++counters_->rolled_back;
                finish(i, Outcome::rolled_back, now);
                continue;
            }
            c.saw_rollback = true;
            if (reconnected) again.push_back(c.seq);  // lost with the old connection, never forwarded
            ++i;  // otherwise forwarded after the load: its answer comes
            continue;
        }
        // Turned away before: it goes again with a new seq whatever happened.
        if (c.resend_at_us) {
            ++i;
            continue;
        }
        if (!reconnected) {  // a key delta on a live session (rule 3)
            if (c.seq <= last_seq) {
                ++counters_->handled_on_key;
                finish(i, Outcome::handled, now);
                continue;
            }
            ++i;  // not handled yet: its answer comes
            continue;
        }
        if (c.seq <= last_seq) {  // handled; its answer went with the old connection
            ++counters_->handled_on_resume;
            finish(i, Outcome::handled, now);
            continue;
        }
        again.push_back(c.seq);  // never arrived: the same seq again
        ++i;
    }
    // A lower seq after a higher one would be taken for a duplicate.
    std::sort(again.begin(), again.end());
    for (const std::uint32_t seq : again) {
        ++counters_->resent_same_seq;
        send_seq(cmds_[waiting(seq)], now);
    }
}

inline bool ClientSession::on_frame(std::uint8_t type, std::string_view body, std::uint64_t now) {
    Reader r{body};
    switch (type) {
        case g_ack: {
            if (stage_ != Stage::hello || !ack_ok(body)) break;
            std::string login;
            put_u64(login, ticket_.player);
            put_u64(login, token_);
            put_u64(login, ticket_.expiry);
            login.append(reinterpret_cast<const char*>(ticket_.mac.data()), ticket_.mac.size());
            stage_ = Stage::login;
            queue(c_login, login);
            return true;
        }
        case g_login_ok: {
            const std::uint64_t token = r.u64();
            const std::uint32_t node = r.u32();
            const std::uint32_t last_seq = r.u32();
            const std::uint8_t flags = r.u8();
            if (!r.ok || (stage_ != Stage::login && stage_ != Stage::live)) break;
            token_ = token;
            node_ = node;
            // On a live connection: the gateway logged the session in again
            // (rule 3); commands in flight on its old link are lost.
            const bool again = stage_ == Stage::live;
            const bool fresh = !again && !(flags & login_resumed);
            if (again) ++counters_->relogins_seen;
            if ((flags & login_rolled_back) && !fresh) {
                ++counters_->rollback_logins;
                saw_rollback_login_ = true;
            }
            stage_ = Stage::live;
            settle(last_seq, flags & login_rolled_back, true, fresh, now);
            return true;
        }
        case g_login_fail: {
            const std::uint8_t why = r.u8();
            if (why < kLoginFailCodes) ++counters_->login_failures[why];
            if (LoginFail(why) == LoginFail::bad_ticket || LoginFail(why) == LoginFail::expired_ticket)
                ++counters_->errors;
            return false;  // the gateway closes; the owner connects again later
        }
        case g_downlink: {
            const auto stream = Stream(r.u8());
            const std::uint8_t flags = r.u8();
            const std::uint32_t seq = (flags & (delta_key | delta_ack)) ? r.u32() : 0;
            if (!r.ok || stage_ != Stage::live || std::uint8_t(stream) > 1) break;
            delta_.assign(r.rest());  // an aligned copy for the receiver
            const bool is_player = stream == Stream::player;
            const bool key = flags & delta_key;
            ++counters_->downlinks;
            if (resyncing_[std::uint8_t(stream)] && !key) return true;  // waiting for the key delta
            const XStatus s = is_player ? apply_player(delta_) : rx_.apply_delta(*city_, delta_, city_cursor_);
            if (!s) {  // out of step: ask for key deltas, keep the connection
                ++counters_->apply_failures;
                if (s.code() == XErrc::digest_mismatch) ++counters_->digest_mismatches;
                resync();
                return true;
            }
            if (key) {
                resyncing_[std::uint8_t(stream)] = false;
                ++counters_->key_deltas;
                counters_->key_delta_bytes += delta_.size();
                if (!is_player) ++city_keys_;
            } else {
                ++counters_->small_deltas;
                counters_->small_delta_bytes += delta_.size();
            }
            const bool rolled_back = flags & delta_rolled_back;
            const std::size_t c = (flags & delta_ack) ? waiting(seq) : npos;
            if (c != npos) finish(c, Outcome::applied, now);
            // A key delta's seq is the node's last_seq (with the ack flag too):
            // it settles the commands whose answers this session did not see.
            if (key && (c == npos || !rolled_back)) settle(seq, rolled_back, false, false, now);
            return true;
        }
        case g_result: {
            const std::uint32_t seq = r.u32();
            const std::uint8_t code = r.u8();
            if (!r.ok || code >= kResultCodes) break;
            ++counters_->results[code];
            const std::size_t i = waiting(seq);
            if (i == npos) return true;  // an older send's answer
            Command& c = cmds_[i];
            switch (Result(code)) {
                case Result::accepted: finish(i, Outcome::accepted, now); break;
                case Result::duplicate: finish(i, Outcome::duplicate, now); break;  // it ran before
                case Result::busy:
                case Result::retry_later:
                case Result::rate_limited:  // not run: again, with a new seq (rule 4)
                    c.resend_at_us = now + options_.retry_delay_us + (c.first_sent_us + seq) % options_.retry_delay_us;
                    break;
                case Result::malformed:
                case Result::refused:
                    // The replica said it was valid: the servers disagree,
                    // unless the state went back after it was chosen.
                    if (c.saw_rollback) ++counters_->stale_refused;
                    else ++counters_->errors;
                    finish(i, Outcome::refused, now, Result(code));
                    break;
            }
            return true;
        }
        case g_pong: return true;
        case g_error: ++counters_->errors; return true;  // the gateway closes after it
        default: break;
    }
    ++counters_->errors;
    return false;
}

// ---- The replica of one release ------------------------------------------------

template <typename PlayerT>
class ClientCore final : public ClientSession {
public:
    explicit ClientCore(ClientCounters& counters, ClientOptions options = {})
        : ClientSession(counters, std::move(options)) {
        auto p = XBuffer<PlayerT>::try_create(1024, maximum_capacity(kPlayerLimit));
        if (!p) status_ = XStatus(p.error());
        else player_.emplace(std::move(*p));
    }

    XBuffer<PlayerT>& player_replica() { return *player_; }

    ReplicaSummary summary() override {
        ReplicaSummary s;
        player_->read([&](const PlayerT& p) {
            s.gold = p.gold;
            s.alliance = p.alliance_id;
            s.name.assign(p.name.view());
            if constexpr (has_vip_level<PlayerT>) s.vip = p.vip_level;
        });
        s.farm = city_->read([](const game::City& c) {
            auto it = c.buildings.find(std::uint32_t(game::Building::farm));
            return it == c.buildings.end() ? 0 : it->second;
        });
        return s;
    }
    bool same_as(const game::Player& player_save, const game::City& city_save) override {
        return player_->read([&](const PlayerT& v) { return same_player(player_save, v); }) &&
               city_->read([&](const game::City& v) { return same_city(city_save, v); });
    }
    XStatus save_replicas(std::string& player_wire, std::string& city_wire) override {
        if (XStatus s = player_->try_save_verified_into(player_wire); !s) return s;
        return city_->try_save_verified_into(city_wire);
    }
    bool previous_release() const override { return !has_vip_level<PlayerT>; }

private:
    std::string hello() const override {
        return make_schema_hello<PlayerT, game::City, game::Command>(options_.label);
    }
    bool ack_ok(std::string_view ack) const override {
        return bool(read_schema_ack<PlayerT, game::City, game::Command>(ack));
    }
    XStatus apply_player(const std::string& delta) override { return rx_.apply_delta(*player_, delta, player_cursor_); }

    std::optional<XBuffer<PlayerT>> player_;
};

// ---- Commands ------------------------------------------------------------------

// Writes game::Command wires (dense, for the gateway's bounds check) into
// one reused buffer, with no exception: the fields are set inside edit(),
// and the wire comes from try_save_verified_into.
class CommandWriter {
public:
    CommandWriter() {
        auto b = XBuffer<game::Command>::try_create(256, maximum_capacity(kCommandLimit));
        if (b) buf_.emplace(std::move(*b));
    }
    bool ok() const { return buf_.has_value(); }

    XStatus write(std::uint64_t player, game::CommandKind kind, std::uint32_t target, std::int64_t arg,
                  std::string_view text, std::string& wire) {
        if (!buf_) return XStatus(XError{XErrc::invalid_state, "the command buffer was not created"});
        (void)buf_->reset();
        (void)buf_->edit(
            [&](game::Command& c) {
                c.player_id = player;
                c.kind = std::uint32_t(kind);
                c.target = target;
                c.arg = arg;
                if (!text.empty()) c.text.assign(text);
            },
            text.size() + 16);
        return buf_->try_save_verified_into(wire, XSaveOptions{.emission = XWireEmission::dense});
    }

private:
    std::optional<XBuffer<game::Command>> buf_;
};

}  // namespace gs

#endif

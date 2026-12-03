// gs_gateway: the gateway of the game server demo (demo/gameserver/README.md).
//
// Owns the client connections. Per connection: the protocol version and the
// schema handshake, a login ticket (auth.hpp), heartbeats, a frame size cap
// and a command rate limit. Per player: a session that outlives a dropped
// connection for a grace period (the client reconnects with its resume
// token). The client's login is answered only when the logic node has the
// player (l_login_ok), and every command gets an answer: the node's ack
// delta or result, or the gateway's own result (rate_limited, retry_later,
// busy).
//
// Links to a logic node: one per shard of the node. The first link (shard 0)
// learns the shard count from the node's l_ack, then the others connect; a
// player's frames travel on the link to its shard (shard_index in
// game.hpp), so the node reads them on the thread that holds the player.
// The node is linked while every shard's link is verified, all with the
// same incarnation; when one of them drops, the gateway closes the others.
//
// Failures: a session is bound to its logic node only while the links to it
// are verified. When a link drops, its sessions are suspended (commands get
// retry_later); when they are back, whether the node restarted or not, the
// gateway logs them in again at --login-rate (the rate client logins share),
// and the node's answer (with rolled_back when it had to load the player
// again) reaches the client as a g_login_ok on its live connection. Links to
// the nodes connect without blocking and back off from 100 ms to 2 s. A
// client that does not read (256 KiB unsent, over a fixed 64 KiB kernel send
// buffer) is closed and keeps its session; a node link with 4 MiB unsent
// turns new commands for its shard away with busy, at 64 MiB it is closed
// like a failed link.
// Routes a login to the player's home node (id % nodes); a node that does
// not hold the player (or is draining) answers redirect with the node that
// does (Redis owner records, which only the logic nodes read). A migration
// moves the session with l_moved, which both ends send once the target
// holds the player: the first one moves the route, the second one finds it
// moved. The gateway never parses a command: the logic node reads the
// client's bytes with XReceiver<XLink::from_client>.
#include "gs/admin.hpp"
#include "gs/auth.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "xbuffer_handshake.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <future>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <unordered_map>
#include <vector>

namespace gs {
namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

struct Options {
    std::uint32_t id = 1;
    std::uint16_t port = 7000;
    std::string bind_address = "127.0.0.1";  // the client port's address (--bind; 0.0.0.0: every interface)
    std::vector<std::string> nodes;
    int heartbeat_ms = 10000;      // a connection silent this long is closed
    int grace_ms = 15000;          // a session without a connection this long logs out
    int login_timeout_ms = 5000;   // a login the logic node does not answer in time fails
    double rate = 50;              // commands (and resync requests) per second per session (burst: twice that)
    double login_rate = 2000;      // l_login per second: client logins and logins again after a link failure
    std::uint32_t max_connections = 50000;  // client connections; one more is closed at once (0: no limit)
    std::uint16_t admin_port = 0;  // 0: no admin port
    std::string secret_file;       // the login ticket secret (required)
};

struct Peer {
    enum Kind { client, node } kind = client;
    std::uint32_t node_id = 0;
    std::uint32_t shard = 0;  // a node link: the shard of node_id it serves
    // waiting: the login went to the logic node, which has not answered yet.
    enum Stage { hello, login, waiting, live } stage = hello;
    std::uint64_t player = 0;
    std::uint64_t waiting_since_us = 0;  // stage waiting: when the client's login arrived
    double tokens = 0;
    std::uint64_t refill_us = 0;
};

struct Session {
    std::uint64_t token = 0;
    std::uint32_t node = 0;
    std::uint64_t conn = 0;  // 0: disconnected
    std::uint64_t disconnected_us = 0;
    // The binding on the logic node; commands go there only while bound.
    //   down    no verified link to the node: logged in again when it is back
    //   queued  waiting for the login rate (--login-rate)
    //   sent    l_login sent, not answered yet
    //   bound   the node holds the player for this gateway
    enum Bind : std::uint8_t { down, queued, sent, bound } bind = down;
    std::uint64_t login_sent_us = 0;
    std::uint32_t max_seq = 0;  // the highest command seq forwarded: a node that loads the player again starts there
    bool resumed = false;       // the client holds state from this session (a resume, or a login that completed)
    bool rolled_back = false;   // a login rolled the state back and no client has heard it yet
    int redirects = 0;
};

// The links to one logic node, one per shard.
struct NodeLink {
    struct ShardLink {
        std::uint64_t conn = 0;
        bool ok = false;  // its handshake passed
    };
    std::vector<ShardLink> shards;  // empty: not connecting; [0] first, the others once its l_ack names the count
    bool ok = false;                // every shard's link verified, one incarnation
    std::uint64_t started_us = 0;   // when the first link started
    std::uint32_t count = 0;        // the node's shards, from the first l_ack (0: not known yet)
    std::uint64_t incarnation = 0;
    std::uint64_t seen_incarnation = 0;  // the last one linked (to log a restart)
    Backoff backoff;
};

class Gateway {
public:
    explicit Gateway(Options o) : opt_(std::move(o)) {}
    int run();

private:
    std::uint32_t nodes() const { return std::uint32_t(opt_.nodes.size()); }
    Peer& peer(Conn& c) { return *static_cast<Peer*>(c.user); }
    void on_frame(Conn& c, std::uint8_t type, std::string_view body);
    void on_client_frame(Conn& c, Peer& p, std::uint8_t type, std::string_view body);
    void on_node_frame(Conn& c, Peer& p, std::uint8_t type, std::string_view body);
    void on_close(Conn& c);
    bool linked(std::uint32_t node) const { return node < nodes() && links_[node].ok; }
    Conn* link(std::uint32_t node, std::uint64_t player);  // the verified link to the player's shard, or null
    bool to_node(std::uint32_t node, std::uint64_t player, std::uint8_t type, std::string_view head,
                 std::string_view body = {});
    bool to_node_player(std::uint32_t node, std::uint8_t type, std::uint64_t player);
    bool connect_shard(std::uint32_t node, std::uint32_t shard);
    void close_node(std::uint32_t node);  // closes every link to the node
    void queue_login(std::uint64_t player, Session& s);
    void pump_logins();
    bool send_login(std::uint64_t player, Session& s);
    void suspend(std::uint32_t node);
    void resume(std::uint32_t node);
    bool take_token(Peer& p, std::uint64_t now);
    void send_client(Conn& c, std::uint8_t type, std::string_view head, std::string_view body);
    void result(Conn& c, std::uint32_t seq, Result code);
    void refuse_login(Conn& c, LoginFail why, const char* text);
    Conn* client_of(const Session& s, Peer::Stage stage);
    std::uint32_t route(std::uint64_t player);
    void connect_nodes();
    void tick();
    void report();
    void publish();  // the loop thread's state, for the admin thread
    std::string metrics();
    AdminResponse migrate(const AdminRequest& req);

    Options opt_;
    std::string secret_;
    Loop loop_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Peer>> peers_;  // conn id -> peer
    std::unordered_map<std::uint64_t, Session> sessions_;            // player -> session
    std::vector<NodeLink> links_;                                    // node -> link
    std::deque<std::uint64_t> login_queue_;                          // players whose session is `queued`
    double login_tokens_ = 0;
    std::uint64_t login_refill_us_ = 0;
    std::uint32_t client_conns_ = 0;
    std::uint64_t last_report_us_ = 0;
    std::uint64_t last_up_ = 0, last_down_ = 0;

    Counter logins_, resumes_, kicks_, commands_up_, downlinks_, dropped_, heartbeat_closes_, expired_,
        refused_hellos_, moved_, commands_in_, commands_unrouted_, relogins_, redirects_, login_timeouts_, resyncs_,
        node_kicks_, suspended_commands_, link_relogins_, slow_closes_, refused_connections_, link_overflows_,
        resyncs_limited_, waiting_timeouts_, former_owner_downlinks_;
    Counter results_[kResultCodes];          // results sent to clients, by code
    Counter refused_logins_[kLoginFailCodes];  // g_login_fail sent, by reason
    AdminServer admin_;
    Gauge sessions_g_, connected_g_, unbound_g_, login_queue_g_;
    std::vector<std::unique_ptr<Gauge>> node_up_;  // node -> 1 while the link is verified
};

Conn* Gateway::link(std::uint32_t node, std::uint64_t player) {
    if (!linked(node)) return nullptr;
    const NodeLink& l = links_[node];
    return loop_.find(l.shards[shard_index(player, nodes(), l.count)].conn);
}

bool Gateway::to_node(std::uint32_t node, std::uint64_t player, std::uint8_t type, std::string_view head,
                      std::string_view body) {
    Conn* c = link(node, player);
    if (!c) return false;
    loop_.send(*c, type, head, body);
    return true;
}

bool Gateway::to_node_player(std::uint32_t node, std::uint8_t type, std::uint64_t player) {
    std::string head;
    put_u64(head, player);
    return to_node(node, player, type, head);
}

// Logins go to the logic nodes at --login-rate, in arrival order: a node
// that comes back gets its sessions at a pace it can load them.
void Gateway::queue_login(std::uint64_t player, Session& s) {
    if (s.bind == Session::queued || s.bind == Session::sent) return;  // one login at a time
    if (!linked(s.node)) {
        s.bind = Session::down;  // logged in when the link is verified
        return;
    }
    s.bind = Session::queued;
    login_queue_.push_back(player);
    pump_logins();
}

void Gateway::pump_logins() {
    const std::uint64_t now = now_us();
    const double burst = std::max(1.0, opt_.login_rate / 10);  // 100 ms worth
    login_tokens_ = std::min(burst, login_tokens_ + double(now - login_refill_us_) * opt_.login_rate / 1e6);
    login_refill_us_ = now;
    while (!login_queue_.empty() && login_tokens_ >= 1) {
        const std::uint64_t player = login_queue_.front();
        login_queue_.pop_front();
        auto it = sessions_.find(player);
        if (it == sessions_.end() || it->second.bind != Session::queued) continue;  // ended or moved on meanwhile
        if (!send_login(player, it->second)) {
            it->second.bind = Session::down;
            continue;
        }
        login_tokens_ -= 1;
    }
    login_queue_g_.set(std::int64_t(login_queue_.size()));
}

bool Gateway::send_login(std::uint64_t player, Session& s) {
    std::string head;
    put_u64(head, player);
    put_u8(head, s.resumed ? login_request_resume : 0);
    head.append(3, '\0');
    put_u32(head, s.max_seq);
    if (!to_node(s.node, player, l_login, head)) return false;
    s.bind = Session::sent;
    s.login_sent_us = now_us();
    return true;
}

// The link to `node` is gone: its sessions wait (commands get retry_later).
void Gateway::suspend(std::uint32_t node) {
    std::size_t n = 0;
    for (auto& [pid, s] : sessions_) {
        if (s.node != node || s.bind == Session::down) continue;
        s.bind = Session::down;
        s.login_sent_us = 0;
        ++n;
    }
    std::fprintf(stderr, "gateway: link to node %u lost, %zu sessions suspended\n", node, n);
}

// The link to `node` is verified again: log its sessions in again, whether
// the node restarted or not (the node says whether the state went back).
void Gateway::resume(std::uint32_t node) {
    std::size_t n = 0;
    for (auto& [pid, s] : sessions_) {
        if (s.node != node || s.bind != Session::down) continue;
        queue_login(pid, s);
        ++n;
    }
    link_relogins_.add(n);
    if (n) std::fprintf(stderr, "gateway: logging %zu sessions in again on node %u\n", n, node);
}

// The session's rate: commands and resync requests share it.
bool Gateway::take_token(Peer& p, std::uint64_t now) {
    p.tokens = std::min(opt_.rate * 2, p.tokens + double(now - p.refill_us) * opt_.rate / 1e6);
    p.refill_us = now;
    if (p.tokens < 1) return false;
    p.tokens -= 1;
    return true;
}

// A frame to a client; a client that leaves kClientOutLimit unread is closed
// (its session stays for the grace period: it resumes and gets key deltas).
void Gateway::send_client(Conn& c, std::uint8_t type, std::string_view head, std::string_view body) {
    loop_.send(c, type, head, body);
    if (c.pending() > kClientOutLimit) {
        slow_closes_.add();
        loop_.close(c);
    }
}

void Gateway::result(Conn& c, std::uint32_t seq, Result code) {
    std::string body;
    put_u32(body, seq);
    put_u8(body, std::uint8_t(code));
    results_[std::size_t(code)].add();
    send_client(c, g_result, {}, body);
}

void Gateway::refuse_login(Conn& c, LoginFail why, const char* text) {
    std::string body;
    put_u8(body, std::uint8_t(why));
    body += text;
    loop_.send(c, g_login_fail, body);
    loop_.close_after_send(c);
    refused_logins_[std::size_t(why)].add();
}

// The session's connection when its peer is at `stage`.
Conn* Gateway::client_of(const Session& s, Peer::Stage stage) {
    Conn* c = s.conn ? loop_.find(s.conn) : nullptr;
    return c && peer(*c).stage == stage ? c : nullptr;
}

std::uint32_t Gateway::route(std::uint64_t player) { return home_node(player, nodes()); }

void Gateway::on_frame(Conn& c, std::uint8_t type, std::string_view body) {
    Peer& p = peer(c);
    if (p.kind == Peer::node) on_node_frame(c, p, type, body);
    else on_client_frame(c, p, type, body);
}

void Gateway::on_client_frame(Conn& c, Peer& p, std::uint8_t type, std::string_view body) {
    Reader r{body};
    switch (type) {
        case c_hello: {
            if (p.stage != Peer::hello) break;
            const std::uint32_t version = r.u32();
            if (!r.ok || version != kProtocolVersion) {
                refused_hellos_.add();
                loop_.send(c, g_error, "protocol version " + std::to_string(kProtocolVersion) + " required");
                loop_.close_after_send(c);
                return;
            }
            std::string ack;
            const XSchemaHelloResult h =
                accept_schema_hello<game::Player, game::City, game::Command>(std::string(r.rest()), ack, "gateway");
            loop_.send(c, g_ack, ack);
            if (!h.accepted()) {
                refused_hellos_.add();
                loop_.close_after_send(c);
                return;
            }
            p.stage = Peer::login;
            return;
        }
        case c_login: {
            if (p.stage != Peer::login) break;
            const std::uint64_t player = r.u64();
            const std::uint64_t token = r.u64();
            const std::uint64_t expiry = r.u64();
            const std::string_view mac = r.rest();
            if (!r.ok || player == 0 || mac.size() != kTicketMacBytes) break;
            switch (check_ticket(secret_, player, expiry, reinterpret_cast<const std::uint8_t*>(mac.data()),
                                 unix_seconds())) {
                case TicketCheck::forged: refuse_login(c, LoginFail::bad_ticket, "bad ticket"); return;
                case TicketCheck::expired: refuse_login(c, LoginFail::expired_ticket, "ticket expired"); return;
                case TicketCheck::ok: break;
            }
            auto it = sessions_.find(player);
            const bool resume = it != sessions_.end() && token != 0 && token == it->second.token;
            if (it != sessions_.end() && it->second.conn && it->second.conn != c.id) {
                // One connection per player: the newer login wins.
                if (Conn* old = loop_.find(it->second.conn)) {
                    peer(*old).stage = Peer::hello;  // its close no longer touches the session
                    loop_.send(*old, g_error, "logged in elsewhere");
                    loop_.close_after_send(*old);
                    kicks_.add();
                }
            }
            Session& s = sessions_[player];
            if (resume) {
                resumes_.add();
                s.resumed = true;
                // Bound: the node holds the player; it logs in again for new
                // baselines (key deltas) and last_seq. Otherwise a login is
                // already on its way, or waits for the link.
                if (s.bind == Session::bound) s.bind = Session::down;
            } else {
                s = Session{};
                s.token = secure_random_u64() | 1;
                s.node = route(player);
                logins_.add();
            }
            s.conn = c.id;
            s.redirects = 0;
            p.player = player;
            p.stage = Peer::waiting;  // g_login_ok when the logic node has the player
            p.waiting_since_us = now_us();
            queue_login(player, s);
            return;
        }
        case c_command: {
            if (p.stage != Peer::live) break;
            const std::uint32_t seq = r.u32();
            if (!r.ok) break;
            commands_in_.add();
            if (!take_token(p, now_us())) {
                result(c, seq, Result::rate_limited);
                return;
            }
            auto it = sessions_.find(p.player);
            if (it == sessions_.end() || it->second.bind != Session::bound) {  // suspended, or logging in again
                suspended_commands_.add();
                result(c, seq, Result::retry_later);
                return;
            }
            Session& s = it->second;
            Conn* l = link(s.node, p.player);
            if (!l) {
                commands_unrouted_.add();
                s.bind = Session::down;
                result(c, seq, Result::retry_later);
                return;
            }
            if (l->pending() > kLinkFailBytes) {  // the node stopped reading: a link failure
                link_overflows_.add();
                loop_.close(*l);
                result(c, seq, Result::retry_later);
                return;
            }
            if (l->pending() > kLinkBusyBytes) {
                result(c, seq, Result::busy);
                return;
            }
            std::string head;
            put_u64(head, p.player);
            put_u32(head, seq);
            put_u32(head, 0);
            loop_.send(*l, l_command, head, r.rest());  // the client's bytes, unchanged
            commands_up_.add();
            s.max_seq = std::max(s.max_seq, seq);
            return;
        }
        case c_resync: {
            if (p.stage != Peer::live) break;
            if (!take_token(p, now_us())) {  // each request costs the node key deltas: it counts against the rate
                resyncs_limited_.add();
                return;
            }
            if (auto it = sessions_.find(p.player); it != sessions_.end() && it->second.bind == Session::bound) {
                resyncs_.add();
                to_node_player(it->second.node, l_resync, p.player);
            }
            return;
        }
        case c_ping: loop_.send(c, g_pong, body.substr(0, 8)); return;
        case c_logout: {
            if (p.stage != Peer::live && p.stage != Peer::waiting) break;
            if (auto it = sessions_.find(p.player); it != sessions_.end() && it->second.conn == c.id) {
                to_node_player(it->second.node, l_logout, p.player);
                sessions_.erase(it);
            }
            p.stage = Peer::hello;
            loop_.close_after_send(c);
            return;
        }
        default: break;
    }
    loop_.close(c);  // a frame out of order, of an unknown type, or too short
}

void Gateway::on_node_frame(Conn& c, Peer& p, std::uint8_t type, std::string_view body) {
    Reader r{body};
    NodeLink& l = links_[p.node_id];
    const bool current = p.shard < l.shards.size() && l.shards[p.shard].conn == c.id;
    if (type == l_ack) {
        const std::uint32_t node = r.u32();
        const std::uint32_t shards = r.u32();
        const std::uint64_t incarnation = r.u64();
        if (!r.ok || node != p.node_id || shards == 0 || !current ||
            !read_schema_ack<game::Player, game::City, game::Command>(std::string(r.rest()))) {
            std::fprintf(stderr, "gateway: node %u refused the link\n", p.node_id);
            loop_.close(c);  // on_close closes the node's other links
            return;
        }
        if (p.shard == 0) {  // the shard count: the other shards' links connect now
            l.count = shards;
            l.incarnation = incarnation;
            l.shards.resize(shards);
            for (std::uint32_t k = 1; k < shards; ++k)
                if (!connect_shard(node, k)) {
                    close_node(node);
                    return;
                }
        } else if (shards != l.count || incarnation != l.incarnation) {  // the node restarted in between: again
            close_node(node);
            return;
        }
        l.shards[p.shard].ok = true;
        for (const auto& sl : l.shards)
            if (!sl.ok) return;
        if (l.seen_incarnation && l.seen_incarnation != incarnation)
            std::fprintf(stderr, "gateway: node %u restarted (new incarnation)\n", node);
        l.seen_incarnation = incarnation;
        l.ok = true;
        l.backoff.reset();
        std::fprintf(stderr, "gateway: links to node %u verified (%u shards)\n", node, shards);
        resume(node);
        return;
    }
    if (!current || !l.shards[p.shard].ok) {  // nothing before the handshake
        loop_.close(c);
        return;
    }
    const std::uint64_t player = r.u64();
    auto it = sessions_.find(player);
    Session* s = it == sessions_.end() ? nullptr : &it->second;
    switch (type) {
        case l_downlink: {
            const std::uint8_t stream = r.u8();
            const std::uint8_t flags = r.u8();
            (void)r.u16();
            const std::uint32_t seq = r.u32();
            Conn* client = s ? client_of(*s, Peer::live) : nullptr;  // not before g_login_ok
            if (!r.ok || !client) {
                dropped_.add();
                return;
            }
            // After a migration the former owner's link can still carry
            // deltas sent before it let the player go. They belong to the old
            // baselines: the new owner sends l_moved and then its key deltas
            // on one link. A key delta carries last_seq (it moves with the
            // player), and the client ends the commands acknowledged on the
            // dropped deltas as handled (protocol.hpp, rule 3). Results
            // (retry_later during the move) still go through.
            if (s->node != p.node_id) {
                former_owner_downlinks_.add();
                return;
            }
            std::string head;
            put_u8(head, stream);
            put_u8(head, flags);
            if (flags & (delta_key | delta_ack)) put_u32(head, seq);
            downlinks_.add();
            send_client(*client, g_downlink, head, r.rest());  // the delta as the logic node wrote it
            return;
        }
        case l_result: {
            const std::uint32_t seq = r.u32();
            const std::uint8_t code = r.u8();
            Conn* client = s ? client_of(*s, Peer::live) : nullptr;
            if (!r.ok || code >= kResultCodes) break;
            if (client) result(*client, seq, Result(code));
            return;
        }
        case l_login_ok: {
            const std::uint32_t last_seq = r.u32();
            const std::uint8_t flags = r.u8();
            if (!r.ok) break;
            if (!s || s->node != p.node_id) {  // the session ended or moved on meanwhile: the node need not keep it
                to_node_player(p.node_id, l_logout, player);
                return;
            }
            s->bind = Session::bound;
            s->login_sent_us = 0;
            s->redirects = 0;
            if (flags & login_rolled_back) s->rolled_back = true;
            Conn* client = client_of(*s, Peer::waiting);
            if (client) {
                Peer& cp = peer(*client);
                cp.stage = Peer::live;
                cp.tokens = opt_.rate * 2;
                cp.refill_us = now_us();
            } else {
                client = client_of(*s, Peer::live);  // logged in again: the live client hears it too (rule 3)
            }
            if (client) {
                std::string ok;
                put_u64(ok, s->token);
                put_u32(ok, s->node);
                put_u32(ok, last_seq);
                put_u8(ok, std::uint8_t(flags | (s->rolled_back ? login_rolled_back : 0) |
                                        (s->resumed ? login_resumed : 0)));
                loop_.send(*client, g_login_ok, ok);
                s->rolled_back = false;  // heard
            }
            s->resumed = true;  // from now on the client holds state from this session
            return;
        }
        case l_login_fail: {
            const std::uint8_t why = r.u8();
            r.uint(3);
            const std::uint32_t node = r.u32();
            if (!r.ok) break;
            if (!s || s->node != p.node_id) return;
            s->login_sent_us = 0;
            s->bind = Session::down;
            if (LoginFail(why) == LoginFail::redirect && node < nodes() && ++s->redirects <= 3) {
                redirects_.add();
                s->node = node;
                queue_login(player, *s);
                return;
            }
            const LoginFail reason = LoginFail(why) == LoginFail::redirect || why >= kLoginFailCodes
                                         ? LoginFail::unavailable
                                         : LoginFail(why);
            if (Conn* client = client_of(*s, Peer::waiting)) {
                peer(*client).stage = Peer::hello;
                refuse_login(*client, reason, "login failed on the logic node");
                if (!s->resumed) {
                    sessions_.erase(it);
                } else {
                    s->conn = 0;
                    s->disconnected_us = now_us();
                }
            } else if (Conn* live = client_of(*s, Peer::live)) {
                loop_.send(*live, g_error, "session lost");
                loop_.close_after_send(*live);
            }
            return;
        }
        case l_unknown: {
            if (!r.ok) break;
            if (!s || s->node != p.node_id || s->bind != Session::bound) return;  // already logging in again
            relogins_.add();
            s->node = route(player);
            s->bind = Session::down;
            queue_login(player, *s);
            return;
        }
        case l_moved: {
            const std::uint32_t node = r.u32();
            const std::uint32_t from = r.u32();
            if (!r.ok || node >= nodes()) break;
            if (!s) {  // the session ended meanwhile (its l_logout went to the old node): the new one need not keep it
                to_node_player(node, l_logout, player);
                return;
            }
            if (s->node != from) return;  // the other end's notice came first, or the session moved on
            s->node = node;
            moved_.add();
            // Bound: the new node holds the player for this gateway. A login
            // in flight went to the old node, which answers it with a
            // redirect this route no longer takes: send it here instead.
            if (s->bind == Session::sent || s->bind == Session::down) {
                s->bind = Session::down;
                queue_login(player, *s);
            } else if (s->bind == Session::bound && !linked(node)) {
                s->bind = Session::down;  // logged in when the link is verified
            }
            return;
        }
        case l_kick: {
            if (!r.ok) break;
            if (!s || s->node != p.node_id) return;
            node_kicks_.add();
            if (Conn* client = s->conn ? loop_.find(s->conn) : nullptr) {
                peer(*client).stage = Peer::hello;
                loop_.send(*client, g_error, "logged in elsewhere");
                loop_.close_after_send(*client);
            }
            sessions_.erase(it);
            return;
        }
        default: break;
    }
    loop_.close(c);
}

void Gateway::on_close(Conn& c) {
    auto it = peers_.find(c.id);
    if (it == peers_.end()) return;
    Peer& p = *it->second;
    if (p.kind == Peer::node) {
        NodeLink& l = links_[p.node_id];
        if (p.shard < l.shards.size() && l.shards[p.shard].conn == c.id) close_node(p.node_id);
    } else {
        --client_conns_;
        if (p.stage == Peer::live || p.stage == Peer::waiting) {
            if (auto s = sessions_.find(p.player); s != sessions_.end() && s->second.conn == c.id) {
                s->second.conn = 0;
                s->second.disconnected_us = now_us();
            }
        }
    }
    peers_.erase(it);
}

// Closes every link to the node; when they were all verified, its sessions
// are suspended and the links connect again at once.
void Gateway::close_node(std::uint32_t node) {
    NodeLink& l = links_[node];
    const bool was_ok = l.ok;
    std::vector<std::uint64_t> conns;
    for (const auto& sl : l.shards)
        if (sl.conn) conns.push_back(sl.conn);
    l.shards.clear();  // first: the closes below find no link of the node
    l.ok = false;
    l.count = 0;
    for (std::uint64_t id : conns)
        if (Conn* c = loop_.find(id)) loop_.close(*c);
    if (was_ok) {
        l.backoff.reset();  // try again at once
        suspend(node);
    }
}

bool Gateway::connect_shard(std::uint32_t node, std::uint32_t shard) {
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(opt_.nodes[node], host, port)) return false;
    const int fd = connect_tcp_async(host, port);
    if (fd < 0) return false;
    Conn& c = loop_.connect(fd, Framing::server, kServerFrameLimit);
    auto p = std::make_unique<Peer>();
    p->kind = Peer::node;
    p->node_id = node;
    p->shard = shard;
    c.user = p.get();
    peers_.emplace(c.id, std::move(p));
    links_[node].shards[shard] = NodeLink::ShardLink{c.id, false};
    std::string hello;
    put_u32(hello, opt_.id);
    put_u32(hello, shard);
    hello += make_schema_hello<game::Player, game::City, game::Command>("gateway-" + std::to_string(opt_.id),
                                                                         XSchemaRole::server);
    loop_.send(c, l_hello, hello);
    return true;
}

void Gateway::connect_nodes() {
    const std::uint64_t now = now_us();
    for (std::uint32_t n = 0; n < nodes(); ++n) {
        NodeLink& l = links_[n];
        if (!l.shards.empty()) {
            if (l.ok || now - l.started_us <= 3'000'000) continue;
            close_node(n);  // the handshakes did not finish
        }
        if (!l.backoff.due(now)) continue;
        l.backoff.attempt(now);
        l.shards.assign(1, NodeLink::ShardLink{});
        l.count = 0;
        l.started_us = now;
        if (!connect_shard(n, 0)) l.shards.clear();
    }
}

void Gateway::tick() {
    if (g_stop) loop_.stop();
    connect_nodes();
    const std::uint64_t now = now_us();
    std::vector<std::uint64_t> idle;
    for (auto& [id, p] : peers_) {
        if (p->kind != Peer::client) continue;
        Conn* c = loop_.find(id);
        if (c && now - c->last_recv_us > std::uint64_t(opt_.heartbeat_ms) * 1000) idle.push_back(id);
    }
    for (std::uint64_t id : idle)
        if (Conn* c = loop_.find(id)) {
            heartbeat_closes_.add();
            loop_.close(*c);
        }
    pump_logins();
    const std::uint64_t timeout = std::uint64_t(opt_.login_timeout_ms) * 1000;
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        Session& s = it->second;
        if (s.bind == Session::sent && now - s.login_sent_us > timeout) {  // the node did not answer: again
            login_timeouts_.add();
            s.bind = Session::down;
            s.login_sent_us = 0;
            queue_login(it->first, s);
        }
        if (Conn* client = client_of(s, Peer::waiting); client && now - peer(*client).waiting_since_us > timeout) {
            // No node took the login in time: the client hears it, it does not hang.
            waiting_timeouts_.add();
            peer(*client).stage = Peer::hello;
            refuse_login(*client, LoginFail::unavailable, "the logic node did not answer");
            if (!s.resumed) {
                if (s.bind == Session::sent || s.bind == Session::bound) to_node_player(s.node, l_logout, it->first);
                it = sessions_.erase(it);
                continue;
            }
            s.conn = 0;
            s.disconnected_us = now;
        }
        if (!s.conn && now - s.disconnected_us > std::uint64_t(opt_.grace_ms) * 1000) {
            to_node_player(s.node, l_logout, it->first);
            expired_.add();
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
    publish();
    report();
}

AdminResponse Gateway::migrate(const AdminRequest& req) {
    auto num = [&](const char* k, std::uint64_t& out) {
        auto it = req.query.find(k);
        if (it == req.query.end() || it->second.empty()) return false;
        char* end = nullptr;
        out = std::strtoull(it->second.c_str(), &end, 10);
        return *end == '\0';
    };
    std::uint64_t player = 0, to = 0;
    if (!num("player", player) || !num("to", to)) return AdminResponse{400, "usage: POST /migrate?player=ID&to=NODE\n"};
    // The sessions belong to the loop thread: ask it and wait.
    auto done = std::make_shared<std::promise<AdminResponse>>();
    auto answer = done->get_future();
    loop_.post([this, done, player, to] {
        auto it = sessions_.find(player);
        if (it == sessions_.end()) return done->set_value(AdminResponse{404, "no session for that player\n"});
        if (to >= nodes()) return done->set_value(AdminResponse{400, "no such node\n"});
        if (it->second.node == to) return done->set_value(AdminResponse{409, "the player is on that node\n"});
        if (it->second.bind != Session::bound)
            return done->set_value(AdminResponse{409, "the session is not bound to its node now\n"});
        std::string head;
        put_u64(head, player);
        put_u32(head, std::uint32_t(to));
        put_u32(head, 0);
        if (!to_node(it->second.node, player, l_migrate, head))
            return done->set_value(AdminResponse{503, "no link to the player's node\n"});
        done->set_value(AdminResponse{202, "migration requested\n"});
    });
    if (answer.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
        return AdminResponse{503, "the gateway loop did not answer\n"};
    return answer.get();
}

void Gateway::publish() {
    std::size_t connected = 0, unbound = 0;
    for (auto& [pid, s] : sessions_) {
        connected += s.conn != 0;
        unbound += s.bind != Session::bound;
    }
    sessions_g_.set(std::int64_t(sessions_.size()));
    connected_g_.set(std::int64_t(connected));
    unbound_g_.set(std::int64_t(unbound));
    for (std::uint32_t n = 0; n < nodes(); ++n) node_up_[n]->set(links_[n].ok ? 1 : 0);
}

std::string Gateway::metrics() {
    PromText m;
    const std::string g = PromText::label("gateway", std::to_string(opt_.id));
    m.gauge("gs_gateway_sessions", "Sessions (connected or within the grace period).", double(sessions_g_.get()), g);
    m.gauge("gs_gateway_sessions_connected", "Sessions with a connection.", double(connected_g_.get()), g);
    m.gauge("gs_gateway_sessions_unbound", "Sessions not bound to their logic node now (link down, logging in).",
            double(unbound_g_.get()), g);
    m.gauge("gs_gateway_login_queue", "Logins waiting for the login rate.", double(login_queue_g_.get()), g);
    m.counter("gs_gateway_node_relogins_total", "Sessions logged in again after their node link came back.",
              double(link_relogins_.get()), g);
    m.counter("gs_gateway_suspended_commands_total", "Commands answered retry_later: the session was not bound.",
              double(suspended_commands_.get()), g);
    m.counter("gs_gateway_slow_client_closes_total", "Client connections closed with too much output unread.",
              double(slow_closes_.get()), g);
    m.counter("gs_gateway_refused_connections_total", "Client connections closed at once: --max-connections.",
              double(refused_connections_.get()), g);
    m.counter("gs_gateway_link_overflows_total", "Logic node links closed with too much output unsent.",
              double(link_overflows_.get()), g);
    m.counter("gs_gateway_resyncs_limited_total", "Resync requests over the session's rate (dropped).",
              double(resyncs_limited_.get()), g);
    m.counter("gs_gateway_waiting_timeouts_total", "Client logins refused: no node answered in time.",
              double(waiting_timeouts_.get()), g);
    m.counter("gs_gateway_logins_total", "New sessions.", double(logins_.get()), g);
    m.counter("gs_gateway_resumes_total", "Sessions resumed with their token.", double(resumes_.get()), g);
    m.counter("gs_gateway_kicks_total", "Connections closed by a newer login of the same player.", double(kicks_.get()), g);
    m.counter("gs_gateway_node_kicks_total", "Sessions a logic node ended (the player logged in elsewhere).",
              double(node_kicks_.get()), g);
    m.counter("gs_gateway_expired_total", "Sessions logged out after the grace period.", double(expired_.get()), g);
    m.counter("gs_gateway_heartbeat_closes_total", "Connections closed for silence.", double(heartbeat_closes_.get()), g);
    m.counter("gs_gateway_refused_hellos_total", "Hellos refused (protocol version or schema).",
              double(refused_hellos_.get()), g);
    for (std::size_t i = 1; i < kLoginFailCodes; ++i) {
        if (LoginFail(i) == LoginFail::redirect) continue;
        m.counter("gs_gateway_refused_logins_total", "Logins refused, by reason.", double(refused_logins_[i].get()),
                  g + "," + PromText::label("reason", login_fail_name(LoginFail(i))));
    }
    m.counter("gs_gateway_login_timeouts_total", "l_login the logic node did not answer in time (sent again).",
              double(login_timeouts_.get()), g);
    m.counter("gs_gateway_relogins_total", "Sessions logged in again after a node did not hold the player.",
              double(relogins_.get()), g);
    m.counter("gs_gateway_redirects_total", "Logins a node sent to another node.", double(redirects_.get()), g);
    m.counter("gs_gateway_commands_in_total", "Commands received from clients.", double(commands_in_.get()), g);
    m.counter("gs_gateway_commands_out_total", "Commands forwarded to logic nodes.", double(commands_up_.get()), g);
    m.counter("gs_gateway_commands_unrouted_total", "Commands answered retry_later: the link to the node had just gone.",
              double(commands_unrouted_.get()), g);
    for (std::size_t i = 0; i < kResultCodes; ++i)
        m.counter("gs_gateway_results_total", "Command results sent to clients (the gateway's and the nodes'), by code.",
                  double(results_[i].get()), g + "," + PromText::label("code", result_name(Result(i))));
    m.counter("gs_gateway_resyncs_total", "Key delta requests from clients.", double(resyncs_.get()), g);
    m.counter("gs_gateway_downlinks_total", "Downlink frames sent to clients.", double(downlinks_.get()), g);
    m.counter("gs_gateway_dropped_downlinks_total", "Downlinks for a player with no live connection.",
              double(dropped_.get()), g);
    m.counter("gs_gateway_moves_total", "Session routes changed by a migration.", double(moved_.get()), g);
    m.counter("gs_gateway_former_owner_downlinks_total",
              "Downlinks from a logic node that no longer holds the session (in flight when it moved), dropped.",
              double(former_owner_downlinks_.get()), g);
    for (std::uint32_t n = 0; n < nodes(); ++n)
        m.gauge("gs_gateway_node_up", "1 while the links to every shard of the logic node are verified.",
                double(node_up_[n]->get()),
                g + "," + PromText::label("node", std::to_string(n)));
    m.gauge("gs_loop_max_stall_seconds", "The longest loop iteration since start.", double(loop_.max_stall_us()) / 1e6, g);
    m.gauge("gs_loop_pending_out_bytes", "Bytes queued on all connections and not yet written.",
            double(loop_.pending_out()), g);
    m.gauge("gs_loop_connections", "Open connections (clients and logic nodes).", double(loop_.open_connections()), g);
    process_metrics(m);
    return m.str();
}

void Gateway::report() {
    const std::uint64_t now = now_us();
    if (now - last_report_us_ < 5'000'000) return;
    const double secs = double(now - last_report_us_) / 1e6;
    std::size_t online = 0;
    for (auto& [pid, s] : sessions_) online += s.conn != 0;
    std::fprintf(stderr,
                 "gateway %u: sessions %zu (%zu connected) | up %.0f cmd/s, rate-limited %llu | down %.0f frames/s, "
                 "dropped %llu | logins %llu resumes %llu kicks %llu expired %llu heartbeat-closed %llu moved %llu "
                 "relogins %llu (after a link failure %llu) | suspended commands %llu, slow clients closed %llu\n",
                 opt_.id, sessions_.size(), online, double(commands_up_.get() - last_up_) / secs,
                 ull(results_[std::size_t(Result::rate_limited)].get()), double(downlinks_.get() - last_down_) / secs,
                 ull(dropped_.get()), ull(logins_.get()), ull(resumes_.get()), ull(kicks_.get()), ull(expired_.get()),
                 ull(heartbeat_closes_.get()), ull(moved_.get()), ull(relogins_.get()), ull(link_relogins_.get()),
                 ull(suspended_commands_.get()), ull(slow_closes_.get()));
    last_report_us_ = now;
    last_up_ = commands_up_.get();
    last_down_ = downlinks_.get();
}

int Gateway::run() {
    std::string error;
    if (!read_secret_file(opt_.secret_file, secret_, error)) {
        std::fprintf(stderr, "gs_gateway: %s\n", error.c_str());
        return 2;
    }
    const int lfd = listen_tcp(opt_.port, opt_.bind_address);
    if (lfd < 0) {
        std::fprintf(stderr, "gs_gateway: cannot listen on %s:%u\n", opt_.bind_address.c_str(), opt_.port);
        return 1;
    }
    links_.assign(nodes(), NodeLink{});
    login_tokens_ = std::max(1.0, opt_.login_rate / 10);
    login_refill_us_ = now_us();
    for (std::uint32_t n = 0; n < nodes(); ++n) node_up_.push_back(std::make_unique<Gauge>());
    if (opt_.admin_port) {
        admin_.route("GET", "/metrics", [this](const AdminRequest&) {
            return AdminResponse{200, metrics(), "text/plain; version=0.0.4; charset=utf-8"};
        });
        admin_.route("GET", "/healthz", [](const AdminRequest&) { return AdminResponse{200, "ok\n"}; });
        admin_.route("POST", "/migrate", [this](const AdminRequest& req) { return migrate(req); });
        if (!admin_.start(opt_.admin_port)) {
            std::fprintf(stderr, "gs_gateway: cannot listen on admin port %u\n", opt_.admin_port);
            return 1;
        }
    }
    loop_.listen(lfd, Framing::client, kClientFrameLimit, [this](Conn& c) {
        if (opt_.max_connections && client_conns_ >= opt_.max_connections) {
            refused_connections_.add();
            loop_.close(c);
            return;
        }
        ++client_conns_;
        ::setsockopt(c.fd, SOL_SOCKET, SO_SNDBUF, &kClientSendBuffer, sizeof kClientSendBuffer);
        auto p = std::make_unique<Peer>();
        c.user = p.get();
        peers_.emplace(c.id, std::move(p));
    });
    loop_.on_frame([this](Conn& c, std::uint8_t t, std::string_view b) { on_frame(c, t, b); });
    loop_.on_close([this](Conn& c) { on_close(c); });
    std::fprintf(stderr, "gateway %u: listening on %u, %u logic nodes, protocol %u\n", opt_.id, opt_.port, nodes(),
                 kProtocolVersion);
    last_report_us_ = now_us();
    loop_.run(100, [this] { tick(); });
    admin_.stop();
    return 0;
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    for (;;) {
        const auto comma = s.find(',', start);
        out.push_back(s.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (comma == std::string::npos) return out;
        start = comma + 1;
    }
}

const char* const kUsage =
    "usage: gs_gateway --port P --nodes h:p,h:p --auth-secret-file FILE [--id N] [--bind IPv4]\n"
    "                  [--heartbeat-ms MS] [--grace-ms MS] [--login-timeout-ms MS] [--rate CMDS]\n"
    "                  [--login-rate LOGINS] [--max-connections N] [--admin-port P]\n";

}  // namespace
}  // namespace gs

int main(int argc, char** argv) {
    gs::Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--id") o.id = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--port") o.port = std::uint16_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--bind") o.bind_address = v;
        else if (k == "--nodes") o.nodes = gs::split(v);
        else if (k == "--heartbeat-ms") o.heartbeat_ms = std::atoi(v.c_str());
        else if (k == "--grace-ms") o.grace_ms = std::atoi(v.c_str());
        else if (k == "--login-timeout-ms") o.login_timeout_ms = std::atoi(v.c_str());
        else if (k == "--rate") o.rate = std::atof(v.c_str());
        else if (k == "--login-rate") o.login_rate = std::atof(v.c_str());
        else if (k == "--max-connections") o.max_connections = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--admin-port") o.admin_port = std::uint16_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--auth-secret-file") o.secret_file = v;
        else {
            std::fprintf(stderr, "%s", gs::kUsage);
            return 2;
        }
    }
    if (o.nodes.empty() || o.secret_file.empty()) {
        std::fprintf(stderr, "gs_gateway: --nodes and --auth-secret-file are required\n%s", gs::kUsage);
        return 2;
    }
    std::signal(SIGINT, gs::on_signal);
    std::signal(SIGTERM, gs::on_signal);
    gs::Gateway g(o);
    return g.run();
}

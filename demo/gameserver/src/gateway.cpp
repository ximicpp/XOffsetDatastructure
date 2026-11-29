// gs_gateway: the gateway of the game server demo (demo/gameserver/README.md).
//
// Owns the client connections. Per connection: the protocol version and the
// schema handshake, a login ticket (auth.hpp), heartbeats, a frame size cap
// and a command rate limit. Per player: a session that outlives a dropped
// connection for a grace period (the client reconnects with its resume
// token). The client's login is answered only when the logic node has the
// player (l_login_ok), and every command gets an answer: the node's ack
// delta or result, or the gateway's own result (rate_limited, retry_later).
// Routes every command to the logic node that owns the player (the
// directory in Redis, else the player's home node) and never parses a
// command: the logic node reads the client's bytes with
// XReceiver<XLink::from_client>.
#include "gs/admin.hpp"
#include "gs/auth.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "gs/redis.hpp"
#include "xoffset_handshake.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <string>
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
    std::vector<std::string> nodes;
    std::string redis = "127.0.0.1:6379";
    int heartbeat_ms = 10000;      // a connection silent this long is closed
    int grace_ms = 15000;          // a session without a connection this long logs out
    int login_timeout_ms = 5000;   // a login the logic node does not answer in time fails
    double rate = 50;              // commands per second per session (burst: twice that)
    std::uint16_t admin_port = 0;  // 0: no admin port
    std::string secret_file;       // the login ticket secret (required)
};

struct Peer {
    enum Kind { client, node } kind = client;
    std::uint32_t node_id = 0;
    // waiting: the login went to the logic node, which has not answered yet.
    enum Stage { hello, login, waiting, live } stage = hello;
    std::uint64_t player = 0;
    double tokens = 0;
    std::uint64_t refill_us = 0;
};

struct Session {
    std::uint64_t token = 0;
    std::uint32_t node = 0;
    std::uint64_t conn = 0;  // 0: disconnected
    std::uint64_t disconnected_us = 0;
    std::uint64_t login_sent_us = 0;  // nonzero while an l_login is unanswered
    std::uint32_t max_seq = 0;        // the highest command seq forwarded: a node that loads the player again starts there
    bool resumed = false;             // the client's login resumed this session with its token
    int redirects = 0;
};

struct NodeLink {
    std::uint64_t conn = 0;
    bool ok = false;  // the handshake passed
    std::uint32_t shards = 0;
    std::uint64_t incarnation = 0;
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
    bool to_node(std::uint32_t node, std::uint8_t type, std::string_view head, std::string_view body = {});
    bool to_node_player(std::uint32_t node, std::uint8_t type, std::uint64_t player);
    bool send_login(std::uint64_t player, Session& s);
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
    Redis redis_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Peer>> peers_;  // conn id -> peer
    std::unordered_map<std::uint64_t, Session> sessions_;            // player -> session
    std::vector<NodeLink> links_;                                    // node -> link
    std::uint64_t last_report_us_ = 0;
    std::uint64_t last_up_ = 0, last_down_ = 0;

    Counter logins_, resumes_, kicks_, commands_up_, downlinks_, dropped_, heartbeat_closes_, expired_,
        refused_hellos_, moved_, commands_in_, commands_unrouted_, relogins_, redirects_, login_timeouts_, resyncs_,
        node_kicks_;
    Counter results_[kResultCodes];          // results sent to clients, by code
    Counter refused_logins_[kLoginFailCodes];  // g_login_fail sent, by reason
    AdminServer admin_;
    Gauge sessions_g_, connected_g_;
    std::vector<std::unique_ptr<Gauge>> node_up_;  // node -> 1 while the link is verified
};

bool Gateway::to_node(std::uint32_t node, std::uint8_t type, std::string_view head, std::string_view body) {
    Conn* c = node < nodes() && links_[node].conn ? loop_.find(links_[node].conn) : nullptr;
    if (!c || !links_[node].ok) return false;
    loop_.send(*c, type, head, body);
    return true;
}

bool Gateway::to_node_player(std::uint32_t node, std::uint8_t type, std::uint64_t player) {
    std::string head;
    put_u64(head, player);
    return to_node(node, type, head);
}

bool Gateway::send_login(std::uint64_t player, Session& s) {
    std::string head;
    put_u64(head, player);
    put_u8(head, s.resumed ? login_request_resume : 0);
    head.append(3, '\0');
    put_u32(head, s.max_seq);
    if (!to_node(s.node, l_login, head)) return false;
    s.login_sent_us = now_us();
    return true;
}

void Gateway::result(Conn& c, std::uint32_t seq, Result code) {
    std::string body;
    put_u32(body, seq);
    put_u8(body, std::uint8_t(code));
    loop_.send(c, g_result, body);
    results_[std::size_t(code)].add();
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

std::uint32_t Gateway::route(std::uint64_t player) {
    if (auto v = redis_.get(route_key(player))) {
        const unsigned long n = std::strtoul(v->c_str(), nullptr, 10);
        if (n < nodes()) return std::uint32_t(n);
    }
    return home_node(player, nodes());
}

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
            } else {
                s = Session{};
                s.token = secure_random_u64() | 1;
                s.node = route(player);
                logins_.add();
            }
            s.conn = c.id;
            s.resumed = resume;
            s.redirects = 0;
            p.player = player;
            p.stage = Peer::waiting;  // g_login_ok when the logic node has the player
            if (!send_login(player, s)) {
                p.stage = Peer::hello;
                s.conn = 0;
                s.disconnected_us = now_us();
                if (!resume) sessions_.erase(player);
                refuse_login(c, LoginFail::unavailable, "logic node unavailable");
            }
            return;
        }
        case c_command: {
            if (p.stage != Peer::live) break;
            const std::uint32_t seq = r.u32();
            if (!r.ok) break;
            commands_in_.add();
            const std::uint64_t now = now_us();
            p.tokens = std::min(opt_.rate * 2, p.tokens + double(now - p.refill_us) * opt_.rate / 1e6);
            p.refill_us = now;
            if (p.tokens < 1) {
                result(c, seq, Result::rate_limited);
                return;
            }
            p.tokens -= 1;
            auto it = sessions_.find(p.player);
            if (it == sessions_.end() || it->second.login_sent_us) {  // logging in again (l_unknown)
                result(c, seq, Result::retry_later);
                return;
            }
            std::string head;
            put_u64(head, p.player);
            put_u32(head, seq);
            put_u32(head, 0);
            if (to_node(it->second.node, l_command, head, r.rest())) {  // the client's bytes, unchanged
                commands_up_.add();
                it->second.max_seq = std::max(it->second.max_seq, seq);
            } else {
                commands_unrouted_.add();
                result(c, seq, Result::retry_later);
            }
            return;
        }
        case c_resync: {
            if (p.stage != Peer::live) break;
            if (auto it = sessions_.find(p.player); it != sessions_.end()) {
                resyncs_.add();
                to_node_player(it->second.node, l_resync, p.player);
            }
            return;
        }
        case c_ping: loop_.send(c, g_pong, body.substr(0, 8)); return;
        case c_logout: {
            if (p.stage != Peer::live && p.stage != Peer::waiting) break;
            if (auto it = sessions_.find(p.player); it != sessions_.end()) {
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
    if (type == l_ack) {
        const std::uint32_t node = r.u32();
        const std::uint32_t shards = r.u32();
        const std::uint64_t incarnation = r.u64();
        if (!r.ok || node != p.node_id ||
            !read_schema_ack<game::Player, game::City, game::Command>(std::string(r.rest()))) {
            std::fprintf(stderr, "gateway: node %u refused the link\n", p.node_id);
            loop_.close(c);
            return;
        }
        NodeLink& l = links_[node];
        if (l.incarnation && l.incarnation != incarnation)
            std::fprintf(stderr, "gateway: node %u restarted (new incarnation)\n", node);
        l.ok = true;
        l.shards = shards;
        l.incarnation = incarnation;
        std::fprintf(stderr, "gateway: link to node %u verified (%u shards)\n", node, shards);
        return;
    }
    if (!links_[p.node_id].ok) {  // nothing before the handshake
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
            std::string head;
            put_u8(head, stream);
            put_u8(head, flags);
            if (flags & (delta_key | delta_ack)) put_u32(head, seq);
            downlinks_.add();
            loop_.send(*client, g_downlink, head, r.rest());  // the delta as the logic node wrote it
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
            if (!s) {  // the session ended meanwhile: the node need not keep the player
                to_node_player(p.node_id, l_logout, player);
                return;
            }
            s->login_sent_us = 0;
            s->redirects = 0;
            s->node = p.node_id;
            if (Conn* client = client_of(*s, Peer::waiting)) {
                Peer& cp = peer(*client);
                cp.stage = Peer::live;
                cp.tokens = opt_.rate * 2;
                cp.refill_us = now_us();
                std::string ok;
                put_u64(ok, s->token);
                put_u32(ok, s->node);
                put_u32(ok, last_seq);
                put_u8(ok, std::uint8_t(flags | (s->resumed ? login_resumed : 0)));
                loop_.send(*client, g_login_ok, ok);
            }
            // A live client (logged in again after l_unknown) learns last_seq from the key deltas.
            return;
        }
        case l_login_fail: {
            const std::uint8_t why = r.u8();
            r.uint(3);
            const std::uint32_t node = r.u32();
            if (!r.ok) break;
            if (!s) return;
            s->login_sent_us = 0;
            if (LoginFail(why) == LoginFail::redirect && node < nodes() && ++s->redirects <= 3) {
                redirects_.add();
                s->node = node;
                if (send_login(player, *s)) return;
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
            if (!s || s->login_sent_us) return;  // already logging in again
            relogins_.add();
            s->node = route(player);
            s->resumed = true;  // the client holds state from this session
            send_login(player, *s);
            return;
        }
        case l_moved: {
            const std::uint32_t node = r.u32();
            if (r.ok && s && node < nodes()) {
                s->node = node;
                moved_.add();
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
        links_[p.node_id].ok = false;
        links_[p.node_id].conn = 0;
        std::fprintf(stderr, "gateway: link to node %u lost\n", p.node_id);
    } else if (p.stage == Peer::live || p.stage == Peer::waiting) {
        if (auto s = sessions_.find(p.player); s != sessions_.end() && s->second.conn == c.id) {
            s->second.conn = 0;
            s->second.disconnected_us = now_us();
        }
    }
    peers_.erase(it);
}

void Gateway::connect_nodes() {
    for (std::uint32_t n = 0; n < nodes(); ++n) {
        if (links_[n].conn && loop_.find(links_[n].conn)) continue;
        std::string host;
        std::uint16_t port = 0;
        if (!parse_host_port(opt_.nodes[n], host, port)) continue;
        const int fd = connect_tcp(host, port);
        if (fd < 0) continue;
        Conn& c = loop_.adopt(fd, Framing::server, kServerFrameLimit);
        auto p = std::make_unique<Peer>();
        p->kind = Peer::node;
        p->node_id = n;
        c.user = p.get();
        peers_.emplace(c.id, std::move(p));
        links_[n].conn = c.id;
        links_[n].ok = false;
        std::string hello;
        put_u32(hello, opt_.id);
        put_u32(hello, 0);
        hello += make_schema_hello<game::Player, game::City, game::Command>("gateway-" + std::to_string(opt_.id),
                                                                             XSchemaRole::server);
        loop_.send(c, l_hello, hello);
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
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        Session& s = it->second;
        if (s.login_sent_us && now - s.login_sent_us > std::uint64_t(opt_.login_timeout_ms) * 1000) {
            // The logic node did not answer: the client hears it, it does not hang.
            login_timeouts_.add();
            s.login_sent_us = 0;
            if (Conn* client = client_of(s, Peer::waiting)) {
                peer(*client).stage = Peer::hello;
                refuse_login(*client, LoginFail::unavailable, "the logic node did not answer");
                if (!s.resumed) {
                    to_node_player(s.node, l_logout, it->first);
                    it = sessions_.erase(it);
                    continue;
                }
                s.conn = 0;
                s.disconnected_us = now;
            }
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
        std::string head;
        put_u64(head, player);
        put_u32(head, std::uint32_t(to));
        put_u32(head, 0);
        if (!to_node(it->second.node, l_migrate, head))
            return done->set_value(AdminResponse{503, "no link to the player's node\n"});
        done->set_value(AdminResponse{202, "migration requested\n"});
    });
    if (answer.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
        return AdminResponse{503, "the gateway loop did not answer\n"};
    return answer.get();
}

void Gateway::publish() {
    std::size_t connected = 0;
    for (auto& [pid, s] : sessions_) connected += s.conn != 0;
    sessions_g_.set(std::int64_t(sessions_.size()));
    connected_g_.set(std::int64_t(connected));
    for (std::uint32_t n = 0; n < nodes(); ++n)
        node_up_[n]->set(links_[n].conn && links_[n].ok && loop_.find(links_[n].conn) ? 1 : 0);
}

std::string Gateway::metrics() {
    PromText m;
    const std::string g = PromText::label("gateway", std::to_string(opt_.id));
    m.gauge("gs_gateway_sessions", "Sessions (connected or within the grace period).", double(sessions_g_.get()), g);
    m.gauge("gs_gateway_sessions_connected", "Sessions with a connection.", double(connected_g_.get()), g);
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
    m.counter("gs_gateway_login_timeouts_total", "Logins the logic node did not answer in time.",
              double(login_timeouts_.get()), g);
    m.counter("gs_gateway_relogins_total", "Sessions logged in again after a node did not hold the player.",
              double(relogins_.get()), g);
    m.counter("gs_gateway_redirects_total", "Logins a node sent to another node.", double(redirects_.get()), g);
    m.counter("gs_gateway_commands_in_total", "Commands received from clients.", double(commands_in_.get()), g);
    m.counter("gs_gateway_commands_out_total", "Commands forwarded to logic nodes.", double(commands_up_.get()), g);
    m.counter("gs_gateway_commands_unrouted_total", "Commands answered retry_later: no verified link to the node.",
              double(commands_unrouted_.get()), g);
    for (std::size_t i = 0; i < kResultCodes; ++i)
        m.counter("gs_gateway_results_total", "Command results sent to clients (the gateway's and the nodes'), by code.",
                  double(results_[i].get()), g + "," + PromText::label("code", result_name(Result(i))));
    m.counter("gs_gateway_resyncs_total", "Key delta requests from clients.", double(resyncs_.get()), g);
    m.counter("gs_gateway_downlinks_total", "Downlink frames sent to clients.", double(downlinks_.get()), g);
    m.counter("gs_gateway_dropped_downlinks_total", "Downlinks for a player with no live connection.",
              double(dropped_.get()), g);
    m.counter("gs_gateway_moves_total", "Session routes changed by a migration.", double(moved_.get()), g);
    for (std::uint32_t n = 0; n < nodes(); ++n)
        m.gauge("gs_gateway_node_up", "1 while the link to the logic node is verified.", double(node_up_[n]->get()),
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
                 "relogins %llu\n",
                 opt_.id, sessions_.size(), online, double(commands_up_.get() - last_up_) / secs,
                 ull(results_[std::size_t(Result::rate_limited)].get()), double(downlinks_.get() - last_down_) / secs,
                 ull(dropped_.get()), ull(logins_.get()), ull(resumes_.get()), ull(kicks_.get()), ull(expired_.get()),
                 ull(heartbeat_closes_.get()), ull(moved_.get()), ull(relogins_.get()));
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
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(opt_.redis, host, port) || !redis_.connect(host, port)) {
        std::fprintf(stderr, "gs_gateway: cannot connect to redis %s\n", opt_.redis.c_str());
        return 1;
    }
    const int lfd = listen_tcp(opt_.port);
    if (lfd < 0) {
        std::fprintf(stderr, "gs_gateway: cannot listen on %u\n", opt_.port);
        return 1;
    }
    links_.assign(nodes(), NodeLink{});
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
    "usage: gs_gateway --port P --nodes h:p,h:p --auth-secret-file FILE [--id N] [--redis h:p]\n"
    "                  [--heartbeat-ms MS] [--grace-ms MS] [--login-timeout-ms MS] [--rate CMDS] [--admin-port P]\n";

}  // namespace
}  // namespace gs

int main(int argc, char** argv) {
    gs::Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--id") o.id = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--port") o.port = std::uint16_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--nodes") o.nodes = gs::split(v);
        else if (k == "--redis") o.redis = v;
        else if (k == "--heartbeat-ms") o.heartbeat_ms = std::atoi(v.c_str());
        else if (k == "--grace-ms") o.grace_ms = std::atoi(v.c_str());
        else if (k == "--login-timeout-ms") o.login_timeout_ms = std::atoi(v.c_str());
        else if (k == "--rate") o.rate = std::atof(v.c_str());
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

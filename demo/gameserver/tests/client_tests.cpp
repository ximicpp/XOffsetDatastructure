// Unit tests of the client core (client_core.hpp), in memory: a fake
// gateway answers the hello, the login and the commands with the frames the
// real one sends, and builds the key and small deltas from a server-side
// Player and City. Covers the handshake and the ticket, the replicas of both
// releases (game_v1::Player applies the current release's deltas), every
// command outcome (ack delta, accepted, duplicate, refused, busy and its
// resend with a new seq, timeout), the session resume (in-flight commands
// at or below last_seq ran, the others go again with the same seq), a key
// delta on a live session (the commands at or below its last_seq ran), a
// rollback, a delta out of step (resync), bytes in any pieces, the frame
// limit and the command writer. It uses no exception, like the client: CTest
// runs it with exceptions and without them (gs_client_tests_noexc), and the
// Windows build runs the no-exception one under MSVC.
#include "gs/client_core.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failed = 0;
int g_checks = 0;

#define CHECK(cond)                                                                          \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failed;                                                                      \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                                    \
    } while (0)

using namespace gs;

struct Frame {
    std::uint8_t type = 0;
    std::string body;
};

// The frames in a client core's output (and clears it).
std::vector<Frame> frames_of(ClientSession& c) {
    std::vector<Frame> out;
    bool bad = false;
    std::string& bytes = c.output();
    split_frames(bytes, 1 << 20, bad, [&](std::uint8_t type, std::string_view body) {
        out.push_back(Frame{type, std::string(body)});
        return true;
    });
    CHECK(!bad);
    bytes.clear();
    return out;
}

std::string frame(std::uint8_t type, std::string_view body) {
    std::string f;
    append_frame(f, type, {}, body);
    return f;
}

// The server side of one player: its state and what the client holds.
struct FakeServer {
    FakeServer() {
        auto p = XBuffer<game::Player>::try_create(1024, maximum_capacity(kPlayerLimit));
        auto c = XBuffer<game::City>::try_create(512, maximum_capacity(kCityLimit));
        CHECK(bool(p) && bool(c));
        player.emplace(std::move(*p));
        city.emplace(std::move(*c));
        CHECK(player->edit([](game::Player& v) {
            v.player_id = kPlayer;
            v.city_id = kPlayer;
            v.gold = 500;
            v.level = 1;
            v.name.assign("p");
            v.heroes.emplace_back().id = 1;
            v.items[7] = 3;
        }, 256));
        CHECK(city->edit([](game::City& v) {
            v.city_id = kPlayer;
            v.owner_id = kPlayer;
            v.buildings[std::uint32_t(game::Building::farm)] = 2;
        }, 64));
    }
    static constexpr std::uint64_t kPlayer = 100123;

    // g_downlink of one stream: u8 stream, u8 flags, [u32 seq], delta. Empty: no change.
    template <typename T>
    std::string downlink(XBuffer<T>& b, XDeltaBaseline& base, Stream s, std::uint8_t flags, std::uint32_t seq) {
        std::string delta;
        auto made = b.try_save_delta_into(delta, base);
        CHECK(bool(made));
        if (!made || made->empty) return {};
        if (made->key) flags |= delta_key;
        std::string body;
        put_u8(body, std::uint8_t(s));
        put_u8(body, flags);
        if (flags & (delta_key | delta_ack)) put_u32(body, seq);
        body += delta;
        return frame(g_downlink, body);
    }
    std::string player_delta(std::uint8_t flags = 0, std::uint32_t seq = 0) {
        return downlink(*player, player_base, Stream::player, flags, seq);
    }
    std::string city_delta(std::uint8_t flags = 0, std::uint32_t seq = 0) {
        return downlink(*city, city_base, Stream::city, flags, seq);
    }
    // Both key deltas, as after a login (baselines reset).
    std::string key_deltas(std::uint32_t last_seq, std::uint8_t flags = 0) {
        player_base.reset();
        city_base.reset();
        return player_delta(flags, last_seq) + city_delta(flags, last_seq);
    }
    static std::string result(std::uint32_t seq, Result r) {
        std::string b;
        put_u32(b, seq);
        put_u8(b, std::uint8_t(r));
        return frame(g_result, b);
    }
    static std::string login_ok(std::uint64_t token, std::uint32_t node, std::uint32_t last_seq, std::uint8_t flags) {
        std::string b;
        put_u64(b, token);
        put_u32(b, node);
        put_u32(b, last_seq);
        put_u8(b, flags);
        return frame(g_login_ok, b);
    }
    // Answers a hello: true when the schema was accepted.
    static bool answer_hello(const Frame& hello, std::string& reply) {
        Reader r{hello.body};
        if (r.u32() != kProtocolVersion) return false;
        std::string ack;
        const XSchemaHelloResult h = accept_schema_hello<game::Player, game::City, game::Command>(r.rest(), ack, "test");
        reply = frame(g_ack, ack);
        return h.accepted();
    }
    void add_gold(std::int64_t n) {
        CHECK(player->edit([&](game::Player& v) { v.gold += n; }));
    }

    std::optional<XBuffer<game::Player>> player;
    std::optional<XBuffer<game::City>> city;
    XDeltaBaseline player_base, city_base;
};

std::uint32_t seq_of(const Frame& f) {
    Reader r{f.body};
    return r.u32();
}

// Handshake and login of `c` against `s`; the login body's token is returned.
template <typename PlayerT>
std::uint64_t log_in(ClientCore<PlayerT>& c, FakeServer& s, std::uint64_t now, std::uint32_t last_seq,
                     std::uint8_t login_flags, std::uint64_t token = 77) {
    c.connected(now);
    auto out = frames_of(c);
    CHECK(out.size() == 1 && out[0].type == c_hello);
    std::string ack;
    CHECK(!out.empty() && FakeServer::answer_hello(out[0], ack));
    CHECK(c.receive(ack, now));
    out = frames_of(c);
    CHECK(out.size() == 1 && out[0].type == c_login);
    std::uint64_t sent_token = ~0ull;
    if (!out.empty()) {
        Reader r{out[0].body};
        CHECK(r.u64() == FakeServer::kPlayer);
        sent_token = r.u64();
        const std::uint64_t expiry = r.u64();
        const std::string_view mac = r.rest();
        const Digest want = sign_ticket("0123456789abcdef", FakeServer::kPlayer, expiry);
        CHECK(mac.size() == 32 && mac == std::string_view(reinterpret_cast<const char*>(want.data()), want.size()));
    }
    CHECK(c.receive(FakeServer::login_ok(token, 1, last_seq, login_flags), now));
    CHECK(c.receive(s.key_deltas(last_seq, (login_flags & login_rolled_back) ? delta_rolled_back : 0), now));
    CHECK(c.ready());
    return sent_token;
}

void test_session() {
    ClientCounters counters;
    ClientCore<game::Player> c(counters);
    CHECK(c.ok());
    c.set_ticket(sign_login_ticket("0123456789abcdef", FakeServer::kPlayer, 2'000'000'000));
    std::vector<CommandDone> done;
    c.on_done([&](const CommandDone& d) { done.push_back(d); });
    FakeServer s;
    std::uint64_t now = 1'000'000;
    CHECK(!c.ready());
    CHECK(log_in(c, s, now, 0, 0) == 0);  // a new session: no token yet
    CHECK(c.token() == 77 && c.node() == 1);
    ReplicaSummary r = c.summary();
    CHECK(r.gold == 500 && r.farm == 2 && r.name == "p" && r.vip == 0);
    CHECK(counters.key_deltas == 2);
    CHECK(s.player->read([&](const game::Player& p) {
        return s.city->read([&](const game::City& v) { return c.same_as(p, v); });
    }));

    // Applied: the small delta carries the ack.
    CommandWriter w;
    std::string wire;
    CHECK(w.ok() && bool(w.write(FakeServer::kPlayer, game::CommandKind::collect, 0, 0, {}, wire)));
    CHECK(c.send_command(wire, now, 11) == 1);
    auto out = frames_of(c);
    CHECK(out.size() == 1 && out[0].type == c_command && seq_of(out[0]) == 1);
    s.add_gold(10);
    CHECK(c.receive(s.player_delta(delta_ack, 1), now + 900));
    CHECK(done.size() == 1 && done[0].tag == 11 && done[0].outcome == Outcome::applied && done[0].timed());
    CHECK(c.summary().gold == 510 && !c.in_flight());

    // busy: not run; the tick sends it again with a new seq, then accepted.
    done.clear();
    CHECK(c.send_command(wire, now, 12) == 2);
    frames_of(c);
    CHECK(c.receive(FakeServer::result(2, Result::busy), now));
    CHECK(done.empty() && c.in_flight());
    c.tick(now + 10'000);
    CHECK(frames_of(c).empty());  // not yet: 50-100 ms later
    c.tick(now + 200'000);
    out = frames_of(c);
    CHECK(out.size() == 1 && seq_of(out[0]) == 3 && counters.resends == 1);
    CHECK(c.receive(FakeServer::result(2, Result::accepted), now));  // the old seq's answer: ignored
    CHECK(done.empty());
    CHECK(c.receive(FakeServer::result(3, Result::accepted), now));
    CHECK(done.size() == 1 && done[0].outcome == Outcome::accepted && done[0].tag == 12);

    // duplicate and refused.
    done.clear();
    c.send_command(wire, now, 13);
    c.send_command(wire, now, 14);
    frames_of(c);
    CHECK(c.in_flight_count() == 2);
    CHECK(c.receive(FakeServer::result(4, Result::duplicate) + FakeServer::result(5, Result::refused), now));
    CHECK(done.size() == 2 && done[0].outcome == Outcome::duplicate && !done[0].timed() && done[0].ran());
    CHECK(done[1].outcome == Outcome::refused && done[1].code == Result::refused && counters.errors == 1);

    // Timeout.
    done.clear();
    c.send_command(wire, now, 15);  // seq 6
    frames_of(c);
    c.tick(now + 6'000'000);
    CHECK(done.size() == 1 && done[0].outcome == Outcome::timed_out && counters.timeouts == 1);
    frames_of(c);  // the ping

    // Resume: seq 7 ran before the drop (last_seq 7), seq 8 never arrived.
    done.clear();
    c.send_command(wire, now, 16);  // 7
    c.send_command(wire, now, 17);  // 8
    frames_of(c);
    c.disconnected();
    CHECK(c.stage() == ClientSession::Stage::off && c.in_flight_count() == 2);
    c.send_command(wire, now, 18);  // 9, while disconnected: nothing is written
    CHECK(c.output().empty());
    s.add_gold(10);  // seq 7's effect
    CHECK(log_in(c, s, now, 7, login_resumed) == 77);  // the login carries the token
    CHECK(done.size() == 1 && done[0].tag == 16 && done[0].outcome == Outcome::handled);
    out = frames_of(c);
    CHECK(out.size() == 2 && seq_of(out[0]) == 8 && seq_of(out[1]) == 9 && counters.resent_same_seq == 2);
    CHECK(c.summary().gold == 520);
    CHECK(c.receive(FakeServer::result(8, Result::accepted) + FakeServer::result(9, Result::accepted), now));
    CHECK(!c.in_flight());

    // A login again on the live connection with rolled_back (the node lost
    // the state): seq 10 was forwarded before the load and did not apply.
    done.clear();
    c.send_command(wire, now, 19);  // 10
    frames_of(c);
    s.add_gold(-20);  // the state the node loaded
    CHECK(c.receive(FakeServer::login_ok(77, 0, 10, login_resumed | login_rolled_back), now));
    CHECK(done.size() == 1 && done[0].outcome == Outcome::rolled_back && counters.rolled_back == 1);
    CHECK(c.receive(s.key_deltas(10, delta_rolled_back), now));
    CHECK(c.summary().gold == 500 && c.saw_rollback_login() && counters.relogins_seen == 1);
    CHECK(c.send_command(wire, now, 20) == 11);  // seqs never go down
    frames_of(c);
    CHECK(c.receive(FakeServer::result(11, Result::accepted), now));

    // A delta that does not follow the replica: the core asks for key deltas.
    std::string skipped;
    s.add_gold(5);
    (void)s.player->try_save_delta_into(skipped, s.player_base);  // never sent
    s.add_gold(5);
    CHECK(c.receive(s.player_delta(), now));
    out = frames_of(c);
    CHECK(counters.apply_failures == 1 && out.size() == 1 && out[0].type == c_resync && counters.resyncs == 1);
    CHECK(c.summary().gold == 500);
    s.add_gold(5);
    CHECK(c.receive(s.player_delta(), now));  // a small delta while resyncing: dropped
    CHECK(counters.apply_failures == 1 && c.summary().gold == 500);
    CHECK(c.receive(s.key_deltas(11), now));
    CHECK(c.summary().gold == 515);
    s.add_gold(1);
    CHECK(c.receive(s.player_delta(), now));  // small deltas apply again
    CHECK(c.summary().gold == 516 && counters.apply_failures == 1);

    // Abandon.
    done.clear();
    c.send_command(wire, now, 21);
    c.abandon(now);
    CHECK(done.size() == 1 && done[0].outcome == Outcome::abandoned && counters.unresolved == 1);
}

// A key delta on a live session (rule 3): the commands that wait for an
// answer with seq <= last_seq ran, and their acks were on deltas this session
// never got (a former owner's that the gateway dropped after a migration).
void test_key_settles() {
    ClientCounters counters;
    ClientCore<game::Player> c(counters);
    c.set_ticket(sign_login_ticket("0123456789abcdef", FakeServer::kPlayer, 2'000'000'000));
    std::vector<CommandDone> done;
    c.on_done([&](const CommandDone& d) { done.push_back(d); });
    FakeServer s;
    const std::uint64_t now = 1'000'000;
    log_in(c, s, now, 0, 0);
    CommandWriter w;
    std::string wire;
    CHECK(w.ok() && bool(w.write(FakeServer::kPlayer, game::CommandKind::collect, 0, 0, {}, wire)));

    // 1 ran (its ack delta is lost), 2 was turned away (sent again later),
    // 3 ran (ack lost), 4 is not handled yet.
    for (std::uint64_t tag = 31; tag <= 34; ++tag) c.send_command(wire, now, tag);
    frames_of(c);
    CHECK(c.receive(FakeServer::result(2, Result::retry_later), now));
    s.add_gold(10);
    std::string lost;
    (void)s.player->try_save_delta_into(lost, s.player_base);  // seq 1's ack: never arrives
    s.add_gold(10);
    (void)s.player->try_save_delta_into(lost, s.player_base);  // seq 3's ack: never arrives
    CHECK(done.empty() && c.in_flight_count() == 4);
    CHECK(c.receive(s.key_deltas(3), now + 100));  // the new owner's keys, last_seq 3
    CHECK(done.size() == 2 && done[0].tag == 31 && done[1].tag == 33);
    CHECK(done.size() == 2 && done[0].outcome == Outcome::handled && done[1].outcome == Outcome::handled);
    CHECK(done.size() == 2 && done[0].ran() && !done[0].timed());
    CHECK(counters.handled_on_key == 2 && counters.handled_on_resume == 0 && counters.apply_failures == 0);
    CHECK(c.in_flight_count() == 2 && c.summary().gold == 520);
    c.tick(now + 200'000);  // 2 goes again with a new seq
    auto out = frames_of(c);
    CHECK(out.size() == 1 && seq_of(out[0]) == 5 && counters.resends == 1);
    done.clear();
    CHECK(c.receive(FakeServer::result(4, Result::accepted) + FakeServer::result(5, Result::accepted), now + 300));
    CHECK(done.size() == 2 && done[0].tag == 34 && done[1].tag == 32 && !c.in_flight());

    // A key delta with the ack flag: the acked command applied, and the one
    // before it (ack lost) ran.
    done.clear();
    c.send_command(wire, now, 36);  // 6
    c.send_command(wire, now, 37);  // 7
    frames_of(c);
    s.add_gold(1);
    (void)s.player->try_save_delta_into(lost, s.player_base);  // seq 6's ack: never arrives
    s.add_gold(1);
    s.player_base.reset();
    CHECK(c.receive(s.player_delta(delta_ack, 7), now + 400));
    CHECK(done.size() == 2 && done[0].tag == 37 && done[0].outcome == Outcome::applied);
    CHECK(done.size() == 2 && done[1].tag == 36 && done[1].outcome == Outcome::handled);
    CHECK(counters.handled_on_key == 3 && c.summary().gold == 522 && !c.in_flight());

    // A rolled_back key delta behaves as before: in flight at or below
    // last_seq did not apply.
    done.clear();
    c.send_command(wire, now, 38);  // 8
    frames_of(c);
    s.add_gold(-22);
    CHECK(c.receive(s.key_deltas(8, delta_rolled_back), now + 500));
    CHECK(done.size() == 1 && done[0].tag == 38 && done[0].outcome == Outcome::rolled_back);
    CHECK(counters.rolled_back == 1 && counters.handled_on_key == 3 && c.summary().gold == 500);
}

void test_previous_release() {
    // A game_v1 client against the current release's deltas: vip_level lands
    // in its spare bytes, everything else in its replica.
    ClientCounters counters;
    ClientCore<game_v1::Player> c(counters);
    CHECK(c.ok() && c.previous_release());
    c.set_ticket(sign_login_ticket("0123456789abcdef", FakeServer::kPlayer, 2'000'000'000));
    FakeServer s;
    CHECK(s.player->edit([](game::Player& p) { p.vip_level = 3; }));
    log_in(c, s, 1'000'000, 0, 0);
    ReplicaSummary r = c.summary();
    CHECK(r.gold == 500 && r.vip == -1);
    CHECK(s.player->edit([](game::Player& p) {
        p.vip_level = 4;
        p.gold = 777;
    }));
    CHECK(c.receive(s.player_delta(), 1'000'000));
    CHECK(c.summary().gold == 777 && counters.apply_failures == 0);
    CHECK(s.player->read([&](const game::Player& p) {
        return s.city->read([&](const game::City& v) { return c.same_as(p, v); });
    }));
    std::string pw, cw;
    CHECK(bool(c.save_replicas(pw, cw)) && !pw.empty() && !cw.empty());
}

void test_bytes_and_limits() {
    ClientCounters counters;
    const Ticket ticket = sign_login_ticket("0123456789abcdef", FakeServer::kPlayer, 2'000'000'000);
    ClientCore<game::Player> c(counters);
    c.set_ticket(ticket);
    FakeServer s;
    c.connected(1);
    auto out = frames_of(c);
    std::string ack;
    CHECK(!out.empty() && FakeServer::answer_hello(out[0], ack));
    const std::string all = ack + FakeServer::login_ok(5, 0, 0, 0) + s.key_deltas(0);
    bool each = true;
    for (char ch : all) each = c.receive(std::string_view(&ch, 1), 1) && each;  // one byte at a time
    CHECK(each);
    CHECK(c.ready() && c.token() == 5);
    CHECK(c.receive(FakeServer::result(1, Result::accepted).substr(0, 7), 1));  // part of a frame: kept
    std::string huge;
    put_u32(huge, std::uint32_t(kServerFrameLimit + 2));
    put_u8(huge, g_downlink);
    ClientCore<game::Player> d(counters);
    CHECK(!d.receive(huge, 1));  // over the limit: refused before its body is buffered
    ClientCore<game::Player> e(counters);
    CHECK(!e.receive(frame(99, "x"), 1));  // an unknown frame type
    ClientCore<game::Player> f(counters);
    f.set_ticket(ticket);
    f.connected(1);
    frames_of(f);
    CHECK(!f.receive(frame(g_ack, "not an ack"), 1));  // the schema was not accepted
    ClientCore<game::Player> g(counters);
    g.set_ticket(ticket);
    g.connected(1);
    frames_of(g);
    std::string fail;
    put_u8(fail, std::uint8_t(LoginFail::full));
    CHECK(!g.receive(frame(g_login_fail, fail), 1));
    CHECK(counters.login_failures[std::size_t(LoginFail::full)] == 1);
    // A hello for the previous release differs from the current one.
    ClientCore<game_v1::Player> v1(counters);
    v1.set_ticket(ticket);
    v1.connected(1);
    g.connected(1);
    const auto h1 = frames_of(v1), h2 = frames_of(g);
    CHECK(h1.size() == 1 && h2.size() == 1 && h1[0].body != h2[0].body);
}

void test_writer_and_compare() {
    CommandWriter w;
    std::string wire;
    CHECK(bool(w.write(42, game::CommandKind::rename, 0, 0, "a new name", wire)));
    XReceiver<XLink::from_client> rx(maximum_capacity(kCommandLimit));
    auto cmd = rx.load<game::Command>(wire);
    CHECK(bool(cmd));
    if (cmd)
        CHECK(cmd->read([](const game::Command& c) {
            return c.player_id == 42 && c.kind == std::uint32_t(game::CommandKind::rename) && c.text.view() == "a new name";
        }));
    CHECK(bool(w.write(42, game::CommandKind::collect, 0, 0, {}, wire)));  // the buffer is reused
    auto again = rx.load<game::Command>(wire);
    CHECK(again && again->read([](const game::Command& c) { return c.text.view().empty(); }));

    FakeServer s, t;
    CHECK(t.player->edit([](game::Player& p) { p.items[7] = 4; }));
    CHECK(s.player->read([&](const game::Player& a) {
        return t.player->read([&](const game::Player& b) { return !same_player(a, b); });
    }));
    CHECK(s.city->read([&](const game::City& a) { return same_city(a, a); }));
}

}  // namespace

int main() {
    test_session();
    test_key_settles();
    test_previous_release();
    test_bytes_and_limits();
    test_writer_and_compare();
    std::printf("client core%s: %d of %d checks passed\n", XBUFFER_NO_EXCEPTIONS ? " (no exceptions)" : "",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}

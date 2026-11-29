// Unit tests of the game server demo's building blocks: frame splitting (both
// framings), RESP parsing, the metrics text format, admin requests, SHA-256,
// HMAC and the login tickets, the player profiles, the reconnect backoff,
// non-blocking connects, the buffer limits, and the storage layer's owner
// tokens, script replies, spill file and backlog. CTest gameserver_unit
// (label demo); the scripts themselves run against Redis in the fault
// scenarios.
#include "gs/admin.hpp"
#include "gs/auth.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "gs/redis.hpp"
#include "gs/store.hpp"

#include <arpa/inet.h>
#include <cstdio>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

int g_failed = 0;
int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failed;                                                          \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

struct Got {
    std::uint8_t type;
    std::string body;
};

std::vector<Got> split_all(const std::string& in, std::size_t max_frame, bool& bad, std::size_t& used) {
    std::vector<Got> out;
    used = gs::split_frames(in, max_frame, bad, [&](std::uint8_t t, std::string_view b) {
        out.push_back(Got{t, std::string(b)});
        return true;
    });
    return out;
}

void test_frames() {
    std::string wire;
    gs::append_frame(wire, 7, "hd", "body");
    gs::append_frame(wire, 9, {}, {});
    gs::append_frame(wire, 3, {}, std::string(100, 'x'));
    CHECK(wire.size() == (5 + 6) + 5 + (5 + 100));

    bool bad = false;
    std::size_t used = 0;
    auto all = split_all(wire, 1024, bad, used);
    CHECK(!bad && used == wire.size() && all.size() == 3);
    CHECK(all.size() == 3 && all[0].type == 7 && all[0].body == "hdbody" && all[1].type == 9 && all[1].body.empty() &&
          all[2].body == std::string(100, 'x'));

    // Fed in pieces of every size: the same frames, never a partial one.
    for (std::size_t step = 1; step <= wire.size(); ++step) {
        std::string buf;
        std::vector<Got> got;
        bool any_bad = false;
        for (std::size_t pos = 0; pos < wire.size(); pos += step) {
            buf.append(wire, pos, step);
            bool b = false;
            const std::size_t u = gs::split_frames(buf, 1024, b, [&](std::uint8_t t, std::string_view body) {
                got.push_back(Got{t, std::string(body)});
                return true;
            });
            any_bad = any_bad || b;
            buf.erase(0, u);
        }
        CHECK(!any_bad && buf.empty() && got.size() == 3);
    }

    // The callback stops the split (the connection closed in a handler).
    std::size_t calls = 0;
    used = gs::split_frames(wire, 1024, bad, [&](std::uint8_t, std::string_view) { return ++calls < 2; });
    CHECK(calls == 2 && used == 11 + 5);

    // A length of 0, or over the limit: refused before the body arrives.
    std::string zero;
    gs::put_u32(zero, 0);
    gs::put_u8(zero, 1);
    split_all(zero, 1024, bad, used);
    CHECK(bad && used == 0);
    std::string huge;
    gs::put_u32(huge, 1u << 30);
    gs::put_u8(huge, 1);
    split_all(huge, 1024, bad, used);
    CHECK(bad);
    std::string limit;
    gs::append_frame(limit, 1, {}, std::string(1024, 'a'));  // exactly the limit
    CHECK(split_all(limit, 1024, bad, used).size() == 1 && !bad);
    std::string over;
    gs::append_frame(over, 1, {}, std::string(1025, 'a'));
    split_all(over, 1024, bad, used);
    CHECK(bad);

    // Reader: bounds-checked fields.
    std::string f;
    gs::put_u64(f, 0x1122334455667788ull);
    gs::put_u32(f, 7);
    gs::Reader r{f};
    CHECK(r.u64() == 0x1122334455667788ull && r.u32() == 7 && r.ok);
    CHECK(r.u8() == 0 && !r.ok);
}

void test_server_frames() {
    std::string wire;
    gs::append_server_frame(wire, 42, "headhead", "x");     // 9 bytes: 7 of padding
    gs::append_server_frame(wire, 43, {}, {});               // empty
    gs::append_server_frame(wire, 44, {}, std::string(16, 'y'));  // already a multiple of 8
    CHECK(wire.size() == (8 + 16) + 8 + (8 + 16));
    CHECK(wire.size() % 8 == 0);

    struct Frame {
        std::uint8_t type;
        std::string body;
        std::size_t offset;  // of the body in the buffer
    };
    for (std::size_t step = 1; step <= wire.size(); ++step) {
        std::string buf;
        std::vector<Frame> got;
        bool any_bad = false;
        for (std::size_t pos = 0; pos < wire.size(); pos += step) {
            buf.append(wire, pos, step);
            bool b = false;
            const std::size_t u = gs::split_server_frames(buf, 1024, b, [&](std::uint8_t t, std::string_view body) {
                got.push_back(Frame{t, std::string(body), std::size_t(body.data() - buf.data())});
                return true;
            });
            any_bad = any_bad || b;
            buf.erase(0, u);
        }
        CHECK(!any_bad && buf.empty() && got.size() == 3);
        if (got.size() == 3) {
            CHECK(got[0].type == 42 && got[0].body == "headheadx" && got[1].type == 43 && got[1].body.empty() &&
                  got[2].body == std::string(16, 'y'));
            for (const Frame& f : got) CHECK(f.offset % 8 == 0);  // every body starts 8-byte aligned
        }
    }

    // The header must be well-formed before the body is buffered.
    auto header = [](std::uint32_t len, std::uint8_t pad, std::uint16_t reserved) {
        std::string h;
        gs::put_u32(h, len);
        gs::put_u8(h, 1);
        gs::put_u8(h, pad);
        gs::put_u8(h, std::uint8_t(reserved & 0xFF));
        gs::put_u8(h, std::uint8_t(reserved >> 8));
        return h;
    };
    bool bad = false;
    auto split = [&](const std::string& in) {
        return gs::split_server_frames(in, 1024, bad, [](std::uint8_t, std::string_view) { return true; });
    };
    split(header(4, 0, 0));
    CHECK(!bad);  // an empty body
    split(header(5, 0, 0));
    CHECK(bad);  // not a multiple of 8
    split(header(12, 1, 0));
    CHECK(!bad);  // 8 bytes after the header: 7 of body and 1 of padding
    split(header(12, 9, 0));
    CHECK(bad);  // pad over 7
    split(header(4, 1, 0));
    CHECK(bad);  // more padding than the frame holds
    split(header(4, 0, 1));
    CHECK(bad);  // reserved bytes
    split(header(1u << 30, 0, 0));
    CHECK(bad);  // over the limit
    split(header(1028, 0, 0));
    CHECK(!bad);  // exactly the limit
    split(header(1036, 0, 0));
    CHECK(bad);  // one 8-byte step over it
}

std::string hex_of(const gs::Digest& d, std::size_t n = 32) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += digits[d[i] >> 4];
        s += digits[d[i] & 15];
    }
    return s;
}

void test_sha256() {
    // RFC 6234 (FIPS 180-2) vectors.
    CHECK(hex_of(gs::Sha256::of("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hex_of(gs::Sha256::of("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(hex_of(gs::Sha256::of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(hex_of(gs::Sha256::of("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqr"
                                "lmnopqrsmnopqrstnopqrstu")) ==
          "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    gs::Sha256 h;  // a million 'a', in pieces of an odd size
    const std::string piece(997, 'a');
    std::size_t left = 1000000;
    while (left) {
        const std::size_t n = std::min(left, piece.size());
        h.update(piece.data(), n);
        left -= n;
    }
    CHECK(hex_of(h.finish()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    for (std::size_t n = 50; n <= 70; ++n) {  // around the padding boundary: one block or two
        const std::string m(n, 'q');
        gs::Sha256 a;
        for (char ch : m) a.update(&ch, 1);
        CHECK(a.finish() == gs::Sha256::of(m));
    }

    // RFC 4231 HMAC-SHA-256 test cases 1-7.
    CHECK(hex_of(gs::hmac_sha256(std::string(20, '\x0b'), "Hi There")) ==
          "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    CHECK(hex_of(gs::hmac_sha256("Jefe", "what do ya want for nothing?")) ==
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    CHECK(hex_of(gs::hmac_sha256(std::string(20, '\xaa'), std::string(50, '\xdd'))) ==
          "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe");
    std::string key4;
    for (int i = 1; i <= 25; ++i) key4 += char(i);
    CHECK(hex_of(gs::hmac_sha256(key4, std::string(50, '\xcd'))) ==
          "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b");
    CHECK(hex_of(gs::hmac_sha256(std::string(20, '\x0c'), "Test With Truncation"), 16) ==
          "a3b6167473100ee06e0c796c2955552b");
    CHECK(hex_of(gs::hmac_sha256(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First")) ==
          "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    CHECK(hex_of(gs::hmac_sha256(std::string(131, '\xaa'),
                                 "This is a test using a larger than block-size key and a larger than block-size data. "
                                 "The key needs to be hashed before being used by the HMAC algorithm.")) ==
          "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2");

    // Tickets: the MAC covers the player and the expiry.
    const std::string secret = "0123456789abcdef-demo-secret";
    const gs::Digest mac = gs::sign_ticket(secret, 42, 1000);
    CHECK(gs::check_ticket(secret, 42, 1000, mac.data(), 999) == gs::TicketCheck::ok);
    CHECK(gs::check_ticket(secret, 42, 1000, mac.data(), 1001) == gs::TicketCheck::expired);
    CHECK(gs::check_ticket(secret, 43, 1000, mac.data(), 999) == gs::TicketCheck::forged);
    CHECK(gs::check_ticket(secret, 42, 2000, mac.data(), 999) == gs::TicketCheck::forged);
    CHECK(gs::check_ticket("another-secret-of-16", 42, 1000, mac.data(), 999) == gs::TicketCheck::forged);
    gs::Digest flipped = mac;
    flipped[31] ^= 1;
    CHECK(gs::check_ticket(secret, 42, 1000, flipped.data(), 999) == gs::TicketCheck::forged);
    CHECK(gs::secure_random_u64() != gs::secure_random_u64());
}

void test_resp() {
    gs::RespValue v;
    CHECK(gs::parse_resp("+OK\r\n", v) == 5 && v.type == gs::RespValue::simple && v.str == "OK");
    CHECK(gs::parse_resp("-ERR bad thing\r\n", v) == 16 && v.type == gs::RespValue::error && v.str == "ERR bad thing");
    CHECK(gs::parse_resp(":-42\r\n", v) == 6 && v.type == gs::RespValue::integer && v.number == -42);
    CHECK(gs::parse_resp("$3\r\na\0b\r\n", v) == 0);  // the literal stops at the NUL: incomplete
    const std::string bin("$3\r\na\0b\r\n", 9);
    CHECK(gs::parse_resp(bin, v) == 9 && v.type == gs::RespValue::bulk && v.str == std::string("a\0b", 3));
    CHECK(gs::parse_resp("$-1\r\n", v) == 5 && v.type == gs::RespValue::nil);
    CHECK(gs::parse_resp("*-1\r\n", v) == 5 && v.type == gs::RespValue::nil);
    CHECK(gs::parse_resp("$0\r\n\r\n", v) == 6 && v.type == gs::RespValue::bulk && v.str.empty());

    const std::string arr = "*3\r\n:1\r\n$5\r\nhello\r\n*2\r\n+a\r\n$-1\r\n";
    CHECK(gs::parse_resp(arr, v) == arr.size() && v.type == gs::RespValue::array && v.elements.size() == 3);
    CHECK(v.elements.size() == 3 && v.elements[0].number == 1 && v.elements[1].str == "hello" &&
          v.elements[2].elements.size() == 2 && v.elements[2].elements[1].type == gs::RespValue::nil);

    // Every prefix is incomplete, never wrong.
    for (std::size_t n = 0; n < arr.size(); ++n) CHECK(gs::parse_resp(std::string_view(arr).substr(0, n), v) == 0);
    // Two replies back to back: the first one only.
    CHECK(gs::parse_resp("+A\r\n+B\r\n", v) == 4 && v.str == "A");

    CHECK(gs::parse_resp("?\r\n", v) == gs::kRespBad);
    CHECK(gs::parse_resp(":12x\r\n", v) == gs::kRespBad);
    CHECK(gs::parse_resp("$3\r\nabcd\r\n", v) == gs::kRespBad);  // no CRLF after the bulk
    CHECK(gs::parse_resp("$-2\r\n", v) == gs::kRespBad);
    CHECK(gs::parse_resp("$100\r\nabc", v, 10) == gs::kRespBad);  // over max_bulk
    std::string deep;
    for (int i = 0; i < 10; ++i) deep += "*1\r\n";
    deep += ":1\r\n";
    CHECK(gs::parse_resp(deep, v) == gs::kRespBad);
}

void test_metrics() {
    gs::PromText m;
    m.counter("a_total", "Things.", 3, "x=\"1\"");
    m.counter("a_total", "Things.", 4, "x=\"2\"");
    m.gauge("b", "A level.", 0.5);
    const std::string& t = m.str();
    CHECK(t == "# HELP a_total Things.\n# TYPE a_total counter\na_total{x=\"1\"} 3\na_total{x=\"2\"} 4\n"
               "# HELP b A level.\n# TYPE b gauge\nb 0.5\n");
    CHECK(gs::PromText::label("k", "a\"b\\c\nd") == "k=\"a\\\"b\\\\c\\nd\"");

    gs::MaxGauge g;
    g.observe(5);
    g.observe(3);
    g.observe(9);
    CHECK(g.get() == 9);

    gs::PromText p;
    gs::process_metrics(p);
    CHECK(p.str().find("process_cpu_seconds_total ") != std::string::npos);
#ifdef __linux__
    CHECK(gs::process_rss_bytes() > 0 && gs::process_maps() > 0 && gs::process_open_fds() > 0);
#endif
}

void test_admin_request() {
    gs::AdminRequest r;
    CHECK(gs::parse_admin_request("GET /metrics HTTP/1.1\r\nHost: x\r\n\r\n", r) && r.method == "GET" &&
          r.path == "/metrics" && r.query.empty());
    CHECK(gs::parse_admin_request("POST /migrate?player=42&to=1&note=a%20b+c HTTP/1.1\r\n\r\n", r) &&
          r.method == "POST" && r.path == "/migrate" && r.query["player"] == "42" && r.query["to"] == "1" &&
          r.query["note"] == "a b c");
    CHECK(!gs::parse_admin_request("garbage\r\n\r\n", r));
    CHECK(!gs::parse_admin_request("GET metrics HTTP/1.1\r\n\r\n", r));

    // A server and the client side, on a loopback port.
    gs::AdminServer server;
    server.route("POST", "/echo", [](const gs::AdminRequest& q) {
        auto it = q.query.find("x");
        return gs::AdminResponse{202, it == q.query.end() ? "" : it->second};
    });
    std::uint16_t port = 0;
    for (std::uint16_t p = 18900; p < 18950 && !port; ++p)
        if (server.start(p)) port = p;
    CHECK(port != 0);
    if (port) {
        std::string body;
        CHECK(gs::admin_call("127.0.0.1", port, "POST", "/echo?x=hello", &body) == 202 && body == "hello");
        CHECK(gs::admin_call("127.0.0.1", port, "GET", "/echo", &body) == 405);
        CHECK(gs::admin_call("127.0.0.1", port, "GET", "/nothing", &body) == 404);
        server.stop();
    }
}

void test_profiles() {
    using namespace XOffsetDatastructure;
    auto p = TypedXBuffer<game::Player>::create(1024, gs::grow_to(gs::kPlayerLimit));
    p.root().gold() = 1000;
    gs::add_slg_profile(p);
    const std::size_t heroes = p.read([](const game::Player& v) { return std::size_t(v.heroes.size()); });
    const std::size_t items = p.read([](const game::Player& v) { return std::size_t(v.items.size()); });
    CHECK(heroes == gs::kSlgHeroes && items == gs::kSlgItemKinds);
    const std::size_t saved = p.save_verified().size();
    CHECK(saved > 4000 && saved < 8000);
    const std::uint32_t item = gs::kSlgFirstItem + 10;  // gold 1000 -> item 10
    const std::int64_t before = p.read([&](const game::Player& v) { return v.items.find(item)->second; });
    gs::collect_item(p);
    const std::int64_t after = p.read([&](const game::Player& v) { return v.items.find(item)->second; });
    CHECK(after == before + 1);
    std::printf("slg profile: %zu heroes, %zu items, %zu bytes saved\n", heroes, items, saved);
}

void test_backoff() {
    gs::Backoff b;
    CHECK(b.due(0));  // the first attempt goes at once
    const std::uint64_t now = 1'000'000;
    std::vector<std::uint64_t> delays;
    for (int i = 0; i < 7; ++i) {
        b.attempt(now);
        delays.push_back(b.next_us - now);
        CHECK(!b.due(now) && b.due(b.next_us));
    }
    CHECK((delays == std::vector<std::uint64_t>{100'000, 200'000, 400'000, 800'000, 1'600'000, 2'000'000, 2'000'000}));
    b.reset();  // the link was verified
    CHECK(b.due(now));
    b.attempt(now);
    CHECK(b.next_us - now == 100'000);
}

std::uint16_t local_port(int fd) {
    sockaddr_in a{};
    socklen_t len = sizeof a;
    getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    return ntohs(a.sin_port);
}

void test_async_connect() {
    gs::Loop loop;
    const int lfd = gs::listen_tcp(0);
    CHECK(lfd >= 0);
    if (lfd < 0) return;
    const std::uint16_t port = local_port(lfd);
    // A port nobody listens on (taken, then given back).
    const int tmp = gs::listen_tcp(0);
    const std::uint16_t dead_port = local_port(tmp);
    ::close(tmp);

    std::vector<std::uint8_t> got;
    bool refused = false;
    std::uint64_t refused_id = 0;
    loop.listen(lfd, gs::Framing::server, 1 << 16, [](gs::Conn&) {});
    loop.on_frame([&](gs::Conn&, std::uint8_t t, std::string_view) {
        got.push_back(t);
        if (got.size() == 2 && refused) loop.stop();
    });
    loop.on_close([&](gs::Conn& c) {
        if (c.id == refused_id) refused = true;
        if (got.size() == 2 && refused) loop.stop();
    });
    // Frames sent while the connect is in progress go out when it completes.
    const int fd = gs::connect_tcp_async("127.0.0.1", port);
    CHECK(fd >= 0);
    if (fd >= 0) {
        gs::Conn& c = loop.connect(fd, gs::Framing::server, 1 << 16);
        loop.send(c, 7, "first");
        loop.send(c, 8, "second");
    }
    // A refused connect: an error at once, or a close from the loop.
    const int dfd = gs::connect_tcp_async("127.0.0.1", dead_port);
    if (dfd < 0) refused = true;
    else refused_id = loop.connect(dfd, gs::Framing::server, 1 << 16).id;
    int ticks = 0;
    loop.run(5, [&] {
        if (++ticks > 400) loop.stop();  // 2 s
    });
    CHECK((got == std::vector<std::uint8_t>{7, 8}));
    CHECK(refused);
}

void test_limits() {
    // A player or city buffer at its limit still fits the slot class below
    // the next one (the slot header comes off the slot size), so it stays in
    // a pinned slot and never needs its own memory mapping.
    CHECK(gs::kPlayerLimit + gs::kSlotHeader == std::size_t(128) << 10);
    CHECK(gs::kCityLimit + gs::kSlotHeader == std::size_t(64) << 10);
    CHECK(gs::kClientOutLimit < gs::kLinkBusyBytes && gs::kLinkBusyBytes < gs::kLinkFailBytes);
}

}  // namespace

gs::RespValue resp_int(std::int64_t n) {
    gs::RespValue v;
    v.type = gs::RespValue::integer;
    v.number = n;
    return v;
}
gs::RespValue resp_bulk(std::string s) {
    gs::RespValue v;
    v.type = gs::RespValue::bulk;
    v.str = std::move(s);
    return v;
}
gs::RespValue resp_array(std::vector<gs::RespValue> e) {
    gs::RespValue v;
    v.type = gs::RespValue::array;
    v.elements = std::move(e);
    return v;
}

void test_store() {
    using gs::EntityKind;
    // Owner tokens.
    const gs::OwnerToken t{3, 17, 42};
    CHECK(t.str() == "3:17:42");
    auto back = gs::OwnerToken::parse("3:17:42");
    CHECK(back && back->node == 3 && back->incarnation == 17 && back->claim == 42);
    for (const char* bad : {"", "3:17", "3:17:42:1", "3::42", ":17:42", "3:17:", "a:b:c", "3:17:4x", "4294967296:1:1",
                            "1:12345678901234567890:1"})
        CHECK(!gs::OwnerToken::parse(bad));
    CHECK(gs::owner_key(EntityKind::player, 7) == "gs:owner:player:7");
    CHECK(gs::version_key(EntityKind::alliance, 3) == "gs:ver:alliance:3");
    CHECK(gs::node_key(1) == "gs:node:1");
    CHECK((gs::data_keys(EntityKind::player, 9) == std::vector<std::string>{gs::player_key(9), gs::city_key(9)}));
    CHECK((gs::data_keys(EntityKind::alliance, 2) == std::vector<std::string>{gs::alliance_key(2)}));

    // Script replies.
    auto c = gs::parse_claim(resp_array({resp_int(1), resp_bulk("0:5:9"), resp_bulk(std::string("p\0q", 3)), gs::RespValue{}}));
    CHECK(c.status == gs::ScriptReply::ok && c.owner == "0:5:9" && c.images.size() == 2 && c.images[0] &&
          *c.images[0] == std::string("p\0q", 3) && !c.images[1]);
    c = gs::parse_claim(resp_array({resp_int(0), resp_bulk("1:8:2")}));
    CHECK(c.status == gs::ScriptReply::refused && c.owner == "1:8:2");
    gs::RespValue err;
    err.type = gs::RespValue::error;
    err.str = "NOSCRIPT No matching script";
    CHECK(gs::parse_claim(err).status == gs::ScriptReply::failed);
    CHECK(gs::parse_save(resp_array({resp_int(1)})).status == gs::ScriptReply::ok);
    CHECK(gs::parse_save(resp_array({resp_int(2)})).status == gs::ScriptReply::stale);
    auto sv = gs::parse_save(resp_array({resp_int(0), resp_bulk("1:9:1"), resp_bulk("9")}));
    CHECK(sv.status == gs::ScriptReply::refused && sv.owner == "1:9:1" && sv.live == "9");
    CHECK(gs::parse_save(resp_array({resp_int(0)})).status == gs::ScriptReply::failed);
    CHECK(gs::parse_save(resp_int(1)).status == gs::ScriptReply::failed);
    CHECK(gs::parse_transfer(resp_array({resp_int(1)})).status == gs::ScriptReply::ok);
    auto tr = gs::parse_transfer(resp_array({resp_int(0), resp_bulk("")}));
    CHECK(tr.status == gs::ScriptReply::refused && tr.owner.empty());

    // The spill file.
    std::vector<gs::SaveItem> items(2);
    items[0].kind = EntityKind::player;
    items[0].id = 100001;
    items[0].token = "1:4:77";
    items[0].version = 12345;
    items[0].release = true;
    items[0].images = {std::string("player\0bytes", 12), std::string(3000, 'c')};
    items[1].kind = EntityKind::alliance;
    items[1].id = 5;
    items[1].token = "1:4:2";
    items[1].version = 9;
    const std::string bytes = gs::encode_spill(items);
    std::vector<gs::SaveItem> got;
    CHECK(gs::decode_spill(bytes, got) && got.size() == 2);
    if (got.size() == 2) {
        CHECK(got[0].kind == EntityKind::player && got[0].id == 100001 && got[0].token == "1:4:77" &&
              got[0].version == 12345 && got[0].release && got[0].images == items[0].images);
        CHECK(got[1].kind == EntityKind::alliance && got[1].id == 5 && !got[1].release && got[1].images.empty());
    }
    CHECK(!gs::decode_spill(bytes.substr(0, bytes.size() - 1), got));
    CHECK(!gs::decode_spill(bytes + "x", got));
    CHECK(!gs::decode_spill("GSSPILL2" + bytes.substr(8), got));
    char path[] = "/tmp/gs_spill_test.XXXXXX";
    const int fd = ::mkstemp(path);
    CHECK(fd >= 0);
    if (fd >= 0) {
        ::close(fd);
        std::string error;
        CHECK(gs::write_spill_file(path, items, error));
        std::string read;
        if (FILE* f = std::fopen(path, "rb")) {
            char buf[4096];
            std::size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) read.append(buf, n);
            std::fclose(f);
        }
        CHECK(read == bytes);
        std::remove(path);
    }

    // The backlog: the newest save of an entity replaces an older one and
    // keeps its age. Nothing is written (no thread, no Redis).
    gs::Writer w("127.0.0.1:1", 1, 4, 1000, {});
    gs::SaveItem a;
    a.id = 7;
    a.token = "1:4:1";
    a.version = 1;
    a.images = {"old player", "old city"};
    a.since_us = 1'000'000;
    gs::SaveItem b = a;
    b.version = 2;
    b.images = {"new player", "new city"};
    b.since_us = 3'000'000;
    gs::SaveItem other = a;
    other.kind = EntityKind::alliance;  // the same id, another entity
    other.images = {"alliance"};
    w.put(a);
    w.put(b);
    w.put(other);
    CHECK(w.backlog_entities.get() == 2);
    CHECK(w.unconfirmed(EntityKind::player, 7) && w.unconfirmed(EntityKind::alliance, 7) &&
          !w.unconfirmed(EntityKind::player, 8));
    CHECK(!w.degraded(5'000'000) && w.degraded(6'000'001));  // 5 x flush_ms after the oldest change
    const auto left = w.finish(0);
    CHECK(left.size() == 2);
    for (const auto& item : left)
        if (item.kind == EntityKind::player)
            CHECK(item.version == 2 && item.images[0] == "new player" && item.since_us == 1'000'000);
    CHECK(w.backlog_entities.get() == 0);
}

int main() {
    test_frames();
    test_server_frames();
    test_sha256();
    test_resp();
    test_metrics();
    test_admin_request();
    test_profiles();
    test_backoff();
    test_async_connect();
    test_limits();
    test_store();
    std::printf("%d of %d checks passed\n", g_checks - g_failed, g_checks);
    return g_failed == 0 ? 0 : 1;
}

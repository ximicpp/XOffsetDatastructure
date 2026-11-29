// Unit tests of the game server demo's building blocks: frame splitting,
// RESP parsing, the metrics text format, admin requests and the player
// profiles. CTest gameserver_unit (label demo).
#include "gs/admin.hpp"
#include "gs/game.hpp"
#include "gs/metrics.hpp"
#include "gs/net.hpp"
#include "gs/redis.hpp"

#include <cstdio>
#include <string>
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

}  // namespace

int main() {
    test_frames();
    test_resp();
    test_metrics();
    test_admin_request();
    test_profiles();
    std::printf("%d of %d checks passed\n", g_checks - g_failed, g_checks);
    return g_failed == 0 ? 0 : 1;
}

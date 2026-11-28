// The shared-delta publisher's checks (xoffset_shared_publisher.hpp): the
// tick ordering checked in every build and the XOFFSET_SYNC_CHECKS cases (a slot the
// connection does not hold or that another entity holds, a slot twice in a
// message, a slot left twice, a message used across ticks, a leave or release
// of a unit nobody holds, a holder that missed a change body: contract 2).
// Each throws XException(invalid_state) and the next case starts afresh.
#define XOFFSET_SYNC_CHECKS 1
#include "xoffset_shared_publisher.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace pe {
struct Root { std::int64_t tick{}; };
struct Unit { std::int32_t hp{}; std::int32_t x{}; };
} // namespace pe
XOFFSET_RECORD(pe::Root, tick)
XOFFSET_RECORD(pe::Unit, hp, x)

namespace {
using namespace pe;
namespace xs = XOffsetDatastructure::xsync;
using XErrc = XOffsetDatastructure::XErrc;
using Conn = xs::XSyncConn<xs::XSyncFreeSlots<1, 8>>;
using Msg = xs::XSyncMessage<Conn>;
using Table = xs::XSyncDirtyTable<1, Unit, 64, 64>;

int failures = 0;

struct World {
    std::vector<Unit> now = std::vector<Unit>(8), img = std::vector<Unit>(8);
    std::vector<std::uint64_t> bits = std::vector<std::uint64_t>(8);
    std::uint64_t dirty(std::uint32_t i) const { return bits[i]; }
    Unit& image(std::uint32_t i) { return img[i]; }
    void load(std::uint32_t i, Unit& r, std::uint64_t m) { if (m & 1) r.hp = now[i].hp; if (m & 2) r.x = now[i].x; }
};

using TrackedTable = xs::XSyncTrackedDirtyTable<1, Unit, 64, 64>;

template <class DirtyTable> struct SetupFor {
    xs::XSyncPublisher pub;
    DirtyTable units;
    World w;
    Conn a{}, b{};
    Conn::cold_type ac, bc;
    xs::XSyncOut out;
    std::uint32_t tick = 1;
    SetupFor() {
        units.resize(8);
        pub.begin_tick(tick);
        std::vector<std::int32_t> all{0, 1, 2, 3};
        Msg m(pub, a, ac, out, Root{}, 1);   // connection a holds units 0..3 at slots 0..3
        units.enters(m, w, all, [](std::size_t, std::uint32_t) {});
        m.finish();
    }
    void next() { pub.begin_tick(++tick); }
    std::vector<std::int32_t> v(std::initializer_list<std::int32_t> x) { return x; }
};

using Setup = SetupFor<Table>;

void expect_invalid(const char* what, const std::function<void()>& f) {
    try {
        f();
    } catch (const XOffsetDatastructure::XException& e) {
        if (e.code() != XErrc::invalid_state) { std::fprintf(stderr, "FAIL %s: wrong code (%s)\n", what, e.what()); ++failures; }
        return;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL %s: %s\n", what, e.what());
        ++failures;
        return;
    }
    std::fprintf(stderr, "FAIL %s: no error\n", what);
    ++failures;
}

void expect_throw(const char* what, const std::function<void(Setup&)>& f) {
    Setup s;
    expect_invalid(what, [&] { f(s); });
}

struct InterruptedSource {
    World* w;
    bool consume, fail_in_dirty;
    int* remaining;

    void interrupt(std::uint32_t id, bool reading_mask) const {
        if (id == 1 && reading_mask == fail_in_dirty && *remaining > 0) {
            --*remaining;
            throw std::runtime_error("world chunk unavailable");
        }
    }
    std::uint64_t dirty(std::uint32_t i) const {
        interrupt(i, true);
        const auto mask = w->bits[i];
        if (consume) w->bits[i] = 0;
        return mask;
    }
    Unit& image(std::uint32_t i) const { return w->img[i]; }
    void load(std::uint32_t i, Unit& r, std::uint64_t mask) const {
        if (mask & 1) r.hp = w->now[i].hp;
        interrupt(i, false);  // the first field may already have been copied
        if (mask & 2) r.x = w->now[i].x;
    }
};

template <class DirtyTable> void interrupted_publication(bool consume, bool fail_in_dirty) {
    SetupFor<DirtyTable> s;
    s.next();
    const std::string previous(s.out.view());
    const auto version = s.a.version;
    const std::int32_t ids[] = {0, 1, 2};
    for (auto id : ids) { s.w.now[id] = {10 + id, 20 + id}; s.w.bits[id] = 3; }
    int remaining = 2;
    InterruptedSource src{&s.w, consume, fail_in_dirty, &remaining};
    auto changed = s.v({0, 1});
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            s.units.publish(s.pub, changed, src);
            std::fputs("FAIL publication did not report the source error\n", stderr);
            ++failures;
            return;
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "world chunk unavailable") throw;
        }
        if constexpr (requires { s.units.published_changes(s.pub); })
            expect_invalid("partial published IDs", [&] { (void)s.units.published_changes(s.pub); });
        changed.clear();  // the game drained its queue after the first attempt
        expect_invalid("incomplete delta", [&] { Msg msg(s.pub, s.a, s.ac, s.out, Root{}); });
        expect_invalid("incomplete key", [&] { Msg key(s.pub, s.a, s.ac, s.out, Root{}, 90); });
        expect_invalid("next tick before retry", [&] { s.pub.begin_tick(s.tick + 1); });
        Table other;
        other.resize(8);
        expect_invalid("another table completed the retry", [&] { other.publish(s.pub, changed, src); });
        expect_invalid("resizing interrupted table", [&] { s.units.resize(8); });
        xs::XSyncPublisher other_pub;
        other_pub.begin_tick(s.tick);
        if constexpr (requires { s.units.published_changes(other_pub); })
            expect_invalid("partial published IDs with another publisher", [&] { (void)s.units.published_changes(other_pub); });
        expect_invalid("retry on another publisher", [&] { s.units.publish(other_pub, changed, src); });
        if (s.pub.dispatching() || s.ac.stream != 1 || s.a.version != version || s.out.view() != previous) {
            std::fputs("FAIL partial publication changed the connection\n", stderr);
            ++failures;
        }
    }

    // The original two ids complete before the new one is captured. Replaying
    // the original batch also leaves already-encoded masks consumed.
    DirtyTable recovered = std::move(s.units);
    xs::XSyncPublisher pub = std::move(s.pub);
    recovered.publish(pub, s.v({2}), src);
    recovered.publish(pub, s.v({0, 1}), src);
    xs::XSyncOut expected;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) {
            pub.begin_tick(++s.tick);
            for (auto id : ids) { ++s.w.now[id].hp; ++s.w.now[id].x; s.w.bits[id] = 3; }
            recovered.publish(pub, ids, src);
        }
        if constexpr (requires { recovered.published_changes(pub); }) {
            auto found = recovered.published_changes(pub);
            if (!std::equal(found.begin(), found.end(), std::begin(ids), std::end(ids))) ++failures;
        }
        const Root root{std::int64_t(s.tick)};
        xs::XSyncWriter ref(expected, root, s.a.version + 1);
        ref.begin(1, xs::change);
        for (auto id : ids) ref.change(std::uint32_t(id), s.w.now[id], 3);
        ref.end();
        ref.finish();
        Msg delta(pub, s.a, s.ac, s.out, root);
        recovered.changes(delta, ids, ids);
        delta.finish();
        if (s.out.view() != expected.view()) { std::fputs("FAIL incomplete retry frame\n", stderr); ++failures; }
        recovered.verify_delivered(pub);
    }
}

void interrupted_input() {
    struct Id {
        std::uint32_t value;
        bool unavailable;
        explicit operator std::uint32_t() const {
            if (unavailable) throw std::runtime_error("index queue unavailable");
            return value;
        }
    };
    Setup s;
    s.next();
    Id ids[] = {{0, false}, {1, true}};
    s.w.now[0].hp = 17; s.w.bits[0] = 1;
    try {
        s.units.publish(s.pub, ids, s.w);
        std::fputs("FAIL expected interrupted index range\n", stderr); ++failures;
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "index queue unavailable") throw;
    }
    if (s.w.img[0].hp != 0 || s.pub.bodies().size() != 0) {
        std::fputs("FAIL incomplete input consumed world state\n", stderr); ++failures;
    }
    ids[1].unavailable = false;
    s.units.publish(s.pub, ids, s.w);
    Msg delta(s.pub, s.a, s.ac, s.out, Root{});
    s.units.changes(delta, s.v({0, 1}), s.v({0, 1}));
    delta.finish();
    s.units.verify_delivered(s.pub);
    if (s.w.img[0].hp != 17) { std::fputs("FAIL retried input omitted a change\n", stderr); ++failures; }
}

void subscription_departures() {
    auto enter_b = [](Setup& s) {
        Msg m(s.pub, s.b, s.bc, s.out, Root{}, 2);
        s.units.enters(m, s.w, s.v({1}), [](auto, auto) {});
        m.finish();
    };
    auto publish = [](Setup& s) {
        s.next();
        s.w.now[1].hp = 7; s.w.bits[1] = 1;
        s.units.publish(s.pub, s.v({1}), s.w);
    };
    auto send = [](Setup& s, Conn& c, Conn::cold_type& cold, std::int32_t slot) {
        Msg m(s.pub, c, cold, s.out, Root{});
        s.units.changes(m, s.v({1}), s.v({slot}));
        m.finish();
    };
    for (bool identified : {false, true}) {
        Setup s;
        publish(s);
        enter_b(s);  // the new slot received a whole image in this tick
        if (identified) s.units.release(s.pub, s.bc, 1, 0);
        else s.units.release(1);
        send(s, s.a, s.ac, 1);
        if (identified) s.units.release(s.pub, s.ac, 1, 1);
        else s.units.release(1);
        s.units.verify_delivered(s.pub);
        if (s.units.holders(1) != 0) ++failures;
    }
    for (bool leave_on_wire : {false, true}) {
        Setup s;
        enter_b(s);
        publish(s);
        send(s, s.a, s.ac, 1);
        s.ac.serial = UINT32_MAX;  // wrap the message mark without forgetting this slot's receipt
        send(s, s.a, s.ac, 1);
        if (leave_on_wire) {
            Msg m(s.pub, s.a, s.ac, s.out, Root{});
            s.units.leaves(m, s.v({1}), s.v({1}));
            m.finish();
        } else {
            expect_invalid("release of another entity's slot", [&] { s.units.release(s.pub, s.ac, 1, 0); });
            s.units.release(s.pub, s.ac, 1, 1);
            expect_invalid("double release with a live peer", [&] { s.units.release(s.pub, s.ac, 1, 1); });
        }
        expect_invalid("another holder still needs the change", [&] { s.units.verify_delivered(s.pub); });
        send(s, s.b, s.bc, 0);
        s.units.verify_delivered(s.pub);
        if (s.units.holders(1) != 1) ++failures;
    }
    {
        Setup s;
        enter_b(s);
        publish(s);
        s.units.release(s.pub, s.ac, 1, 1); // this holder left before receiving the change
        send(s, s.b, s.bc, 0);
        s.units.verify_delivered(s.pub);
    }
    {
        Setup s;
        publish(s);
        s.next();
        expect_invalid("late release after missing a prior tick", [&] { s.units.release(s.pub, s.ac, 1, 1); });
        if (s.units.holders(1) != 1) ++failures;
    }
}

void tracked_batches() {
    SetupFor<TrackedTable> s;
    xs::XSyncPublisher fresh;
    expect_invalid("published IDs before first tick", [&] { (void)s.units.published_changes(fresh); });
    s.next();
    s.w.bits[0] = s.w.bits[2] = s.w.bits[4] = 1;
    s.units.publish(s.pub, s.v({4, 1, 2, 2}), s.w); // 4 is unheld, 1 has no dirty bits
    s.units.publish(s.pub, s.v({0, 2}), s.w);
    const auto changed = s.units.published_changes(s.pub);
    if (changed.size() != 2 || changed[0] != 2 || changed[1] != 0) ++failures;
    Msg m(s.pub, s.a, s.ac, s.out, Root{});
    s.units.changes(m, s.v({2, 0}), s.v({2, 0}));
    m.finish();
    s.units.verify_delivered(s.pub);
    s.next();
    if (!s.units.published_changes(s.pub).empty()) ++failures;
    s.units.publish(s.pub, s.v({}), s.w);
    if (!s.units.published_changes(s.pub).empty()) ++failures;
    s.units.resize(8);
    if (!s.units.published_changes(s.pub).empty()) ++failures;
}

void before_first_tick() {
    Setup s;
    xs::XSyncPublisher fresh;
    const std::string previous(s.out.view());
    const auto version = s.a.version;
    const auto stream = s.ac.stream;
    expect_invalid("key before begin_tick", [&] { Msg key(fresh, s.a, s.ac, s.out, Root{}, 7); });
    expect_invalid("delta before begin_tick", [&] { Msg delta(fresh, s.a, s.ac, s.out, Root{}); });
    Table units;
    units.resize(8);
    expect_invalid("publish before begin_tick", [&] { units.publish(fresh, s.v({0}), s.w); });
    if (fresh.dispatching() || fresh.bodies().size() != 0 || s.a.version != version ||
        s.ac.stream != stream || s.out.view() != previous) {
        std::fputs("FAIL rejected pre-tick operation changed publisher, connection or output\n", stderr);
        ++failures;
    }
}

} // namespace

int main() {
    before_first_tick();
    subscription_departures();
    tracked_batches();
    interrupted_input();
    for (bool consume : {false, true})
        for (bool fail_in_dirty : {false, true}) {
            interrupted_publication<Table>(consume, fail_in_dirty);
            interrupted_publication<TrackedTable>(consume, fail_in_dirty);
        }
    expect_throw("a tick that does not grow", [](Setup& s) { s.pub.begin_tick(s.tick); });
    expect_throw("tick 0xFFFFFFFF", [](Setup& s) { s.pub.begin_tick(0xFFFFFFFFu); });
    expect_throw("publish after the first message", [](Setup& s) {
        std::vector<std::int32_t> c{0};
        s.units.publish(s.pub, c, s.w);
    });
    expect_throw("a slot not held", [](Setup& s) {
        s.next();
        Msg m(s.pub, s.a, s.ac, s.out, Root{});
        s.units.changes(m, s.w, s.v({0}), s.v({6}));
    });
    expect_throw("a slot held by another unit", [](Setup& s) {
        s.next();
        Msg m(s.pub, s.a, s.ac, s.out, Root{});
        s.units.changes(m, s.w, s.v({0, 1}), s.v({1, 0}));
    });
    expect_throw("a slot twice in a message", [](Setup& s) {
        s.next();
        Msg m(s.pub, s.a, s.ac, s.out, Root{});
        s.units.changes(m, s.w, s.v({2}), s.v({2}));
        s.units.leaves(m, s.v({2}), s.v({2}));
    });
    expect_throw("a slot left twice", [](Setup& s) {
        s.next();
        { Msg m(s.pub, s.a, s.ac, s.out, Root{}); s.units.leaves(m, s.v({3}), s.v({3})); m.finish(); }
        s.next();
        { Msg m(s.pub, s.a, s.ac, s.out, Root{}); s.units.leaves(m, s.v({3}), s.v({3})); m.finish(); }
    });
    expect_throw("a message used across ticks", [](Setup& s) {
        s.next();
        Msg m(s.pub, s.a, s.ac, s.out, Root{});
        s.next();
        s.units.changes(m, s.w, s.v({0}), s.v({0}));
    });
    expect_throw("finishing a root-only message across ticks", [](Setup& s) {
        xs::XSyncConn<> fixed;
        xs::XSyncConn<>::cold_type cold;
        xs::XSyncMessage key(s.pub, fixed, cold, s.out, Root{}, 2);
        s.next();
        key.finish();
    });
    expect_throw("a release of a unit nobody holds", [](Setup& s) { s.units.release(7); });
    expect_throw("a holder missed a change body (verify)", [](Setup& s) {
        s.next();
        s.w.now[1].hp = 5; s.w.bits[1] = 1;
        std::vector<std::int32_t> c{1};
        s.units.publish(s.pub, c, s.w);
        { Msg m(s.pub, s.a, s.ac, s.out, Root{}); m.finish(); }   // connection a holds unit 1 and gets nothing
        s.units.verify_delivered(s.pub);
    });
    expect_throw("a holder missed a change body (next first use)", [](Setup& s) {
        s.next();
        s.w.now[1].hp = 5; s.w.bits[1] = 1;
        std::vector<std::int32_t> c{1};
        s.units.publish(s.pub, c, s.w);
        s.w.bits[1] = 0;
        s.next();
        s.w.now[1].hp = 6; s.w.bits[1] = 1;
        s.units.publish(s.pub, c, s.w);
    });
    {   // no error: every holder got the body; a leave counts
        Setup s;
        s.next();
        s.w.now[1].hp = 5; s.w.bits[1] = 1;
        std::vector<std::int32_t> c{1};
        s.units.publish(s.pub, c, s.w);
        { Msg m(s.pub, s.a, s.ac, s.out, Root{}); s.units.changes(m, s.w, s.v({1}), s.v({1})); m.finish(); }
        s.units.verify_delivered(s.pub);
        s.next();
        s.w.now[2].hp = 5; s.w.bits[2] = 1;
        c = {2};
        s.units.publish(s.pub, c, s.w);
        { Msg m(s.pub, s.a, s.ac, s.out, Root{}); s.units.leaves(m, s.v({2}), s.v({2})); m.finish(); }
        s.units.verify_delivered(s.pub);
    }
    if (failures) return 1;
    std::puts("test_shared_delta_publisher_errors: ok");
    return 0;
}

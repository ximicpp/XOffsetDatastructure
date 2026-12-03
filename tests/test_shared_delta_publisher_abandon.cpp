// Interrupted publications of a dirty table, retried or abandoned
// (xbuffer_shared_publisher.hpp, abandon_publication), against a model.
//
// - A world of units in two keyed dirty tables, each unit changing member by
//   member; table 1 (tracked) has a source that fails for chosen units over
//   chosen spans of ticks: while its dirty bits are read, after the first
//   member is loaded into the image, or after the whole load (where the body
//   is allocated); early ticks also fail real allocations. Table 2 never
//   fails and publishes after table 1's abandon.
// - After a publish that threw, XSyncPublisher::interrupted() says whether
//   the table took the range. Taken (a source read or body allocation
//   threw): the publish is retried or abandoned at random; after an abandon
//   the tick may publish the table again. Not taken (the copy of the range
//   threw: a real allocation failure): abandon_publication is refused and
//   the game passes the range again. Connections move their views
//   (enters, leaves, changes of every held unit) and sometimes restart with a
//   key message; one replica per connection applies each message with the
//   full check.
// - After every tick, every unit a connection holds equals the source on the
//   replica, unless an abandoned publication still owes it a change (then its
//   holders wait for the next publish). Bodies of units an earlier attempt
//   captured go out in the tick of the abandon; the tracked table lists only
//   units whose body was written. Then, with the failures off, one more tick
//   makes every replica equal the world.
// - Several seeds: one long run, and many short runs from new tables (the
//   batch, the tracked list and the body store allocate only while they
//   grow, so new tables meet the real allocation failures of early ticks).
//
// Failures need exceptions: the no-exceptions build runs the same world
// without them. With XBUFFER_SYNC_CHECKS (on without NDEBUG) contract 2 is
// verified every tick.
#define XBUFFER_FORCE_FULL_CHECK 0
#include "xbuffer_receiver.hpp"
#include "xbuffer_shared_publisher.hpp"
#if !XBUFFER_NO_EXCEPTIONS
#include "validation_global_new_failure.hpp"
#include <new>
#include <stdexcept>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>

namespace pa {
struct Root { std::int64_t tick{}; };
struct Unit { std::int32_t hp{}; std::int32_t x{}; std::int64_t t{}; std::uint16_t lvl{}; };
} // namespace pa
XBUFFER_RECORD(pa::Root, tick)
XBUFFER_RECORD(pa::Unit, hp, x, t, lvl)

namespace {
using namespace pa;
namespace xo = xbuffer;
namespace xs = xbuffer::xsync;
using Conn = xs::XSyncConn<xs::XSyncFreeSlots<1, 8>, xs::XSyncFreeSlots<2, 8>>;
using Msg = xs::XSyncMessage<Conn>;
using Failing = xs::XSyncTrackedDirtyTable<1, Unit, 64, 64>;
using Steady = xs::XSyncDirtyTable<2, Unit, 64, 64>;
constexpr std::size_t kUnits = 40, kLinks = 4;
constexpr bool kFailures = !XBUFFER_NO_EXCEPTIONS;

[[noreturn]] void fail(const char* what, long step) {
    std::fprintf(stderr, "test_shared_delta_publisher_abandon: %s (tick %ld)\n", what, step);
    std::exit(1);
}
bool same(const Unit& a, const Unit& b) { return xs::XRecordBody<Unit>::same(a, b); }

// A client's records by the slots the server gave (tables 1 and 2).
struct Replica {
    using tables = std::tuple<Root, Unit, Unit>;
    template <unsigned K> static constexpr bool keyed = K != 0;
    Root root{};
    std::array<std::vector<Unit>, 2> rec;
    std::array<std::vector<std::uint8_t>, 2> held;
    template <unsigned K> std::int64_t find(std::uint32_t id) {
        if constexpr (K == 0) return id == 0 ? 0 : -1;
        else return id < held[K - 1].size() && held[K - 1][id] ? std::int64_t(id) : -1;
    }
    template <unsigned K> auto& record(std::int64_t h) {
        if constexpr (K == 0) return root;
        else return rec[K - 1][std::size_t(h)];
    }
    template <unsigned K> std::int64_t enter(std::uint32_t id) {
        auto& h = held[K - 1];
        if (id >= h.size()) { h.resize(std::size_t(id) + 1); rec[K - 1].resize(std::size_t(id) + 1); }
        if (h[id]) return -1;
        h[id] = 1;
        return std::int64_t(id);
    }
    template <unsigned K> void leave(std::uint32_t id, std::int64_t) { held[K - 1][id] = 0; rec[K - 1][id] = Unit{}; }
    void reset() { for (auto& h : held) h.clear(); for (auto& r : rec) r.clear(); }
};

xo::XReceiver<xo::XLink::from_server>& receiver() {
    static xo::XReceiver<xo::XLink::from_server> rx(xo::XUntypedBuffer::maximum_capacity(std::size_t(1) << 20));
    return rx;
}

enum class Where : std::uint8_t { none, dirty, first_member, whole_load };

struct World {
    std::mt19937 rng;
    std::array<std::vector<Unit>, 2> now{std::vector<Unit>(kUnits), std::vector<Unit>(kUnits)};
    std::array<std::vector<Unit>, 2> img{std::vector<Unit>(kUnits), std::vector<Unit>(kUnits)};
    std::array<std::vector<std::uint64_t>, 2> bits{std::vector<std::uint64_t>(kUnits), std::vector<std::uint64_t>(kUnits)};
    std::array<std::vector<std::int32_t>, 2> queue;
    // Table 1's failures: unit i fails at where[i] up to tick until[i].
    std::vector<std::uint32_t> until = std::vector<std::uint32_t>(kUnits, 0);
    std::vector<Where> where = std::vector<Where>(kUnits, Where::none);
    std::vector<int> shots = std::vector<int>(kUnits, -1);   // a passing failure: it throws this many more times
    std::uint32_t tick = 0;
    bool publishing = false, failures = kFailures;
    long injected = 0;
    std::int32_t thrown = -1;              // the unit whose injected failure threw last
    std::vector<std::uint32_t> dirty_log;  // table 1's dirty reads, in order

    explicit World(unsigned seed) : rng(seed) {}
    unsigned pick(unsigned n) { return unsigned(rng() % n); }
    void maybe_fail([[maybe_unused]] unsigned k, [[maybe_unused]] std::uint32_t i, [[maybe_unused]] Where w) {
#if !XBUFFER_NO_EXCEPTIONS
        if (!failures || !publishing || k != 0 || where[i] != w || tick > until[i] || shots[i] == 0) return;
        if (shots[i] > 0) --shots[i];
        ++injected;
        thrown = std::int32_t(i);
        if (w == Where::whole_load) throw std::bad_alloc();
        throw std::runtime_error("world chunk unavailable");
#endif
    }
    void mutate(unsigned k, std::uint32_t i) {
        Unit& u = now[k][i];
        std::uint64_t m = 0;
        for (unsigned n = 1 + pick(2); n-- > 0;) {
            switch (pick(4)) {
            case 0: u.hp = std::int32_t(pick(1000)); m |= 1; break;
            case 1: u.x += 1 + std::int32_t(pick(5)); m |= 2; break;
            case 2: u.t += 1; m |= 4; break;
            default: u.lvl = std::uint16_t(pick(60000)); m |= 8; break;
            }
        }
        if (!bits[k][i]) queue[k].push_back(std::int32_t(i));
        bits[k][i] |= m;
    }
};

struct Src {
    World* w;
    unsigned k;
    std::uint64_t dirty(std::uint32_t i) const {
        if (k == 0) w->dirty_log.push_back(i);
        w->maybe_fail(k, i, Where::dirty);
        const std::uint64_t b = w->bits[k][i];
        w->bits[k][i] = 0;
        return b;
    }
    Unit& image(std::uint32_t i) const { return w->img[k][i]; }
    void load(std::uint32_t i, Unit& r, std::uint64_t m) const {
        const Unit& u = w->now[k][i];
        if (m & 1) r.hp = u.hp;
        w->maybe_fail(k, i, Where::first_member);
        if (m & 2) r.x = u.x;
        if (m & 4) r.t = u.t;
        if (m & 8) r.lvl = u.lvl;
        w->maybe_fail(k, i, Where::whole_load);   // where the change body is allocated
    }
};

struct Link {
    Conn hot{};
    Conn::cold_type cold;
    std::array<std::map<std::int32_t, std::int32_t>, 2> held;   // unit -> slot
    std::int32_t a = 0, w = 12;                                 // the view: units [a, a + w)
    bool key = true;
    Replica r;
    xs::XSyncCursor cur;
    bool in_view(std::int32_t i) const { return i >= a && i < a + w; }
};

struct Run {
    World world;
    xs::XSyncPublisher pub;
    Failing t1;
    Steady t2;
    std::vector<Link> links = std::vector<Link>(kLinks);
    xs::XSyncOut out;
    std::set<std::int32_t> owed;   // table 1 units an abandon left unpublished
    long abandons = 0, retries = 0, republish = 0, not_taken = 0;
    // Liveness: the units table 1 does last (their work threw in an abandoned
    // publication and they are still carried), known unless a real
    // allocation failure hit since the last completed publication.
    std::set<std::int32_t> failed_before;
    bool known = true;
    long lone_abandons = 0, first_abandons = 0, late_healthy = 0;

    explicit Run(unsigned seed) : world(seed) {
        t1.resize(kUnits);
        t2.resize(kUnits);
        for (auto& l : links) { l.a = std::int32_t(world.pick(kUnits - 12)); l.w = 6 + std::int32_t(world.pick(7)); }
    }

    // Table 1: publish until it succeeds or is abandoned for this tick.
    void publish_failing() {
        const Src src{&world, 0};
        std::vector<std::int32_t> batch(world.queue[0]);
        world.queue[0].clear();   // the game drains its queue; the table keeps what it accepted
#if !XBUFFER_NO_EXCEPTIONS
        // One publication: from its first attempt to its completion or abandon.
        std::set<std::int32_t> at_start = failed_before, threw;   // units whose work threw on its attempts
        bool hit = false;                                         // a real allocation failure hit it
        const auto abandon = [&] {
            const auto skipped = t1.abandon_publication(pub);
            ++abandons;
            owed.clear();   // unpublished this tick, held or not
            for (const auto i : skipped) owed.insert(std::int32_t(i));
            if (hit || !known) {
                known = false;
                failed_before.clear();
            } else {
                // The unit that threw last is listed last; units whose work
                // threw (now or in an earlier publication) follow the others.
                if (skipped.empty() || std::int32_t(skipped.back()) != world.thrown) fail("the unit that threw is not listed last", world.tick);
                std::set<std::int32_t> failed;
                bool tail = false;
                for (const auto u : skipped) {
                    const auto i = std::int32_t(u);
                    if (at_start.count(i) || threw.count(i)) { failed.insert(i); tail = true; }
                    else if (tail) fail("a healthy unit is listed after a failed one", world.tick);
                    else ++late_healthy;
                }
                // A healthy unit is late only behind a unit failing for the
                // first time in this publication.
                const bool first = std::any_of(threw.begin(), threw.end(), [&](std::int32_t i) { return !at_start.count(i); });
                if (!first && failed.size() != skipped.size()) fail("a healthy unit is late behind a unit that failed before", world.tick);
                ++(first ? first_abandons : lone_abandons);
                failed_before = std::move(failed);
            }
            at_start = failed_before;
            threw.clear();
            hit = false;
        };
        for (int attempt = 0;; ++attempt) {
            try {
                world.publishing = true;
                world.thrown = -1;
                {
                    // Early ticks: real allocation failures (staging, the tracked list, the body store).
                    fail_new::Arm arm(world.failures && world.tick < 12 && world.pick(3) == 0 ? long(world.pick(3)) : -1);
                    struct Hit { bool& hit; ~Hit() { hit = hit || fail_new::hits; } } note{hit};
                    t1.publish(pub, batch, src);
                }
                world.publishing = false;
                owed.clear();
                failed_before.clear();
                known = true;
                return;
            } catch (const std::exception&) {
                world.publishing = false;
                if (!pub.interrupted()) {
                    // The copy of the range threw: a real allocation failure
                    // before the source was read. The table took nothing and
                    // there is no publication to abandon: pass the range again.
                    if (world.thrown >= 0) fail("a source read left the publisher ready", world.tick);
                    if (world.pick(4) == 0) {
                        try { (void)t1.abandon_publication(pub); fail("an abandon with nothing taken", world.tick); }
                        catch (const xo::XException& e) { if (e.code() != xo::XErrc::invalid_state) throw; }
                    }
                    ++not_taken;
                    continue;
                }
                batch.clear();
                if (world.thrown >= 0) threw.insert(world.thrown);
                // A message waits for this table.
                if (world.pick(4) == 0) {
                    try { Msg m(pub, links[0].hot, links[0].cold, out, Root{}); fail("a message during an interrupted publication", world.tick); }
                    catch (const xo::XException& e) { if (e.code() != xo::XErrc::invalid_state) throw; }
                }
                if (attempt < 6 && world.pick(3) == 0) { ++retries; continue; }
                abandon();
                if (attempt < 6 && world.pick(3) == 0) { ++republish; continue; }   // carried units go first
                return;
            }
        }
#else
        t1.publish(pub, batch, src);
#endif
    }

    void send(Link& l) {
        const Src s1{&world, 0}, s2{&world, 1};
        std::vector<std::int32_t> left[2], left_slot[2], kept[2], kept_slot[2], entering[2];
        if (l.key) {
            for (const auto& [i, s] : l.held[0]) t1.release(pub, l.cold, std::uint32_t(i), std::uint32_t(s));
            for (const auto& [i, s] : l.held[1]) t2.release(pub, l.cold, std::uint32_t(i), std::uint32_t(s));
            l.held[0].clear();
            l.held[1].clear();
            Msg m(pub, l.hot, l.cold, out, Root{std::int64_t(world.tick)}, 0x500 + std::uint64_t(&l - links.data()));
            for (std::int32_t i = l.a; i < l.a + l.w; ++i) { entering[0].push_back(i); entering[1].push_back(i); }
            t1.enters(m, s1, entering[0], [&](std::size_t r, std::uint32_t s) { l.held[0][entering[0][r]] = std::int32_t(s); });
            t2.enters(m, s2, entering[1], [&](std::size_t r, std::uint32_t s) { l.held[1][entering[1][r]] = std::int32_t(s); });
            m.finish();
            l.key = false;
            l.r.reset();
        } else {
            for (unsigned k = 0; k < 2; ++k) {
                for (auto it = l.held[k].begin(); it != l.held[k].end();) {
                    if (!l.in_view(it->first)) { left[k].push_back(it->first); left_slot[k].push_back(it->second); it = l.held[k].erase(it); }
                    else { kept[k].push_back(it->first); kept_slot[k].push_back(it->second); ++it; }
                }
                for (std::int32_t i = l.a; i < l.a + l.w; ++i) if (!l.held[k].count(i)) entering[k].push_back(i);
            }
            Msg m(pub, l.hot, l.cold, out, Root{std::int64_t(world.tick)});
            t1.leaves(m, left[0], left_slot[0]);
            t2.leaves(m, left[1], left_slot[1]);
            t1.changes(m, kept[0], kept_slot[0]);
            t2.changes(m, kept[1], kept_slot[1]);
            t1.enters(m, s1, entering[0], [&](std::size_t r, std::uint32_t s) { l.held[0][entering[0][r]] = std::int32_t(s); });
            t2.enters(m, s2, entering[1], [&](std::size_t r, std::uint32_t s) { l.held[1][entering[1][r]] = std::int32_t(s); });
            m.finish();
        }
        const auto result = receiver().apply_sync<xo::XCheck::full>(out.view(), l.cur, l.r);
        if (!result) {
            std::fprintf(stderr, "%s\n", result.error().message.c_str());
            fail("a replica rejected a message", world.tick);
        }
    }

    // Every held unit equals the world on the replica, except a unit table 1
    // still owes a change (its holders get it from the next publish).
    void check(bool all) {
        for (auto& l : links) {
            for (unsigned k = 0; k < 2; ++k) {
                for (const auto& [i, s] : l.held[k]) {
                    if (k == 0 && !all && owed.count(i)) continue;
                    const auto& rec = l.r.rec[k];
                    if (std::size_t(s) >= rec.size() || !l.r.held[k][std::size_t(s)]) fail("a held unit is missing", world.tick);
                    if (!same(rec[std::size_t(s)], world.now[k][std::size_t(i)])) fail("a holder's unit differs from the world", world.tick);
                    if (!same(world.img[k][std::size_t(i)], world.now[k][std::size_t(i)])) fail("a held image differs from the world", world.tick);
                }
            }
        }
    }

    void tick_once(bool failures) {
        world.failures = failures && kFailures;
        pub.begin_tick(++world.tick);
        for (unsigned k = 0; k < 2; ++k)
            for (unsigned n = world.pick(8); n-- > 0;) world.mutate(k, world.pick(kUnits));
        if (world.failures && world.pick(4) == 0) {
            const std::uint32_t i = world.pick(kUnits);
            world.where[i] = Where(1 + world.pick(3));
            world.until[i] = world.tick + (world.pick(3) == 0 ? 2 + world.pick(6) : 0);   // one tick or many
            world.shots[i] = world.pick(3) == 0 ? 1 + int(world.pick(2)) : -1;          // or only once or twice
        }
        publish_failing();
        const std::set<std::int32_t> unpublished = owed;
        // Units an earlier attempt captured were published; the tracked list
        // holds only units whose body was written this tick.
        for (const auto i : t1.published_changes(pub))
            if (unpublished.count(std::int32_t(i))) fail("the tracked list holds an abandoned unit", world.tick);
        t2.publish(pub, world.queue[1], Src{&world, 1});   // another table works after an abandon
        world.queue[1].clear();
        for (auto& l : links) {
            if (world.pick(20) == 0) l.key = true;
            l.a = std::max(0, std::min(std::int32_t(kUnits) - l.w, l.a + std::int32_t(world.pick(5)) - 2));
            send(l);
        }
#if XBUFFER_SYNC_CHECKS
        t1.verify_delivered(pub);
        t2.verify_delivered(pub);
#endif
        check(false);
    }
};

// One run from new tables: `ticks` ticks with failures, then one without.
struct Totals {
    long ticks = 0, injected = 0, retries = 0, abandons = 0, first_abandons = 0, lone_abandons = 0,
         republish = 0, late_healthy = 0, not_taken = 0;
};
void model(unsigned seed, int ticks, Totals& total) {
    Run run(seed);
    for (int i = 0; i < ticks; ++i) run.tick_once(true);
    // Failures off: one more tick publishes every carried unit.
    run.tick_once(false);
    if (!run.owed.empty()) fail("units still owed with the failures off", run.world.tick);
    run.check(true);
    total.ticks += run.world.tick;
    total.injected += run.world.injected;
    total.retries += run.retries;
    total.abandons += run.abandons;
    total.first_abandons += run.first_abandons;
    total.lone_abandons += run.lone_abandons;
    total.republish += run.republish;
    total.late_healthy += run.late_healthy;
    total.not_taken += run.not_taken;
}
void models() {
    Totals total;
    for (const unsigned seed : {20261201u, 20261202u, 20261203u}) model(seed, 1500, total);
    for (unsigned seed = 1; seed <= 1000; ++seed) model(seed, 40, total);
    // About 40 percent of what GCC's library gives (other libraries allocate at other points).
    if (kFailures && (total.abandons < 1700 || total.retries < 850 || total.republish < 550 || total.injected < 2200 ||
                      total.first_abandons < 480 || total.lone_abandons < 880 || total.late_healthy < 950 ||
                      total.not_taken < 100))
        fail("too few failures exercised", total.ticks);
    std::printf("test_shared_delta_publisher_abandon: 3 runs of 1500 ticks and 1000 of 40, %ld ticks, %ld injected, "
                "%ld retries, %ld abandons (%ld behind a first failure, %ld behind units that failed before), "
                "%ld republished, %ld healthy units late, %ld throws with the range not taken\n",
                total.ticks, total.injected, total.retries, total.abandons, total.first_abandons, total.lone_abandons,
                total.republish, total.late_healthy, total.not_taken);
}
// The order of the next publish after an abandon, step by step: carried units
// that never failed, the range, then units whose own work threw, one by one.
// A failing unit delays only the units behind it in the publish where it
// fails for the first time.
void liveness() {
#if !XBUFFER_NO_EXCEPTIONS
    Run run(20261201);
    World& w = run.world;
    for (auto& l : run.links) { l.a = 0; l.w = 8; }
    using List = std::vector<std::uint32_t>;
    enum : std::uint32_t { A = 0, H1 = 1, H2 = 2, H3 = 3, B = 4, Z = 5, P = 6, X = 7 };
    const Src src{&w, 0};
    const auto begin = [&] { run.pub.begin_tick(++w.tick); w.dirty_log.clear(); };
    const auto change = [&](List us) { for (const auto u : us) w.mutate(0, u); w.queue[0].clear(); };
    const auto failing = [&](std::uint32_t u, Where where, int shots) {
        w.where[u] = where; w.until[u] = 0xFFFFFFFFu; w.shots[u] = shots;
    };
    const auto attempt = [&](const List& batch) {
        w.publishing = true;
        try {
            run.t1.publish(run.pub, batch, src);
        } catch (const std::exception&) {
            w.publishing = false;
            return false;
        }
        w.publishing = false;
        run.owed.clear();
        return true;
    };
    const auto order = [&](const List& expect, const char* what) {
        if (w.dirty_log != expect) fail(what, long(w.tick));
        w.dirty_log.clear();
    };
    const auto abandon = [&](const List& expect, const char* what) {
        const auto got = run.t1.abandon_publication(run.pub);
        if (!std::equal(got.begin(), got.end(), expect.begin(), expect.end())) fail(what, long(w.tick));
        run.owed.clear();
        for (const auto u : got) run.owed.insert(std::int32_t(u));
    };
    const auto finish = [&] {
        run.t2.publish(run.pub, List{}, Src{&w, 1});
        for (auto& l : run.links) run.send(l);
#if XBUFFER_SYNC_CHECKS
        run.t1.verify_delivered(run.pub);
        run.t2.verify_delivered(run.pub);
#endif
        run.check(false);
    };
    const auto refused = [&](const List& batch) { if (attempt(batch)) fail("a failing unit did not throw", long(w.tick)); };

    begin();   // every link enters units 0..7
    if (!attempt({})) fail("an empty publish threw", long(w.tick));
    finish();

    // A fails reading its dirty bits; H1..H3 sit behind it.
    begin();
    change({A, H1, H2, H3});
    failing(A, Where::dirty, -1);
    refused({A, H1, H2, H3});
    order({A}, "the batch starts with A");
    abandon({H1, H2, H3, A}, "units never attempted first, the unit that threw last");
    change({B});
    refused({B, H2});
    order({H1, H2, H3, B, H2, A}, "carried units, the range, then the unit that failed before");
    abandon({A}, "only the failing unit is late");
    finish();

    // A in the range as well: once, last.
    begin();
    change({H2});
    refused({A, H2});
    order({H2, A}, "a unit that failed before goes last, once");
    abandon({A}, "only the failing unit is late");
    finish();

    // A's dirty read succeeds and its body fails; then its holders leave it.
    begin();
    change({H1});
    failing(A, Where::first_member, -1);
    refused({H1});
    order({H1, A}, "the range, then the unit that failed before");
    abandon({A}, "a held unit whose body failed stays");
    for (auto& l : run.links) l.a = 1;
    finish();

    // Z fails for the first time ahead of A: A is not attempted and stays.
    // Then A's dirty bits are taken with nobody holding it: A leaves.
    begin();
    change({Z});
    failing(A, Where::none, -1);
    failing(Z, Where::dirty, -1);
    refused({Z});
    order({Z}, "the range first");
    abandon({A, Z}, "a unit whose dirty bits were not taken stays");
    refused({});
    order({A, Z}, "units that failed before, in order");
    abandon({Z}, "a unit nobody holds leaves once its dirty bits are taken");
    finish();

    // Failures off: A enters again, as the world has it.
    begin();
    failing(Z, Where::none, -1);
    for (auto& l : run.links) l.a = 0;
    if (!attempt({})) fail("a healed publish threw", long(w.tick));
    order({Z}, "the carried unit");
    finish();
    run.check(true);

    // X throws once while its dirty bits are read; on the retry, in the
    // same order, P's body throws. X goes last after the abandon as well,
    // ahead of P that threw last; H1 and H3 are healthy.
    begin();
    change({P, H1, X, H3});
    failing(P, Where::first_member, -1);
    failing(X, Where::dirty, 1);
    refused({P, H1, X, H3});
    order({P, H1, X}, "the batch in order");
    refused({});
    order({P, H1, X, H3}, "a retry keeps the order");
    abandon({H1, H3, X, P}, "healthy units first, then the units that threw, the last one last");
    refused({});
    order({H1, H3, X, P}, "carried healthy units, then the units that threw");
    abandon({P}, "only the failing unit is late");
    finish();
    begin();
    failing(P, Where::none, -1);
    if (!attempt({})) fail("a healed publish threw", long(w.tick));
    finish();
    run.check(true);
    if (!run.owed.empty()) fail("units still owed", long(w.tick));
#endif
}
} // namespace

int main() {
    liveness();
    models();
}

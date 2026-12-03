// Shared deltas through the receiver (XReceiver::apply_sync, XS 2.0,
// docs/SHARED_DELTA.md): a server writes a stream of messages (units enter,
// change and leave; the head and fixed cells change) and two clients apply
// each one, with XCheck::full and with XCheck::admit. Both hold exactly the
// server's records after every message and their buffers pass load_verified.
// Corrupted copies (bits flipped, cut, extended, two messages spliced) go
// to the full client first: rejected, they change nothing (records and
// cursor); accepted, admit on a copy gives the same result. Then the rules:
// no key yet or a version gap (delta_base_mismatch), head errors, sections
// on the root or on unknown tables, kinds a table does not take, ids not held
// or already held, an entry twice in a message, sections cut short, bodies
// that do not check, and the cursor after a partly applied admit. Last, a
// target whose tables are all fixed, without enter<K> and leave<K>, under
// both checks.
//
// Built with XBUFFER_FORCE_FULL_CHECK=0 so admit is the real admit path. No
// exception of its own: also built as test_shared_delta_sync_noexc.
#define XBUFFER_FORCE_FULL_CHECK 0
#include "fuzz/shared_delta_model.hpp"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace {
using namespace sdm;
using xo::XErrc;

[[noreturn]] void fail(const char* what, int step) {
    std::fprintf(stderr, "test_shared_delta_sync: %s (step %d)\n", what, step);
    std::exit(1);
}

void expect(const xo::XStatus& r, XErrc code, const char* what, int step) {
    if (r.code() != code) {
        std::fprintf(stderr, "test_shared_delta_sync: %s: got %s (%s), want %s\n", what, xo::to_string(r.code()),
                     r ? "" : r.error().message.c_str(), xo::to_string(code));
        fail(what, step);
    }
}

std::string u32(std::uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); }
std::string section(unsigned table, unsigned kind, std::uint32_t count) { return u32(count << 8 | table << 2 | kind); }
// The head record's whole body.
std::string root(const Head& h) {
    xs::XSyncOut o;
    xs::put_whole_op(o, 0, h);
    return std::string(o.view().substr(4));
}
// A message with the head and root the stream's next delta has, then sections from text.
std::string next_delta(const Replica& r, std::string_view sections, const Head& h = Head{}) {
    return std::string("XS\x02\x00", 4) + u32(r.cur.version() + 1) + root(h) + std::string(sections);
}
std::string key_head(std::uint64_t stream, std::uint32_t version) {
    return std::string("XS\x02\x01", 4) + u32(version) + std::string(reinterpret_cast<const char*>(&stream), 8) + root(Head{});
}
// Unit u's whole body and the change body of the members in mask.
std::string whole(const Unit& u) {
    xs::XSyncOut o;
    xs::put_whole_op(o, 0, u);
    return std::string(o.view().substr(4));
}
std::string change(const Unit& u, std::uint64_t mask) {
    xs::XSyncOut o;
    xs::put_change_op(o, 0, u, mask);
    return std::string(o.view().substr(4));
}

struct SlotLimitedTarget : Target {
    template <unsigned K> std::int64_t enter(std::uint32_t id) {
        return idx.size() == 20 ? -1 : Target::template enter<K>(id);
    }
};

struct OrderedTarget : Target {
    struct Event {
        unsigned table;
        std::uint32_t id;
        bool left = false;
        bool operator==(const Event&) const = default;
    };
    std::vector<Event> events;

    template <unsigned K> void applied(std::uint32_t id, std::int64_t handle) {
        if (Target::template find<K>(id) != handle) fail("applied handle", -1);
        events.push_back({K, id});
    }
    template <unsigned K> void leave(std::uint32_t id, std::int64_t handle) {
        if (Target::template find<K>(id) != handle) fail("leave handle", -1);
        events.push_back({K, id, true});
        Target::template leave<K>(id, handle);
    }
};

void reserved_runs() {
    Replica storage;
    OrderedTarget target;
    target.buf = &storage.buf;
    xs::XSyncScratch scratch;
    xs::XSyncStreamState state;
    for (std::size_t n : {0, 16, 17, 64, 65, 140, 1})
        expect(scratch.try_reserve_operations(n), XErrc::ok, "prepare worker", int(n));
    Server source;
    source.v().units.resize(1);
    Unit& u = source.v().units[0];
    xs::XSyncOut out;
    constexpr auto highest = std::numeric_limits<std::uint32_t>::max();
    std::vector<OrderedTarget::Event> expected{{kHead, 0}};
    {
        xs::XSyncWriter key(out, Head{}, 7, 42);
        for (unsigned part = 0; part < 2; ++part) {
            key.begin(kUnit, xs::enter);
            for (unsigned j = 0; j < 65; ++j) {
                u.id = highest - (65 * part + j);
                key.whole(u.id, u);
                expected.push_back({kUnit, u.id});
            }
            key.end();
        }
        key.begin(kCell, xs::enter);
        key.whole(0, Cell{4, 0, false});
        key.end();
        expected.push_back({kCell, 0});
        key.finish();
    }
    expect(receiver().apply_sync<xo::XCheck::full>(out.view(), state, target, scratch), XErrc::ok, "apply split key", 7);
    if (target.events != expected || target.idx.size() != 130) fail("split key callback order", 7);
    expect(scratch.try_reserve_operations(std::numeric_limits<std::size_t>::max()), XErrc::length_error, "worker count limit", 7);

    target.events.clear();
    {
        xs::XSyncWriter delta(out, Head{}, 8);
        for (unsigned j = 0; j < 2; ++j) {
            delta.begin(kUnit, xs::leave);
            delta.leave(highest - j);
            delta.end();
        }
        delta.begin(kCell, xs::change);
        delta.change(0, Cell{9, 0, false}, 1);
        delta.end();
        delta.begin(kUnit, xs::change);
        u.hp = 89;
        delta.change(highest - 2, u, 2);
        delta.end();
        delta.begin(kUnit, xs::enter);
        u.id = 10;
        delta.whole(u.id, u);
        delta.end();
        delta.finish();
    }
    expect(receiver().apply_sync<xo::XCheck::full>(out.view(), state, target, scratch), XErrc::ok, "apply mixed runs", 8);
    expected = {{kHead, 0}, {kUnit, highest, true}, {kUnit, highest - 1, true},
                {kCell, 0}, {kUnit, highest - 2}, {kUnit, 10}};
    if (target.events != expected || state.stream() != 42 || state.version() != 8 ||
        target.view().cells[0].terrain != 9 || target.idx.size() != 129 ||
        target.record<kUnit>(target.find<kUnit>(highest - 2)).hp != 89)
        fail("mixed run result or order", 8);
}


// A fanout worker visits independent streams and may hand a stream to another
// worker for the next tick. Keys and changes reuse operation IDs across streams.
void shared_scratch() {
    constexpr std::size_t counts[] = {15, 65, 137};
    Server servers[3];
    Replica clients[3], reference[3];
    xs::XSyncStreamState states[3];
    xs::XSyncScratch workers[2];
    expect(reference[1].cur.try_reserve_operations(counts[1]), XErrc::ok, "prepare cursor", -1);
    for (unsigned i = 0; i < 3; ++i) {
        auto& s = servers[i];
        s.stream += i;
        s.version = 100 * i;
        s.v().units.resize(counts[i]);
        s.b().units.resize(counts[i]);
        for (std::size_t k = 0; k < counts[i]; ++k) {
            s.ids.push_back(std::uint32_t(k + 1));
            auto& u = s.v().units[k];
            u.id = s.ids.back();
            u.hp = std::int32_t(1000 * i + k);
        }
    }
    for (unsigned tick = 0; tick < 9; ++tick) {
        if (tick == 4) workers[0].release();
        for (unsigned i = 0; i < 3; ++i) {
            auto& s = servers[i];
            bool key = tick == 0 || (tick == 6 && i == 1);
            if (key) {
                states[i].clear();
                clients[i].reset();
                reference[i].reset();
            }
            s.v().head.tick = tick;
            for (std::size_t k = 0; k < counts[i]; k += (tick % 3 == 1 ? 11 : 1))
                s.v().units[k].hp += std::int32_t(i + tick);
            const std::string_view msg = key ? s.key() : s.delta();
            auto& worker = workers[tick == 0 ? 0 : (tick + i) % 2];
            auto result = tick % 3 == 1
                ? receiver().apply_sync<xo::XCheck::admit>(msg, states[i], clients[i].t, worker)
                : receiver().apply_sync<xo::XCheck::full>(std::as_bytes(std::span(msg.data(), msg.size())),
                                                         states[i], clients[i].t, worker);
            expect(result, XErrc::ok, "worker scratch receive", int(tick));
            expect(apply_full(reference[i], msg), XErrc::ok, "cursor receive", int(tick));
            if (states[i].empty() || states[i].stream() != s.stream || states[i].version() != s.version ||
                !s.matches(clients[i]) || !s.matches(reference[i]) ||
                clients[i].t.applied_ops != reference[i].t.applied_ops)
                fail("independent stream state or target", int(tick));
            if (tick == 3) {
                auto& cursor = reference[i].cur;
                expect(cursor.try_reserve_operations(std::numeric_limits<std::size_t>::max()), XErrc::length_error, "cursor count limit", int(tick));
                if (cursor.empty() || cursor.stream() != s.stream || cursor.version() != s.version) fail("reservation changed cursor", int(tick));
                expect(receiver().apply_sync<xo::XCheck::full>(msg, states[i], clients[i].t, worker),
                       XErrc::delta_base_mismatch, "redelivery on worker", int(tick));
                if (states[i].version() != s.version || !s.matches(clients[i]) ||
                    clients[i].t.applied_ops != reference[i].t.applied_ops)
                    fail("redelivery changed the replica", int(tick));
            }
        }
    }

    // The message is valid, but this target runs out of slots while applying
    // its key. The worker remains usable by an unrelated, current stream.
    Replica limited_view;
    SlotLimitedTarget limited;
    limited.buf = &limited_view.buf;
    xs::XSyncStreamState limited_state;
    Server empty;
    expect(receiver().apply_sync<xo::XCheck::full>(empty.key(), limited_state, limited, workers[0]),
           XErrc::ok, "initialize limited target", -1);
    expect(receiver().apply_sync<xo::XCheck::full>(servers[2].key(), limited_state, limited, workers[0]),
           XErrc::invalid_payload, "target at capacity", -1);
    if (!limited_state.empty() || limited.idx.size() != 20) fail("partial apply on limited target", -1);
    expect(receiver().apply_sync<xo::XCheck::full>(servers[0].delta(), states[0], clients[0].t, workers[0]),
           XErrc::ok, "reuse worker after target refusal", -1);
    if (!servers[0].matches(clients[0]) || states[0].version() != servers[0].version)
        fail("worker after target refusal", -1);
}

void rules() {
    Server s;
    std::mt19937 rng(7);
    auto pick = [&](unsigned n) { return unsigned(rng() % n); };
    for (int i = 0; i < 20; ++i) s.step(pick);
    Replica r;
    // No key applied yet.
    s.delta();
    expect(apply_full(r, s.msg.view()), XErrc::delta_base_mismatch, "delta before a key (full)", -1);
    expect(apply_admit(r, s.msg.view()), XErrc::delta_base_mismatch, "delta before a key (admit)", -1);
    if (xs::is_key(s.msg.view())) fail("is_key on a delta", -1);
    std::string key(s.key());
    if (!xs::is_key(key)) fail("is_key on a key", -1);
    expect(apply_full(r, key), XErrc::ok, "key", -1);
    if (r.cur.empty() || r.cur.version() != s.version || r.cur.stream() != s.stream) fail("cursor after a key", -1);
    if (!s.matches(r)) fail("key result", -1);
    // A gap: skip one message.
    s.step(pick);
    s.delta();
    s.step(pick);
    std::string next(s.delta());
    expect(apply_full(r, next), XErrc::delta_base_mismatch, "version gap (full)", -1);
    expect(apply_admit(r, next), XErrc::delta_base_mismatch, "version gap (admit)", -1);
    if (r.cur.empty()) fail("a gap emptied the cursor", -1);
    // Recover with a key on a reset view.
    r.reset();
    expect(apply_admit(r, s.key()), XErrc::ok, "recovery key", -1);
    if (!s.matches(r)) fail("recovery result", -1);
    // Head errors.
    expect(apply_full(r, std::string_view()), XErrc::truncated, "empty message", -1);
    expect(apply_full(r, "XS\x02"), XErrc::truncated, "short head", -1);
    expect(apply_full(r, std::string_view("XT\x02\x00\x01\x00\x00\x00", 8)), XErrc::bad_magic, "magic", -1);
    expect(apply_full(r, std::string_view("XS\x01\x00\x01\x00\x00\x00", 8)), XErrc::unsupported_version, "format byte (XS 1.0)", -1);
    expect(apply_admit(r, std::string_view("XS\x02\x02\x01\x00\x00\x00", 8)), XErrc::unsupported_flags, "flags", -1);
    expect(apply_full(r, std::string_view("XS\x02\x01\x01\x00\x00\x00\x00\x00", 10)), XErrc::truncated, "key without its stream", -1);
    expect(apply_full(r, next_delta(r, "").substr(0, 12)), XErrc::truncated, "delta cut inside its root", -1);
    expect(apply_admit(r, key_head(9, 1).substr(0, 20)), XErrc::truncated, "key cut inside its root", -1);
    const std::uint32_t v = r.cur.version();
    // A delta of the root only applies and advances the version.
    expect(apply_full(r, next_delta(r, "", Head{77, 5, true})), XErrc::ok, "root-only delta", -1);
    if (r.cur.version() != v + 1 || r.t.view().head.tick != 77 || !r.t.view().head.paused) fail("root-only delta result", -1);
    // An empty section applies too.
    expect(apply_admit(r, next_delta(r, section(kUnit, xs::change, 0))), XErrc::ok, "empty section", -1);
    s.version = r.cur.version();
    s.v().head = r.t.view().head;
    // Op errors, for both tiers; none of them changes anything under full.
    if (s.ids.empty()) fail("model has no units", -1);
    const std::uint32_t held = s.ids[0];
    const Unit& hu = s.v().units[0];
    const std::string leave_held = section(kUnit, xs::leave, 1) + u32(held);
    struct Bad { std::string sections; XErrc code; const char* what; bool admit_rejects; };
    const Bad bad[] = {
        {section(5, xs::change, 1) + u32(0) + std::string(1, '\0'), XErrc::invalid_payload, "unknown table", true},
        {section(kHead, xs::change, 1) + u32(0) + std::string(1, '\0'), XErrc::invalid_payload, "an op on the root", true},
        {section(kCell, xs::leave, 1) + u32(0), XErrc::invalid_payload, "leave on a fixed table", true},
        {section(kCell, 3, 1) + u32(0), XErrc::invalid_payload, "kind 3", true},
        {section(kUnit, 3, 1) + u32(held), XErrc::invalid_payload, "kind 3 on a keyed table", true},
        {section(kCell, xs::change, 1) + u32(9) + std::string(1, '\0'), XErrc::invalid_payload, "cell not held", true},
        {section(kUnit, xs::change, 1) + u32(0x7f) + change(hu, 1), XErrc::invalid_payload, "change of a unit not held", true},
        {section(kUnit, xs::leave, 1) + u32(0x7f), XErrc::invalid_payload, "leave of a unit not held", true},
        {section(kUnit, xs::enter, 1) + u32(held) + whole(hu), XErrc::invalid_payload, "enter of a unit held", true},
        {section(kUnit, xs::leave, 2) + u32(held) + u32(held), XErrc::invalid_payload, "a unit twice in a section", true},
        {leave_held + section(kUnit, xs::change, 1) + u32(held) + change(hu, 1), XErrc::invalid_payload, "a unit in two sections", true},
        {section(kUnit, xs::leave, 2) + u32(held), XErrc::truncated, "fewer ops than counted", true},
        {leave_held + std::string(3, '\0'), XErrc::truncated, "bytes after the last section", true},
        {section(kUnit, xs::change, 1) + u32(held) + std::string("\x00\x02", 2), XErrc::invalid_payload, "member mask past the members", false},
        {section(kCell, xs::change, 1) + u32(0) + std::string("\x04\x02", 2), XErrc::invalid_payload, "a bool of 2 (plain member)", false},
        {section(kCell, xs::enter, 1) + u32(0) + std::string(12, '\0') + std::string(1, '\x03'), XErrc::invalid_payload, "a bool of 3 (whole body)", false},
        {section(kUnit, xs::change, 1) + u32(held) + std::string("\x10\x00", 2) + u32(1000) + "abc", XErrc::invalid_payload, "string past the end", false},
        {section(kUnit, xs::change, 1) + u32(held) + std::string("\x20\x00", 2) + u32(3) + "abcd", XErrc::invalid_payload, "vector past the end", false},
        {section(kCell, xs::change, 1) + u32(0) + std::string(1, '\x01'), XErrc::invalid_payload, "member cut short", false},
    };
    for (const Bad& b : bad) {
        const std::string m = next_delta(r, b.sections);
        Replica before(r);
        expect(apply_full(r, m), b.code, b.what, -1);
        if (!same_state(r, before)) fail("a rejected message changed the full client", -1);
        if (b.admit_rejects) {
            Replica twin(r);
            if (apply_admit(twin, m)) fail("admit accepted a bad message", -1);
        }
    }
    // A root bool that is not 0 or 1: full rejects it.
    {
        std::string m = next_delta(r, "");
        m[8 + 12] = 2;   // Head::paused, after tick and seq
        Replica before(r);
        expect(apply_full(r, m), XErrc::invalid_payload, "root bool of 2", -1);
        if (!same_state(r, before)) fail("a rejected root changed the full client", -1);
    }
    // admit applies op by op: an op it rejects after others applied leaves
    // the cursor empty (only a key applies next).
    {
        const std::string m = next_delta(r, section(kUnit, xs::leave, 2) + u32(held) + u32(0x7f));
        Replica twin(r);
        expect(apply_admit(twin, m), XErrc::invalid_payload, "partly applied admit", -1);
        if (!twin.cur.empty()) fail("cursor after a partly applied admit", -1);
        expect(apply_admit(twin, next_delta(r, "")), XErrc::delta_base_mismatch, "delta after a partly applied admit", -1);
        // full on the same message changes nothing.
        Replica before(r);
        expect(apply_full(r, m), XErrc::invalid_payload, "full on the same message", -1);
        if (!same_state(r, before)) fail("full changed the client", -1);
    }
    // Entries twice: messages of up to 64 ops look them up in a filter
    // (an op whose bit is set is compared with the ops before it), longer
    // ones in the cursor's table.
    {
        const std::string empty_unit(xs::XRecordBody<Unit>::whole_body::fixed, '\0');   // plain bytes and container mask zero
        auto key_msg = [&](const std::vector<std::uint32_t>& ids, std::size_t split) {
            std::string m = key_head(0x77, 1);
            // Two sections (the second from split on): the check spans them.
            for (std::size_t a = 0; a < ids.size();) {
                const std::size_t b = a < split ? std::min(split, ids.size()) : ids.size();
                m += section(kUnit, xs::enter, std::uint32_t(b - a));
                for (std::size_t i = a; i < b; ++i) m += u32(ids[i]) + empty_unit;
                a = b;
            }
            return m;
        };
        std::vector<std::uint32_t> many;
        for (std::uint32_t i = 0; i < 300; ++i) many.push_back(1000 + i * 7);
        Replica k;
        expect(apply_full(k, key_msg(many, 40)), XErrc::ok, "300 entries", -1);
        if (k.t.idx.size() != 300) fail("300 entries held", -1);
        Replica fresh;
        for (const std::size_t at : {std::size_t(10), std::size_t(64), std::size_t(65), std::size_t(299)}) {
            std::vector<std::uint32_t> twice = many;
            twice.insert(twice.begin() + std::ptrdiff_t(at), many[at / 2]);
            Replica k2;
            expect(apply_full(k2, key_msg(twice, 40)), XErrc::invalid_payload, "an entry twice", -1);
            if (!same_state(k2, fresh)) fail("a message with an entry twice changed the client", -1);
        }
        // Two entries on the same filter bit are two entries.
        auto bit = [](std::uint32_t id) { return unsigned((((std::uint64_t(kUnit) << 32) | id) * 0x9E3779B97F4A7C15ull) >> 56); };
        std::uint32_t a = 1, b = 2;
        while (bit(b) != bit(a)) ++b;
        Replica k3;
        expect(apply_full(k3, key_msg({a, b}, 1)), XErrc::ok, "two entries on one filter bit", -1);
        if (k3.t.idx.size() != 2) fail("two entries on one filter bit held", -1);
        Replica k4;
        expect(apply_full(k4, key_msg({a, b, a}, 2)), XErrc::invalid_payload, "an entry twice behind a filter hit", -1);
        if (!same_state(k4, fresh)) fail("an entry twice behind a filter hit changed the client", -1);
        // The same id in two tables is two entries.
        Replica k5;
        expect(apply_full(k5, key_head(0x77, 1) + section(kUnit, xs::enter, 1) + u32(1) + empty_unit +
                                  section(kCell, xs::change, 1) + u32(1) + std::string(1, '\0')),
               XErrc::ok, "id 1 in two tables", -1);
    }
}

// A target whose tables are all fixed has no enter<K> or leave<K>
// (docs/SHARED_DELTA.md: those are for keyed tables). Both checks take it;
// admit did not compile for it with Clang or MSVC before 2.0.0.
struct FixedTarget {
    using tables = std::tuple<Head, Cell>;
    template <unsigned K> static constexpr bool keyed = false;
    Head head;
    Cell cells[kCells];
    template <unsigned K> std::int64_t find(std::uint32_t id) {
        if constexpr (K == 0) return id == 0 ? 0 : -1;
        else return id < kCells ? std::int64_t(id) : -1;
    }
    template <unsigned K> auto& record(std::int64_t h) {
        if constexpr (K == 0) return head;
        else return cells[std::size_t(h)];
    }
};

void fixed_only() {
    for (const bool admit : {true, false}) {
        const char* const what = admit ? "fixed-only target (admit)" : "fixed-only target (full)";
        FixedTarget t;
        xs::XSyncCursor cur;
        auto apply = [&](std::string_view m) {
            return admit ? receiver().apply_sync<xo::XCheck::admit>(m, cur, t)
                         : receiver().apply_sync<xo::XCheck::full>(m, cur, t);
        };
        xs::XSyncOut key;
        {
            xs::XSyncWriter w(key, Head{5, 1, false}, 1, 0x99);
            w.begin(1, xs::enter);
            for (std::uint32_t i = 0; i < kCells; ++i) w.whole(i, Cell{std::int32_t(i), std::int64_t(10 + i), i % 2 == 0});
            w.end();
            w.finish();
        }
        expect(apply(key.view()), XErrc::ok, what, -1);
        xs::XSyncOut delta;
        {
            xs::XSyncWriter w(delta, Head{6, 2, true}, 2);
            w.begin(1, xs::enter);   // a fixed table's enter writes the whole record
            w.whole(2, Cell{-2, 77, false});
            w.end();
            w.begin(1, xs::change);
            w.change(4, Cell{-4, 99, false}, 0b011);   // terrain and owner
            w.end();
            w.finish();
        }
        expect(apply(delta.view()), XErrc::ok, what, -1);
        if (t.head.tick != 6 || t.head.seq != 2 || !t.head.paused || cur.version() != 2) fail(what, -1);
        for (std::uint32_t i = 0; i < kCells; ++i) {
            const Cell& c = t.cells[i];
            const Cell want = i == 2   ? Cell{-2, 77, false}
                              : i == 4 ? Cell{-4, 99, true}
                                       : Cell{std::int32_t(i), std::int64_t(10 + i), i % 2 == 0};
            if (c.terrain != want.terrain || c.owner != want.owner || c.lit != want.lit) fail(what, int(i));
        }
        // A fixed table takes no leave.
        expect(apply(std::string("XS\x02\x00", 4) + u32(3) + root(Head{}) + section(1, xs::leave, 1) + u32(0)),
               XErrc::invalid_payload, what, -1);
    }
}

std::string corrupt(std::string m, std::mt19937& rng, const std::string& other) {
    switch (rng() % 4) {
    case 0: for (unsigned i = 0, n = 1 + unsigned(rng() % 3); i < n; ++i) m[4 + rng() % (m.size() - 4)] ^= char(1u << (rng() % 8)); break;
    case 1: m.resize(4 + rng() % (m.size() - 4)); break;
    case 2: m.push_back(char(rng())); break;
    default: if (other.size() > 8 && m.size() > 8) m = m.substr(0, 8 + rng() % (m.size() - 8)) + other.substr(8 + rng() % (other.size() - 8)); break;
    }
    return m;
}
} // namespace

// The three-argument apply_sync binds nothing: the target passed with a
// cursor may be at another address for each message, in every build (the
// tests are built without NDEBUG, so with XBUFFER_SYNC_CHECKS). Three
// programs, each with the default and the full check, through a string view
// and a byte span: replicas kept in a std::vector that grows while their
// cursors stay in another; an adapter over the program's records made for
// each message; a replica moved to another object while its cursor stays.
struct Records {
    std::unique_ptr<xo::XUntypedBuffer> buf = std::make_unique<xo::XUntypedBuffer>(make_view());
    Target t;
    Records() { t.buf = buf.get(); }
};
struct Adapter {   // the records belong to the program, not to the adapter
    using tables = Target::tables;
    template <unsigned K> static constexpr bool keyed = Target::template keyed<K>;
    Target* records;
    template <unsigned K> std::int64_t find(std::uint32_t id) { return records->template find<K>(id); }
    template <unsigned K> auto& record(std::int64_t h) { return records->template record<K>(h); }
    template <unsigned K> std::int64_t enter(std::uint32_t id) { return records->template enter<K>(id); }
    template <unsigned K> void leave(std::uint32_t id, std::int64_t h) { records->template leave<K>(id, h); }
    template <unsigned K> void applied(std::uint32_t id, std::int64_t h) { records->template applied<K>(id, h); }
};
// how: bit 0 the full check, bit 1 a byte span.
template <class T> xo::XStatus apply_cursor(std::string_view msg, xs::XSyncCursor& cur, T& t, unsigned how) {
    const auto bytes = std::as_bytes(std::span<const char>(msg.data(), msg.size()));
    switch (how) {
    case 0: return receiver().apply_sync<xo::XCheck::admit>(msg, cur, t);
    case 1: return receiver().apply_sync<xo::XCheck::full>(msg, cur, t);
    case 2: return receiver().apply_sync<xo::XCheck::admit>(bytes, cur, t);
    default: return receiver().apply_sync<xo::XCheck::full>(bytes, cur, t);
    }
}
void cursor_takes_a_target_at_any_address() {
    std::mt19937 rng(20261202);
    auto pick = [&](unsigned n) { return unsigned(rng() % n); };
    for (unsigned how = 0; how < 4; ++how) {
        {   // replicas in one vector, their cursors in another; the replicas move
            constexpr std::size_t n = 9;   // reallocations at 2, 3, 5 and 9 replicas with doubling
            std::vector<Server> servers(n);
            std::vector<xs::XSyncCursor> cursors(n);
            std::vector<Records> replicas;
            unsigned moves = 0;
            for (std::size_t i = 0; i < n; ++i) {
                const auto* const before = replicas.data();
                const bool grows = replicas.size() == replicas.capacity();
                replicas.emplace_back();
                if (grows && i) {
                    if (replicas.data() == before) fail("vector: it did not reallocate", int(i));
                    ++moves;
                }
                for (int k = 0; k < 20; ++k) servers[i].step(pick);
                expect(apply_cursor(servers[i].key(), cursors[i], replicas[i].t, how), XErrc::ok, "vector: key", int(i));
                for (std::size_t j = 0; j <= i; ++j) {
                    servers[j].step(pick);
                    expect(apply_cursor(servers[j].delta(), cursors[j], replicas[j].t, how), XErrc::ok,
                           "vector: a delta after the replicas moved", int(i));
                    if (!servers[j].matches(replicas[j].t)) fail("vector: records", int(i));
                }
            }
            if (moves < 3) fail("vector: too few reallocations", int(moves));
        }
        {   // an adapter made for each message, at a new address each time
            Server s;
            Records records;
            xs::XSyncCursor cur;
            for (int k = 0; k < 20; ++k) s.step(pick);
            auto adapter = std::make_unique<Adapter>(Adapter{&records.t});
            expect(apply_cursor(s.key(), cur, *adapter, how), XErrc::ok, "adapter: key", -1);
            for (int m = 0; m < 20; ++m) {
                auto next = std::make_unique<Adapter>(Adapter{&records.t});   // made while the last one lives
                adapter = std::move(next);
                s.step(pick);
                expect(apply_cursor(s.delta(), cur, *adapter, how), XErrc::ok, "adapter: a new adapter per message", m);
                if (!s.matches(records.t)) fail("adapter: records", m);
            }
        }
        {   // a replica moved to another object, its cursor kept
            Server s;
            xs::XSyncCursor cur;
            Records first;
            for (int k = 0; k < 20; ++k) s.step(pick);
            expect(apply_cursor(s.key(), cur, first.t, how), XErrc::ok, "moved: key", -1);
            Records second(std::move(first));
            s.step(pick);
            expect(apply_cursor(s.delta(), cur, second.t, how), XErrc::ok, "moved: a delta to the moved replica", -1);
            if (!s.matches(second.t)) fail("moved: records", -1);
            Records third;
            third = std::move(second);
            s.step(pick);
            expect(apply_cursor(s.delta(), cur, third.t, how), XErrc::ok, "moved: a delta after a move assignment", -1);
            if (!s.matches(third.t)) fail("moved: records after a move assignment", -1);
        }
    }
}

#if XBUFFER_SYNC_CHECKS
// With XBUFFER_SYNC_CHECKS (on without NDEBUG): an apply nested in another
// apply's callback on the same XSyncScratch is refused and changes nothing,
// and the outer apply completes; a stream state that holds a stream is
// refused for another target until clear() or a copy unbinds it.
struct NestingTarget : Target {
    xs::XSyncScratch* scratch = nullptr;
    xs::XSyncStreamState* inner_state = nullptr;
    Target* inner = nullptr;
    std::string inner_msg;
    xo::XStatus inner_result;
    bool nested = false;
    template <unsigned K> void applied(std::uint32_t id, std::int64_t h) {
        Target::template applied<K>(id, h);
        if (K == kUnit && !nested && scratch) {
            nested = true;
            inner_result = receiver().apply_sync<xo::XCheck::full>(inner_msg, *inner_state, *inner, *scratch);
        }
    }
};
void scratch_and_state_misuse() {
    Server servers[2];
    for (unsigned i = 0; i < 2; ++i) {
        auto& s = servers[i];
        s.stream += 7 + i;
        const std::size_t n = i == 0 ? 40 : 200;
        s.v().units.resize(n);
        s.b().units.resize(n);
        for (std::size_t k = 0; k < n; ++k) {
            s.ids.push_back(std::uint32_t(k + 1));
            s.v().units[k].id = s.ids.back();
            s.v().units[k].hp = std::int32_t(10 * i + k);
        }
    }
    const std::string outer_key(servers[0].key()), inner_key(servers[1].key());
    Replica outer, inner, reference;
    NestingTarget nesting;
    nesting.buf = &outer.buf;
    xs::XSyncScratch scratch;
    xs::XSyncStreamState outer_state, inner_state;
    nesting.scratch = &scratch;
    nesting.inner_state = &inner_state;
    nesting.inner = &inner.t;
    nesting.inner_msg = inner_key;
    expect(receiver().apply_sync<xo::XCheck::full>(outer_key, outer_state, nesting, scratch), XErrc::ok,
           "outer apply with a nested apply", -1);
    expect(nesting.inner_result, XErrc::invalid_state, "nested apply on a scratch in use", -1);
    expect(apply_full(reference, outer_key), XErrc::ok, "reference key", -1);
    if (!nesting.nested || !inner_state.empty() || !inner.t.idx.empty() ||
        nesting.idx.size() != reference.t.idx.size() || outer_state.version() != reference.cur.version())
        fail("nested apply refusal changed a stream or the outer apply", -1);
    nesting.scratch = nullptr;
    expect(receiver().apply_sync<xo::XCheck::full>(inner_key, inner_state, inner.t, scratch), XErrc::ok,
           "scratch free after the outer apply", -1);

    // outer_state holds stream 0 for `nesting`: another target is refused.
    const std::string delta(servers[0].delta());
    for (const bool full : {true, false}) {
        auto result = full ? receiver().apply_sync<xo::XCheck::full>(delta, outer_state, inner.t, scratch)
                           : receiver().apply_sync<xo::XCheck::admit>(delta, outer_state, inner.t, scratch);
        expect(result, XErrc::invalid_argument, "stream state with another target", -1);
        if (outer_state.empty() || outer_state.version() != reference.cur.version())
            fail("refused target changed the stream state", -1);
    }
    expect(receiver().apply_sync<xo::XCheck::full>(delta, outer_state, nesting, scratch), XErrc::ok,
           "stream state with its own target", -1);
    // A copy is bound to no target; clear() lets a key bind it again.
    Replica twin, other;
    xs::XSyncStreamState copy(outer_state);
    expect(receiver().apply_sync<xo::XCheck::full>(outer_key, copy, twin.t, scratch), XErrc::ok,
           "copied state takes another target", -1);
    outer_state.clear();
    expect(receiver().apply_sync<xo::XCheck::full>(outer_key, outer_state, other.t, scratch), XErrc::ok,
           "cleared state binds to a new target", -1);
    expect(receiver().apply_sync<xo::XCheck::full>(servers[0].delta(), outer_state, nesting, scratch),
           XErrc::invalid_argument, "rebound state with its old target", -1);
    // unbind() keeps the stream and lets the next message bind the state: a
    // target copied without its state.
    std::mt19937 rng(7);
    auto pick = [&](unsigned n) { return unsigned(rng() % n); };
    Server s;
    for (int k = 0; k < 10; ++k) s.step(pick);
    Replica first;
    xs::XSyncStreamState state;
    expect(receiver().apply_sync<xo::XCheck::full>(s.key(), state, first.t, scratch), XErrc::ok, "unbind: key", -1);
    Replica second(first);
    s.step(pick);
    const std::string next(s.delta());
    expect(receiver().apply_sync<xo::XCheck::full>(next, state, second.t, scratch), XErrc::invalid_argument,
           "unbind: target copied without its state", -1);
    const std::uint32_t at = state.version();
    state.unbind();
    expect(receiver().apply_sync<xo::XCheck::full>(next, state, second.t, scratch), XErrc::ok,
           "unbind: the copied target", -1);
    if (state.version() != at + 1 || !s.matches(second)) fail("unbind() changed the stream", -1);
}

// With XBUFFER_SYNC_CHECKS: replicas that keep their target and their stream
// position together are moved by a std::vector that reallocates between
// messages and swapped with std::swap, with no call from the application.
template <class Position> struct MovableClient {
    std::unique_ptr<xo::XUntypedBuffer> buf = std::make_unique<xo::XUntypedBuffer>(make_view());
    Target t;
    Position at;
    std::size_t server = 0;
    MovableClient() { t.buf = buf.get(); }
};
template <class Position> void replicas_move_with_their_position() {
    using Client = MovableClient<Position>;
    std::mt19937 rng(20261201);
    auto pick = [&](unsigned n) { return unsigned(rng() % n); };
    constexpr std::size_t n = 9;   // reallocations at 2, 3, 5 and 9 clients with doubling
    std::vector<Server> servers(n);
    xs::XSyncScratch scratch;
    auto apply = [&](Client& c, std::string_view msg, bool full) {
        if constexpr (std::is_same_v<Position, xs::XSyncCursor>)
            return full ? receiver().apply_sync<xo::XCheck::full>(msg, c.at, c.t)
                        : receiver().apply_sync<xo::XCheck::admit>(msg, c.at, c.t);
        else
            return full ? receiver().apply_sync<xo::XCheck::full>(msg, c.at, c.t, scratch)
                        : receiver().apply_sync<xo::XCheck::admit>(msg, c.at, c.t, scratch);
    };
    std::vector<Client> clients;
    int step = 0;
    auto tick = [&] {
        ++step;
        for (std::size_t i = 0; i < clients.size(); ++i) {
            Server& s = servers[clients[i].server];
            for (unsigned k = 0, m = 1 + pick(3); k < m; ++k) s.step(pick);
            expect(apply(clients[i], s.delta(), (step + i) % 2 == 0), XErrc::ok, "moved replica's delta", step);
            if (!s.matches(clients[i].t)) fail("moved replica's records", step);
        }
    };
    unsigned moves = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const auto* const before = clients.data();
        const bool full = clients.size() == clients.capacity();
        clients.emplace_back();   // moves every client when the vector was full
        if (full && i) {
            if (clients.data() == before) fail("the vector did not reallocate", int(i));
            ++moves;
        }
        clients.back().server = i;
        for (int k = 0; k < 20; ++k) servers[i].step(pick);
        expect(apply(clients.back(), servers[i].key(), true), XErrc::ok, "moved replica's key", int(i));
        tick();
    }
    if (moves < 3) fail("too few reallocations", int(moves));
    std::swap(clients[0], clients[n - 1]);
    std::swap(clients[1], clients[2]);
    tick();
    tick();
}
#endif

int main() {
    reserved_runs();
    shared_scratch();
    cursor_takes_a_target_at_any_address();
#if XBUFFER_SYNC_CHECKS
    scratch_and_state_misuse();
    replicas_move_with_their_position<xs::XSyncStreamState>();
    replicas_move_with_their_position<xs::XSyncCursor>();
#endif
    rules();
    fixed_only();
    std::mt19937 rng(20261110);
    auto pick = [&](unsigned n) { return unsigned(rng() % n); };
    Server s;
    for (int i = 0; i < 30; ++i) s.step(pick);
    Replica full(16), admit(200);
    const std::string key(s.key());
    expect(apply_full(full, key), XErrc::ok, "key (full)", 0);
    expect(apply_admit(admit, key), XErrc::ok, "key (admit)", 0);
    if (!s.matches(full) || !s.matches(admit)) fail("key result", 0);
    std::size_t messages = 0, bytes = 0, rejected = 0, accepted_corrupt = 0, keys = 1;
    std::string prev;
    for (int step = 1; step <= 1500; ++step) {
        for (unsigned i = 0, n = pick(4); i < n; ++i) s.step(pick);
        if (pick(97) == 0) {
            // A key on reset views.
            const std::string k(s.key());
            full.reset();
            admit.reset();
            expect(apply_full(full, k), XErrc::ok, "key (full)", step);
            expect(apply_admit(admit, k), XErrc::ok, "key (admit)", step);
            ++keys;
        } else {
            const std::string m(s.delta());
            ++messages;
            bytes += m.size();
            if (pick(3) == 0) {
                const std::string bad = corrupt(m, rng, prev);
                Replica before(full);
                const xo::XStatus r = apply_full(full, bad);
                if (!r) {
                    ++rejected;
                    if (!same_state(full, before)) fail("a rejected message changed the full client", step);
                } else {
                    // Accepted (bytes that still check): admit gives the same, and the buffer verifies.
                    ++accepted_corrupt;
                    Replica twin(before);
                    expect(apply_admit(twin, bad), XErrc::ok, "admit of a message full accepts", step);
                    if (!same_state(full, twin)) fail("admit and full differ", step);
                    if (!full.verifies()) fail("an accepted corrupt message left a buffer that does not verify", step);
                    // Back to the server's state.
                    full.reset();
                    expect(apply_full(full, s.key()), XErrc::ok, "key after an accepted corrupt message", step);
                    admit.reset();
                    expect(apply_admit(admit, s.msg.view()), XErrc::ok, "key (admit)", step);
                    ++keys;
                    prev = m;
                    continue;
                }
            }
            expect(apply_full(full, m), XErrc::ok, "delta (full)", step);
            expect(apply_admit(admit, m), XErrc::ok, "delta (admit)", step);
            prev = m;
        }
        if (!s.matches(full)) fail("full client differs from the server", step);
        if (!s.matches(admit)) fail("admit client differs from the server", step);
        if (step % 100 == 0 && (!full.verifies() || !admit.verifies())) fail("a client buffer does not verify", step);
    }
    if (!full.verifies() || !admit.verifies()) fail("a client buffer does not verify at the end", -1);
    std::printf("test_shared_delta_sync: %zu deltas (%zu bytes, %.1f per message), %zu keys; corrupt: %zu rejected, %zu accepted\n",
                messages, bytes, messages ? double(bytes) / double(messages) : 0.0, keys, rejected, accepted_corrupt);
    return 0;
}

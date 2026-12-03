// The shared-delta publisher (xbuffer_shared_publisher.hpp): a server with
// the three kinds of tables (units in an XSyncDirtyTable with their images in
// a buffer, mobs in a ring XSyncImageTable, cells in a dense fixed one) and
// connections whose views move, compared with its clients after every
// message.
//
// - World: a few hundred units changing member by member (dirty bits), mobs
//   born with growing ids and dying (the ring reuses and doubles), cells.
// - Every tick each connection gets one message: leaves, changes, enters
//   from its view; sometimes it is skipped (a disconnect: release, then a key
//   message next tick) or reconnects. Each message is applied by two clients
//   of the connection, XCheck::full and XCheck::admit, whose views must equal
//   the world (units, mobs and cells by the slots the server gave).
// - Two connection shapes: the hot stacks large enough, and stacks of two
//   with more than 256 units held (slots past a byte, every give and take
//   through the cold spill lists).
// - Pinned: the slot order (the last slot freed is taken first, never in the
//   message that freed it), a body written once per tick for all holders,
//   key bodies shared by the connections entering in one tick, the ring
//   reusing a dead mob's place and doubling for a live one, entry sizes.
// With XBUFFER_SYNC_CHECKS (on without NDEBUG) contract 2 is verified every
// tick. Built with XBUFFER_FORCE_FULL_CHECK=0 so admit is the real admit
// path. No exception of its own: also built as test_shared_delta_publisher_noexc.
#define XBUFFER_FORCE_FULL_CHECK 0
#include "xbuffer_receiver.hpp"
#include "xbuffer_shared_publisher.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <random>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace pt {
namespace xo = xbuffer;
struct Pos { std::int32_t x{}; std::int32_t y{}; };
struct Root { std::int64_t tick{}; std::uint32_t seq{}; };
struct Unit {
    std::uint32_t id{};
    std::int32_t hp{};
    bool alive{};
    Pos pos;
    xo::XString name;
    xo::XVector<std::uint16_t> buffs;
    std::uint8_t level{};
};
struct Mob { std::int32_t id{}; std::int32_t x{}; std::int32_t y{}; std::int64_t t{}; };
struct Cell { std::int32_t terrain{}; std::int64_t owner{}; };
struct Units { xo::XVector<Unit> units; };
struct View {
    Root root;
    xo::XVector<Unit> units;
    xo::XVector<Mob> mobs;
    xo::XVector<Cell> cells;
};
} // namespace pt
XBUFFER_RECORD(pt::Pos, x, y)
XBUFFER_RECORD(pt::Root, tick, seq)
XBUFFER_RECORD(pt::Unit, id, hp, alive, pos, name, buffs, level)
XBUFFER_RECORD(pt::Mob, id, x, y, t)
XBUFFER_RECORD(pt::Cell, terrain, owner)
XBUFFER_RECORD(pt::Units, units)
XBUFFER_RECORD(pt::View, root, units, mobs, cells)
XBUFFER_REGISTER_SCHEMA_NAME(pt::Units, "test.shared_publisher.units")
XBUFFER_REGISTER_SCHEMA_NAME(pt::View, "test.shared_publisher.view")

namespace {
using namespace pt;
namespace xs = xbuffer::xsync;
enum : unsigned { kRoot = 0, kUnit = 1, kMob = 2, kCell = 3 };
// Unit members by bit (declaration order).
enum : unsigned { bId, bHp, bAlive, bPos, bName, bBuffs, bLevel };
constexpr std::size_t kCells = 24;

[[noreturn]] void fail(const char* what, long step) {
    std::fprintf(stderr, "test_shared_delta_publisher: %s (step %ld)\n", what, step);
    std::exit(1);
}
template <class T> bool same(const T& a, const T& b) { return xs::XRecordBody<T>::same(a, b); }

xo::XUntypedBuffer make_units(std::size_t n) {
    auto b = xo::XUntypedBuffer::create<Units>(1 << 16, xo::XUntypedBuffer::maximum_capacity(std::size_t(1) << 24).with_growth(xo::XGrowPolicy::Automatic));
    b.root<Units>().units.resize(n);
    return b;
}

using UnitTable = xs::XSyncTrackedDirtyTable<kUnit, Unit, 96, 160>;
using MobTable = xs::XSyncImageTable<kMob, Mob, xs::XSyncRing<&Mob::id>, true, 64>;
using CellTable = xs::XSyncImageTable<kCell, Cell, xs::XSyncDense, false>;
static_assert(UnitTable::entry_size == (XBUFFER_SYNC_CHECKS ? 72 : 56));   // the owed mark fills the padding without checks
static_assert(MobTable::entry_size == 64);
static_assert(CellTable::entry_size == 40);

// A client's view: units and mobs at the slots the server gave them, cells
// by id; with Full, which slots it holds.
template <bool Full> struct Target {
    using tables = std::tuple<Root, Unit, Mob, Cell>;
    template <unsigned K> static constexpr bool keyed = K == kUnit || K == kMob;
    xo::XUntypedBuffer* buf;
    std::vector<std::uint8_t> uheld, mheld;
    Root root{};
    View& v() { return buf->root<View>(); }
    template <unsigned K> std::int64_t find(std::uint32_t id) {
        if constexpr (K == kRoot) { if (id) return -1; root = v().root; return 0; }
        else if constexpr (K == kCell) return id < kCells ? std::int64_t(id) : -1;
        else if constexpr (Full) {
            const auto& h = K == kUnit ? uheld : mheld;
            return id < h.size() && h[id] ? std::int64_t(id) : -1;
        } else return id < (K == kUnit ? v().units.size() : v().mobs.size()) ? std::int64_t(id) : -1;
    }
    template <unsigned K> auto& record(std::int64_t h) {
        if constexpr (K == kRoot) return root;
        else if constexpr (K == kUnit) return v().units[std::size_t(h)];
        else if constexpr (K == kMob) return v().mobs[std::size_t(h)];
        else return v().cells[std::size_t(h)];
    }
    template <unsigned K> std::int64_t enter(std::uint32_t id) {
        if constexpr (K == kUnit) { if (id >= v().units.size()) v().units.resize(std::size_t(id) + 1); }
        else { if (id >= v().mobs.size()) v().mobs.resize(std::size_t(id) + 1); }
        if constexpr (Full) {
            auto& h = K == kUnit ? uheld : mheld;
            if (id >= h.size()) h.resize(std::size_t(id) + 1);
            h[id] = 1;
        }
        return std::int64_t(id);
    }
    template <unsigned K> void leave(std::uint32_t id, std::int64_t h) {
        xs::XRecordBody<std::tuple_element_t<K, tables>>::clear(record<K>(h));
        if constexpr (Full) (K == kUnit ? uheld : mheld)[id] = 0;
        else (void)id;
    }
    template <unsigned K> void applied(std::uint32_t, std::int64_t) { if constexpr (K == kRoot) v().root = root; }
};

template <bool Full> struct Client {
    xo::XUntypedBuffer buf = xo::XUntypedBuffer::create<View>(4096, xo::XUntypedBuffer::maximum_capacity(std::size_t(1) << 24).with_growth(xo::XGrowPolicy::Automatic));
    Target<Full> t{&buf};
    xs::XSyncCursor cur;
    Client() { buf.root<View>().cells.resize(kCells); }
    void reset() {   // before a key message: nothing held
        View& v = buf.root<View>();
        v.units.clear(); v.mobs.clear();
        t.uheld.clear(); t.mheld.clear();
    }
};
using FromServer = xbuffer::XReceiver<xbuffer::XLink::from_server>;
FromServer& receiver() {
    static FromServer rx(xbuffer::XUntypedBuffer::maximum_capacity(std::size_t(1) << 24));
    return rx;
}

template <class Conn> struct Server {
    using Msg = xs::XSyncMessage<Conn>;
    struct Link {
        Conn hot{};
        typename Conn::cold_type cold;
        std::map<std::int32_t, std::int32_t> units, mobs;   // what the client holds: unit index / mob id -> slot
        Client<true> full;
        Client<false> admit;
        std::int32_t ua = 0, mx = 0;    // the view: units [ua, ua + uw), mobs with x in [mx, mx + mw)
        bool key = true;                // the next message is a key message
    };
    std::mt19937 rng;
    std::size_t nu;
    std::int32_t uw, mw;
    xo::XUntypedBuffer world, images;
    std::vector<std::uint64_t> dirty;
    std::vector<std::int32_t> changed, changed_cells;
    std::vector<Mob> mobs;              // live, any order; the ref is the index
    std::int32_t next_mob = 0;
    std::vector<Cell> cells = std::vector<Cell>(kCells);
    std::uint32_t tick = 10;
    xs::XSyncPublisher pub;
    UnitTable units;
    MobTable ring;
    CellTable cell;
    std::vector<Link> links;
    xs::XSyncOut out;
    std::vector<std::int32_t> scratch[8];
    long msgs = 0, keys = 0;

    Server(unsigned seed, std::size_t n_units, std::int32_t uwin, std::int32_t mwin, std::size_t n_links)
        : rng(seed), nu(n_units), uw(uwin), mw(mwin), world(make_units(n_units)), images(make_units(n_units)),
          dirty(n_units, 0), links(n_links) {
        for (std::size_t i = 0; i < nu; ++i) wu(std::uint32_t(i)).id = std::uint32_t(i) + 1;
        for (std::size_t i = 0; i < nu; ++i) img(std::uint32_t(i)).id = std::uint32_t(i) + 1;
        units.resize(nu);
        ring.resize(4);   // small: the ring doubles
        cell.resize(kCells);
        for (int i = 0; i < 30; ++i) born();
        for (auto& l : links) { l.ua = pick(std::int32_t(nu)); l.mx = pick(200); }
    }
    std::int32_t pick(std::int32_t n) { return std::int32_t(rng() % std::uint32_t(n)); }
    Unit& wu(std::uint32_t i) { return world.root<Units>().units[i]; }
    Unit& img(std::uint32_t i) { return images.root<Units>().units[i]; }
    void born() { mobs.push_back(Mob{next_mob++, pick(220), pick(50), pick(1000)}); }

    struct UnitSrc {
        Server* s;
        std::uint64_t dirty(std::uint32_t i) const { return s->dirty[i]; }
        Unit& image(std::uint32_t i) const { return s->img(i); }
        void load(std::uint32_t i, Unit& r, std::uint64_t m) const {
            xs::XSyncOut o;
            xs::put_change_op(o, 0, s->wu(i), m);
            xs::XRecordBody<Unit>::apply_change(o.data() + 4, r);
        }
    };
    struct MobSrc {
        Server* s;
        std::uint32_t id(std::uint32_t r) const { return std::uint32_t(s->mobs[r].id); }
        void load(std::uint32_t r, Mob& m) const { m = s->mobs[r]; }
        std::int32_t min_live() const {
            std::int32_t v = std::numeric_limits<std::int32_t>::max();
            for (const Mob& m : s->mobs) v = std::min(v, m.id);
            return v;
        }
    };
    struct CellSrc {
        Server* s;
        void load(std::uint32_t t, Cell& c) const { c = s->cells[t]; }
    };

    void mutate_unit(std::uint32_t i) {
        Unit& u = wu(i);
        std::uint64_t m = 0;
        for (int k = 1 + pick(2); k-- > 0;) {
            switch (pick(6)) {
            case 0: u.hp = pick(1000) - 100; m |= 1u << bHp; break;
            case 1: u.alive = !u.alive; m |= 1u << bAlive; break;
            case 2: u.pos.x += 1; u.pos.y = pick(40); m |= 1u << bPos; break;
            case 3: { std::string s(std::size_t(pick(4) == 0 ? 20 + pick(30) : pick(8)), 'n'); for (auto& c : s) c = char('a' + pick(26)); u.name = std::string_view(s); m |= 1u << bName; break; }
            case 4: u.buffs.resize(std::size_t(pick(5))); for (auto& b : u.buffs) b = std::uint16_t(pick(60000)); m |= 1u << bBuffs; break;
            default: u.level = std::uint8_t(pick(256)); m |= 1u << bLevel; break;
            }
        }
        if (!dirty[i]) changed.push_back(std::int32_t(i));
        dirty[i] |= m;
    }
    void step_world() {
        for (std::int32_t i : changed) dirty[std::size_t(i)] = 0;
        changed.clear();
        changed_cells.clear();
        for (int k = pick(std::int32_t(nu / 8) + 1); k-- > 0;) mutate_unit(std::uint32_t(pick(std::int32_t(nu))));
        for (int k = pick(4); k-- > 0 && !mobs.empty();) {   // deaths (any order: refs move)
            const std::size_t j = std::size_t(pick(std::int32_t(mobs.size())));
            mobs[j] = mobs.back(); mobs.pop_back();
        }
        for (int k = pick(4); k-- > 0;) born();
        if (pick(20) == 0) { next_mob += 40; born(); }   // an id jump
        for (Mob& m : mobs) if (pick(3) == 0) { m.x = std::min(219, std::max(0, m.x + pick(9) - 4)); m.t += 1; }
        for (int k = pick(3); k-- > 0;) {
            const std::int32_t c = pick(std::int32_t(kCells));
            cells[std::size_t(c)].owner += 1; cells[std::size_t(c)].terrain = pick(4);
            if (std::find(changed_cells.begin(), changed_cells.end(), c) == changed_cells.end()) changed_cells.push_back(c);
        }
        for (auto& l : links) {
            l.ua = std::max(0, std::min(std::int32_t(nu) - uw, l.ua + pick(7) - 3));
            l.mx = std::max(0, std::min(220 - mw, l.mx + pick(5) - 2));
        }
    }
    bool in_view(const Link& l, std::int32_t i) const { return i >= l.ua && i < l.ua + uw; }
    bool mob_in_view(const Link& l, const Mob& m) const { return m.x >= l.mx && m.x < l.mx + mw; }

    template <bool Full> void apply(Client<Full>& c, long step) {
        if (xs::is_key(out.view())) c.reset();
        const auto r = Full ? receiver().apply_sync<xbuffer::XCheck::full>(out.view(), c.cur, c.t)
                            : receiver().apply_sync(out.view(), c.cur, c.t);
        if (!r) {
            std::fprintf(stderr, "%s\n", r.error().message.c_str());
            if (std::FILE* f = std::fopen("/out/bad.bin", "wb")) { std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); }
            fail("a client rejected a message", step);
        }
    }
    // The client holds exactly the world in its view, at the server's slots.
    template <bool Full> void check(Link& l, Client<Full>& c, long step) {
        View& v = c.buf.template root<View>();
        if (v.root.tick != std::int64_t(tick)) fail("root", step);
        for (std::size_t t = 0; t < kCells; ++t) if (!same(v.cells[t], cells[t])) fail("a cell differs", step);
        std::size_t held = 0;
        for (const auto& [i, s] : l.units) {
            if (std::size_t(s) >= v.units.size() || !same(v.units[std::size_t(s)], wu(std::uint32_t(i)))) fail("a unit differs", step);
            ++held;
        }
        for (const auto& [id, s] : l.mobs) {
            const auto it = std::find_if(mobs.begin(), mobs.end(), [&](const Mob& m) { return m.id == id; });
            if (it == mobs.end() || std::size_t(s) >= v.mobs.size() || !same(v.mobs[std::size_t(s)], *it)) fail("a mob differs", step);
        }
        if constexpr (Full) {
            std::size_t n = 0;
            for (auto h : c.t.uheld) n += h;
            if (n != held) fail("the client holds other units", step);
            n = 0;
            for (auto h : c.t.mheld) n += h;
            if (n != l.mobs.size()) fail("the client holds other mobs", step);
        }
    }

    void send(Link& l, long step) {
        auto& [uleft_i, uleft_s, uch_i, uch_s, uen, mleft, mch_r, mch_s] = scratch;
        for (auto& v : scratch) v.clear();
        const UnitSrc us{this};
        const MobSrc ms{this};
        if (l.key) {
            for (const auto& [id, slot] : l.units) units.release(pub, l.cold, std::uint32_t(id), std::uint32_t(slot));   // contract 3
            l.units.clear(); l.mobs.clear();
            Msg m(pub, l.hot, l.cold, out, Root{std::int64_t(tick), std::uint32_t(step)}, 0xabc00 + std::uint64_t(&l - links.data()));
            for (std::int32_t i = l.ua; i < l.ua + uw; ++i) uen.push_back(i);
            units.enters(m, us, uen, [&](std::size_t r, std::uint32_t s) { l.units[uen[r]] = std::int32_t(s); });
            for (std::size_t r = 0; r < mobs.size(); ++r) if (mob_in_view(l, mobs[r])) mch_r.push_back(std::int32_t(r));
            ring.enters(m, ms, mch_r, [&](std::size_t r, std::uint32_t s) { l.mobs[mobs[std::size_t(mch_r[r])].id] = std::int32_t(s); });
            mleft.clear();
            for (std::size_t t = 0; t < kCells; ++t) mleft.push_back(std::int32_t(t));
            cell.enters(m, CellSrc{this}, mleft);
            m.finish();
            l.key = false;
            ++keys;
        } else {
            for (auto it = l.units.begin(); it != l.units.end();) {
                if (!in_view(l, it->first)) { uleft_i.push_back(it->first); uleft_s.push_back(it->second); it = l.units.erase(it); }
                else ++it;
            }
            for (auto id : units.published_changes(pub)) {
                const auto it = l.units.find(std::int32_t(id));
                if (it != l.units.end()) { uch_i.push_back(it->first); uch_s.push_back(it->second); }
            }
            for (std::int32_t i = l.ua; i < l.ua + uw; ++i) if (!l.units.count(i)) uen.push_back(i);
            for (auto it = l.mobs.begin(); it != l.mobs.end();) {
                const auto mt = std::find_if(mobs.begin(), mobs.end(), [&](const Mob& x) { return x.id == it->first; });
                if (mt == mobs.end() || !mob_in_view(l, *mt)) { mleft.push_back(it->second); it = l.mobs.erase(it); }
                else { mch_r.push_back(std::int32_t(mt - mobs.begin())); mch_s.push_back(it->second); ++it; }
            }
            std::vector<std::int32_t> men;
            for (std::size_t r = 0; r < mobs.size(); ++r) if (mob_in_view(l, mobs[r]) && !l.mobs.count(mobs[r].id)) men.push_back(std::int32_t(r));
            Msg m(pub, l.hot, l.cold, out, Root{std::int64_t(tick), std::uint32_t(step)});
            units.leaves(m, uleft_i, uleft_s);
            ring.leaves(m, mleft);
            units.changes(m, uch_i, uch_s);
            ring.changes(m, ms, mch_r, mch_s);
            cell.changes(m, CellSrc{this}, changed_cells);
            units.enters(m, us, uen, [&](std::size_t r, std::uint32_t s) { l.units[uen[r]] = std::int32_t(s); });
            ring.enters(m, ms, men, [&](std::size_t r, std::uint32_t s) { l.mobs[mobs[std::size_t(men[r])].id] = std::int32_t(s); });
            m.finish();
            Conn::prefetch(&l.hot + 1);
        }
        ++msgs;
        apply(l.full, step);
        apply(l.admit, step);
        check(l, l.full, step);
        check(l, l.admit, step);
    }

    void run(int ticks) {
        for (int t = 0; t < ticks; ++t) {
            ++tick;
            step_world();
            pub.begin_tick(tick);
            units.publish(pub, changed, UnitSrc{this});
            for (std::int32_t c : changed_cells) cell.prefetch(std::uint32_t(c));
            for (auto& l : links) {
                const long step = long(t) * 1000 + long(&l - links.data());
                if (!l.key && pick(40) == 0) {   // skipped: a disconnect (contract 2), a key message next tick
                    for (const auto& [id, slot] : l.units) units.release(pub, l.cold, std::uint32_t(id), std::uint32_t(slot));
                    l.units.clear(); l.mobs.clear();
                    l.key = true;
                    continue;
                }
                if (pick(60) == 0) l.key = true;   // reconnects now
                send(l, step);
            }
#if XBUFFER_SYNC_CHECKS
            units.verify_delivered(pub);
#endif
            for (std::size_t i = 0; i < nu; ++i) {   // hold counts = the connections holding the unit
                std::int32_t h = 0;
                for (auto& l : links) h += std::int32_t(l.units.count(std::int32_t(i)));
                if (units.holders(std::uint32_t(i)) != h) fail("hold count", t);
            }
        }
    }
};

// The slot order, slots past the hot stack and past a byte, key bodies
// shared between connections, one body per tick.
void pinned() {
    using Conn = xs::XSyncConn<xs::XSyncFreeSlots<kUnit, 2>, xs::XSyncFreeSlots<kMob, 3>>;
    static_assert(sizeof(Conn) == 64 && alignof(Conn) == 64);
    Server<Conn> s(1, 400, 300, 10, 2);
    s.tick = 100;
    s.pub.begin_tick(++s.tick);
    auto& l = s.links[0];
    const typename Server<Conn>::UnitSrc us{&s};
    std::vector<std::int32_t> idx{0, 1, 2, 3, 4}, got;
    auto take = [&](std::size_t, std::uint32_t slot) { got.push_back(std::int32_t(slot)); };
    {
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{}, 7);
        s.units.enters(m, us, idx, take);
        m.finish();
    }
    if (got != std::vector<std::int32_t>{0, 1, 2, 3, 4} || l.hot.version != 1) fail("key slots", 1);
    const std::size_t bodies = s.pub.bodies().size();
    {   // a second connection in the same tick shares the key bodies
        xs::XSyncMessage<Conn> m(s.pub, s.links[1].hot, s.links[1].cold, s.out, Root{}, 8);
        got.clear();
        s.units.enters(m, us, idx, take);
        m.finish();
    }
    if (s.pub.bodies().size() != bodies) fail("key bodies written twice in a tick", 2);
    for (std::int32_t i : idx) if (s.units.holders(std::uint32_t(i)) != 2) fail("holders after two keys", 3);
    s.pub.begin_tick(++s.tick);
    std::vector<std::int32_t> li{1, 3}, ls{1, 3}, e{5, 6};
    {   // leave slots 1 and 3, then two enter: not 1 or 3 (free from the next message on)
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        s.units.leaves(m, li, ls);
        got.clear();
        s.units.enters(m, us, e, take);
        m.finish();
    }
    if (got != std::vector<std::int32_t>{5, 6}) fail("a slot reused in the message that freed it", 4);
    s.pub.begin_tick(++s.tick);
    {   // the last freed first: 3, then 1, then new ones
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        std::vector<std::int32_t> e2{7, 8, 9};
        got.clear();
        s.units.enters(m, us, e2, take);
        m.finish();
    }
    if (got != std::vector<std::int32_t>{3, 1, 7}) fail("slot order", 5);
    // A stack of 2: three slots left in one message, one spills and comes back last.
    s.pub.begin_tick(++s.tick);
    {
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        std::vector<std::int32_t> i3{0, 2, 4}, s3{0, 2, 4};
        s.units.leaves(m, i3, s3);
        m.finish();
    }
    if (l.hot.n[0] != 2 || l.cold.spill[0].size() != 1 || !l.hot.spill[0]) fail("spill", 6);
    s.pub.begin_tick(++s.tick);
    {
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        std::vector<std::int32_t> e3{10, 11, 12, 13};
        got.clear();
        s.units.enters(m, us, e3, take);
        m.finish();
    }
    if (got != std::vector<std::int32_t>{2, 0, 4, 8} || l.hot.spill[0]) fail("spilled slot order", 7);
    // One change body per tick for every holder.
    s.pub.begin_tick(++s.tick);
    s.mutate_unit(5);
    s.units.publish(s.pub, s.changed, us);
    const std::size_t b1 = s.pub.bodies().size();
    {   // connection 0 holds unit 5 at slot 5: the body is copied, not written again
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        std::vector<std::int32_t> ci{5}, cs{5};
        // The deprecated form of earlier releases (it ignores the source) still works.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4996)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
        s.units.changes(m, us, ci, cs);
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif
        m.finish();
        if (s.out.size() <= xs::kSyncHead + 12) fail("no change op for a held unit", 8);
    }
    if (s.pub.bodies().size() != b1) fail("a body written again in its tick", 9);
}

// The ring: a dead mob's place is reused, a live one makes it double.
void ring() {
    using Conn = xs::XSyncConn<xs::XSyncFreeSlots<kUnit, 4>, xs::XSyncFreeSlots<kMob, 4>>;
    Server<Conn> s(2, 8, 4, 220, 1);
    s.mobs.clear();
    s.mobs = {Mob{0, 1, 1, 1}, Mob{1, 2, 2, 2}};
    s.ring.resize(4);
    auto& l = s.links[0];
    const typename Server<Conn>::MobSrc ms{&s};
    std::vector<std::int32_t> got;
    auto take = [&](std::size_t, std::uint32_t slot) { got.push_back(std::int32_t(slot)); };
    s.pub.begin_tick(++s.tick);
    {
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{}, 1);
        std::vector<std::int32_t> r{0, 1};
        s.ring.enters(m, ms, r, take);
        m.finish();
    }
    if (s.ring.capacity() != 4) fail("ring size", 1);
    s.mobs = {Mob{1, 2, 2, 2}, Mob{4, 3, 3, 3}};   // 0 died; 4 wants its place
    s.pub.begin_tick(++s.tick);
    {
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        std::vector<std::int32_t> r{1};
        s.ring.enters(m, ms, r, take);
        m.finish();
    }
    if (s.ring.capacity() != 4) fail("a dead mob's place not reused", 2);
    s.mobs.push_back(Mob{5, 4, 4, 4});   // 1 is alive: 5 makes the ring double
    s.pub.begin_tick(++s.tick);
    {
        xs::XSyncMessage<Conn> m(s.pub, l.hot, l.cold, s.out, Root{});
        std::vector<std::int32_t> r{2};
        s.ring.enters(m, ms, r, take);
        m.finish();
    }
    if (s.ring.capacity() != 8) fail("the ring did not double", 3);
}

// A sharded world can keep IDs with the same low bits and IDs at either
// end of the uint32_t range alive together.
struct SparseWorld {
    std::vector<Mob> mobs;
    std::size_t loads = 0;
    std::uint32_t min_live() const { return 0; }
    std::uint32_t id(std::uint32_t ref) const { return std::uint32_t(mobs[ref].id); }
    void load(std::uint32_t ref, Mob& out) { out = mobs[ref]; ++loads; }
};

void sparse_images() {
    using Conn = xs::XSyncConn<xs::XSyncFreeSlots<kMob, 4>>;
    using Table = xs::XSyncImageTable<kMob, Mob, xs::XSyncSparse, true, 64>;
    struct Link {
        Conn hot{};
        Conn::cold_type cold;
        Client<true> full;
        Client<false> admit;
    };
    Link links[2];
    Table table;
    table.resize(1);
    SparseWorld world{{Mob{0, 10, 11, 12}, Mob{std::numeric_limits<std::int32_t>::min(), 20, 21, 22},
                       Mob{-1, 30, 31, 32}}};
    xs::XSyncPublisher pub;
    xs::XSyncOut out;
    const std::int32_t all[] = {0, 1, 2};
    const std::int32_t mid[] = {1};
    const auto apply = [&](Link& l) {
        if (!receiver().apply_sync<xo::XCheck::full>(out.view(), l.full.cur, l.full.t) ||
            !receiver().apply_sync<xo::XCheck::admit>(out.view(), l.admit.cur, l.admit.t))
            fail("sparse image message rejected", 0);
    };
    const auto check = [&](Link& l) {
        for (const auto i : all) {
            const Mob& now = world.mobs[std::size_t(i)];
            if (!xs::XRecordBody<Mob>::same(now, l.full.t.v().mobs[std::size_t(i)]) ||
                !xs::XRecordBody<Mob>::same(now, l.admit.t.v().mobs[std::size_t(i)]))
                fail("sparse image differs from its replicas", i);
        }
    };

    pub.begin_tick(1);
    table.prefetch(world.id(0));
    for (auto& l : links) {
        xs::XSyncMessage<Conn> m(pub, l.hot, l.cold, out, Root{}, 1);
        table.enters(m, world, all, [&](std::size_t i, std::uint32_t slot) {
            if (i != slot) fail("sparse initial slot", i);
        });
        m.finish();
        apply(l);
        check(l);
    }
    if (table.capacity() != 3 || world.loads != 3) fail("sparse images depend on ID spacing", 1);
    const auto resident_bytes = table.bytes();

    pub.begin_tick(2);
    for (auto& mob : world.mobs) mob.x += 100;
    for (auto& l : links) {
        xs::XSyncMessage<Conn> m(pub, l.hot, l.cold, out, Root{});
        table.changes(m, world, all, all);
        m.finish();
        apply(l);
        check(l);
    }
    if (world.loads != 6) fail("sparse change body was built per recipient", 2);

    // erase as stated for a keyed table: every connection has left the id.
    // The id comes back with a fresh image and the replicas agree.
    for (std::uint32_t i = 0; i < 40; ++i) {
        pub.begin_tick(3 + 2 * i);
        for (auto& l : links) {
            xs::XSyncMessage<Conn> m(pub, l.hot, l.cold, out, Root{});
            table.leaves(m, mid);
            m.finish();
            apply(l);
        }
        const auto retired = world.id(1);
        if (!table.erase(retired) || table.erase(retired)) fail("sparse erase failed", i);

        pub.begin_tick(4 + 2 * i);
        // Reintroduce the same ID once, then cycle through new shard IDs.
        world.mobs[1] = Mob{i == 0 ? std::int32_t(retired) : std::int32_t(i * (1u << 22)), 44 + int(i), 55, 66};
        for (auto& l : links) {
            xs::XSyncMessage<Conn> m(pub, l.hot, l.cold, out, Root{});
            table.enters(m, world, mid, [&](std::size_t, std::uint32_t slot) {
                if (slot != 1) fail("sparse client slot was not reused", i);
            });
            m.finish();
            apply(l);
            check(l);
        }
        if (table.capacity() != 3 || table.bytes() != resident_bytes) fail("sparse churn grew the index", i);
    }
    table.resize(2);
    if (table.capacity() != 2 || table.erase(world.id(1))) fail("sparse resize kept old images", 3);
}

// A fixed table's client: every id it is sent exists (it starts from a
// default record); a key message starts it over.
struct FixedMobs {
    using tables = std::tuple<Root, Unit, Mob, Cell>;
    template <unsigned K> static constexpr bool keyed = false;
    Root root{};
    Unit unit{};
    Cell cell{};
    std::map<std::uint32_t, std::size_t> at;
    std::vector<Mob> mobs;
    template <unsigned K> std::int64_t find(std::uint32_t id) {
        if constexpr (K == kRoot) return id == 0 ? 0 : -1;
        else if constexpr (K == kMob) {
            const auto [it, fresh] = at.try_emplace(id, mobs.size());
            if (fresh) mobs.emplace_back();
            return std::int64_t(it->second);
        } else return -1;
    }
    template <unsigned K> auto& record(std::int64_t h) {
        if constexpr (K == kRoot) return root;
        else if constexpr (K == kUnit) return unit;
        else if constexpr (K == kMob) return mobs[std::size_t(h)];
        else return cell;
    }
    void reset() { at.clear(); mobs.clear(); }
};

// erase as stated for a fixed table: the id is not used again by a stream
// that began before the erase. Every connection starts a new stream, then
// the id comes back (a fixed table takes a new id in a key message) and the
// replicas agree, in that message and in the changes after it.
void sparse_fixed_erase() {
    using Conn = xs::XSyncConn<>;
    using Table = xs::XSyncImageTable<kMob, Mob, xs::XSyncSparse, false>;
    struct Link {
        Conn hot{};
        Conn::cold_type cold;
        FixedMobs full, admit;
        xs::XSyncCursor fcur, acur;
    };
    Link links[2];
    Table table;
    table.resize(2);
    SparseWorld world{{Mob{-1, 10, 11, 12}, Mob{std::int32_t(3u << 28), 20, 21, 22}, Mob{7, 30, 31, 32}}};
    xs::XSyncPublisher pub;
    xs::XSyncOut out;
    std::uint32_t tick = 0;
    std::uint64_t stream = 40;
    const auto send = [&](Link& l, bool key, std::span<const std::int32_t> refs) {
        if (key) {
            l.full.reset();
            l.admit.reset();
            xs::XSyncMessage<Conn> m(pub, l.hot, l.cold, out, Root{}, stream);
            table.enters(m, world, refs);
            m.finish();
        } else {
            xs::XSyncMessage<Conn> m(pub, l.hot, l.cold, out, Root{});
            table.changes(m, world, refs);
            m.finish();
        }
        if (!receiver().apply_sync<xo::XCheck::full>(out.view(), l.fcur, l.full) ||
            !receiver().apply_sync<xo::XCheck::admit>(out.view(), l.acur, l.admit))
            fail("fixed sparse message rejected", int(tick));
    };
    const auto check = [&](Link& l, std::span<const std::int32_t> refs) {
        for (const FixedMobs* t : {&l.full, &l.admit}) {
            if (t->mobs.size() != refs.size()) fail("a fixed replica holds other ids", int(tick));
            for (const auto r : refs) {
                const auto it = t->at.find(world.id(std::uint32_t(r)));
                if (it == t->at.end() || !same(t->mobs[it->second], world.mobs[std::size_t(r)]))
                    fail("a fixed replica differs from the world", int(tick));
            }
        }
    };
    const std::int32_t all[] = {0, 1, 2}, rest[] = {0, 2};
    pub.begin_tick(++tick);
    for (auto& l : links) { send(l, true, all); check(l, all); }
    pub.begin_tick(++tick);
    world.mobs[1].x += 5;
    world.mobs[2].y = 0;
    for (auto& l : links) { send(l, false, all); check(l, all); }
    // The entity of ref 1 is gone: erase it, then every connection starts a new stream.
    const std::uint32_t gone = world.id(1);
    if (!table.erase(gone) || table.erase(gone)) fail("fixed sparse erase", int(tick));
    ++stream;
    pub.begin_tick(++tick);
    for (auto& l : links) { send(l, true, rest); check(l, rest); }
    // The id comes back with other values.
    world.mobs[1] = Mob{std::int32_t(gone), 0, 41, 42};
    ++stream;
    pub.begin_tick(++tick);
    for (auto& l : links) { send(l, true, all); check(l, all); }
    world.mobs[1].t = 9;
    world.mobs[0].x = 3;
    pub.begin_tick(++tick);
    for (auto& l : links) { send(l, false, all); check(l, all); }
}

// Two map subscriptions share the same tile images and keep independent streams.
void published_dirty_bodies() {
    using Conn = xs::XSyncConn<xs::XSyncFreeSlots<kUnit, 8>>;
    using Msg = xs::XSyncMessage<Conn>;
    Server<Conn> s(7, 128, 128, 1, 1);
    auto& link = s.links.front();
    typename Server<Conn>::UnitSrc src{&s};
    std::vector<std::int32_t> ids;
    for (int i = 0; i < 128; ++i) ids.push_back(i);
    xs::XSyncOut out, expected;
    s.pub.begin_tick(1);
    {
        Msg key(s.pub, link.hot, link.cold, s.out, Root{1, 0}, 9);
        s.units.enters(key, src, ids, [](std::size_t i, std::uint32_t slot) {
            if (i != slot) fail("initial dirty-table slot", 1);
        });
        key.finish();
    }
    s.pub.begin_tick(2);
    const Root quiet{2, 0};
    Msg idle(s.pub, link.hot, link.cold, out, quiet);
    const auto root_capacity = out.capacity();
    s.units.changes(idle, ids, ids);
    idle.finish();
    xs::XSyncWriter heartbeat(expected, quiet, 2);
    heartbeat.finish();
    if (out.capacity() != root_capacity || out.view() != expected.view())
        fail("idle dirty view grew its output or emitted a section", 2);

    s.pub.begin_tick(3);
    const Root changed{3, 0};
    const std::int32_t dirty[] = {3, 27, 91};
    for (auto id : dirty) {
        s.wu(id).name = std::string(std::size_t(id) * 20, 'a');
        s.dirty[id] = 1u << bName;
    }
    s.units.publish(s.pub, dirty, src);
    const auto stored = s.pub.bodies().size();
    xs::XSyncWriter ref(expected, changed, 3);
    ref.begin(kUnit, xs::change);
    for (auto id : dirty) ref.change(std::uint32_t(id), s.wu(id), s.dirty[id]);
    ref.end();
    ref.finish();
    for (auto id : dirty) s.wu(id).name = std::string_view("later game state");
    Msg delta(s.pub, link.hot, link.cold, out, changed);
    s.units.changes(delta, ids, ids);
    delta.finish();
    if (out.view() != expected.view() || s.pub.bodies().size() != stored ||
        out.capacity() > 2 * (out.size() + xs::kSyncSlack))
        fail("sparse dirty view did not grow and copy its published bodies correctly", 3);
}

void fixed_subscriptions() {
    using Conn = xs::XSyncConn<>;
    using Msg = xs::XSyncMessage<Conn>;
    static_assert(sizeof(Conn) == sizeof(std::uint32_t));
    static_assert(sizeof(Conn::cold_type) == sizeof(std::uint64_t));
    Conn hot[2]{};
    Conn::cold_type cold[2]{};
    Client<true> full[2];
    Client<false> admit[2];
    struct Tiles {
        Cell cells[2]{{7, 123}, {8, 456}};
        void load(std::uint32_t id, Cell& c) const { c = cells[id]; }
    } tiles;
    const std::int32_t ids[] = {0, 1};
    CellTable table;
    table.resize(2);
    xs::XSyncPublisher pub;
    xs::XSyncOut out;
    const auto apply = [&](unsigned i, Root root, std::uint32_t version, std::uint64_t stream) {
        if (!receiver().apply_sync<xo::XCheck::full>(out.view(), full[i].cur, full[i].t) ||
            !receiver().apply_sync<xo::XCheck::admit>(out.view(), admit[i].cur, admit[i].t))
            fail("fixed-table subscriber rejected a frame", root.tick);
        if (hot[i].version != version || cold[i].stream != stream || cold[i].bytes() != 0 ||
            full[i].cur.version() != version || admit[i].cur.version() != version ||
            full[i].cur.stream() != stream || admit[i].cur.stream() != stream ||
            !same(full[i].t.v().root, root) || !same(admit[i].t.v().root, root))
            fail("fixed-table subscriber lost its root or stream position", root.tick);
        for (auto id : ids) {
            if (!same(tiles.cells[id], full[i].t.v().cells[id]) || !same(tiles.cells[id], admit[i].t.v().cells[id]))
                fail("fixed-table subscriber has stale tiles", root.tick);
        }
    };
    pub.begin_tick(0);
    Root root{0, 1};
    for (unsigned i = 0; i < 2; ++i) {
        Msg key(pub, hot[i], cold[i], out, root, 100 + i);
        table.enters(key, tiles, ids);
        key.finish();
        Conn::prefetch(hot + i + 1);
        apply(i, root, 1, 100 + i);
    }
    pub.begin_tick(1);
    ++root.tick;
    tiles.cells[1].owner = 789;
    for (unsigned i = 0; i < 2; ++i) {
        Msg delta(pub, hot[i], cold[i], out, root);
        table.changes(delta, tiles, ids);
        delta.finish();
        apply(i, root, 2, 100 + i);
    }
    pub.begin_tick(2);
    ++root.tick;
    Msg reconnect(pub, hot[0], cold[0], out, root, 200);
    table.enters(reconnect, tiles, ids);
    reconnect.finish();
    apply(0, root, 1, 200);
    Msg heartbeat(pub, hot[1], cold[1], out, root);
    heartbeat.finish();
    apply(1, root, 3, 101);
}

template <class Index> void fixed_images(std::int32_t id) {
    using Conn = xs::XSyncConn<>;
    xs::XSyncImageTable<kMob, Mob, Index, false> table;
    table.resize(4);
    SparseWorld world{{Mob{id, 10, 20, 30}}};
    xs::XSyncPublisher pub;
    xs::XSyncOut out, expected;
    Conn conn{};
    Conn::cold_type cold;
    const std::int32_t ref[] = {0};
    const Mob before = world.mobs[0];
    pub.begin_tick(1);
    xs::XSyncMessage<Conn> key(pub, conn, cold, out, Root{}, 3);
    table.enters(key, world, ref);
    key.finish();
    xs::XSyncWriter key_reference(expected, Root{}, conn.version, 3);
    key_reference.begin(kMob, xs::enter);
    key_reference.whole(world.id(0), before);
    key_reference.end();
    key_reference.finish();
    if (expected.size() != out.size() || std::memcmp(expected.data(), out.data(), out.size()) != 0)
        fail("fixed image enter has the wrong entity ID", 1);

    pub.begin_tick(2);
    world.mobs[0].x += 17;
    xs::XSyncMessage<Conn> delta(pub, conn, cold, out, Root{});
    table.changes(delta, world, ref);
    delta.finish();
    xs::XSyncWriter delta_reference(expected, Root{}, conn.version);
    delta_reference.begin(kMob, xs::change);
    Mob previous = before;
    delta_reference.diff(world.id(0), world.mobs[0], previous);
    delta_reference.end();
    delta_reference.finish();
    if (expected.size() != out.size() || std::memcmp(expected.data(), out.data(), out.size()) != 0)
        fail("fixed image delta must use the same ID", 2);
}

} // namespace

int main() {
    pinned();
    ring();
    sparse_images();
    sparse_fixed_erase();
    fixed_subscriptions();
    published_dirty_bodies();
    fixed_images<xs::XSyncSparse>(-1);
    fixed_images<xs::XSyncRing<&Mob::id>>(3);
    {   // hot stacks large enough
        using Conn = xs::XSyncConn<xs::XSyncFreeSlots<kUnit, 48>, xs::XSyncFreeSlots<kMob, 64>>;
        static_assert(sizeof(Conn) == 128 && alignof(Conn) == 128);
        Server<Conn> s(20261114, 300, 40, 60, 5);
        s.run(150);
        if (s.ring.capacity() < 8) fail("the ring never doubled", 0);
    }
    {   // stacks of two, more than 256 units held: slots past a byte, spills
        using Conn = xs::XSyncConn<xs::XSyncFreeSlots<kUnit, 2>, xs::XSyncFreeSlots<kMob, 2>>;
        Server<Conn> s(7, 700, 330, 120, 3);
        s.run(60);
    }
    std::puts("test_shared_delta_publisher: ok");
    return 0;
}

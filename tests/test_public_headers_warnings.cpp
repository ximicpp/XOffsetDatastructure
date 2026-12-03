// Warning guard for the public headers. One translation unit includes the
// library and every optional public header, declares a record with a field
// list, a schema pin and a schema family, and calls the common entry points
// (create, edit, save_verified, load, save_delta_into, apply_delta, clone,
// save_compact, the schema handshake, stable_erase_if on a record with an
// XString, the shared publisher with apply_sync, a shared memory publication
// where there is one), and writes, loads, reads
// through proxies and dumps optional and one-of values. tests/CMakeLists.txt
// compiles it with -Wall -Wextra on GCC and Clang and /W3 on MSVC, warnings
// as errors, so a header change that makes every user translation unit warn
// (-Wclass-memaccess, -Wc++26-extensions, -Wnontrivial-memcall,
// -Wstringop-overflow, ...) fails the build instead of reaching users.
// test_storage_headers_warnings.cpp does the same for the C++17 OS layer.
#if defined(_WIN32)
// Match a host that includes the full Windows SDK before the library.
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "../xbuffer.hpp"
#include "../xbuffer_receiver.hpp"
#include "../xbuffer_handshake.hpp"
#include "../xbuffer_fixed_message.hpp"
#include "../xbuffer_fixed_string.hpp"
#include "../xbuffer_delta.hpp"
#include "../xbuffer_shared_delta.hpp"
#include "../xbuffer_shared_publisher.hpp"
#include "../xbuffer_proxy.hpp"
#include "../xbuffer_dump.hpp"
#include "../xbuffer_id_index.hpp"
#include "../xbuffer_schema_names.hpp"
#include "../xbuffer_shm_publish.hpp"
#if XBUFFER_SCHEMA_REFLECTION
#include "../xbuffer_evolution.hpp"
#include "../xbuffer_schema_freeze.hpp"
#endif

using namespace xbuffer;

namespace warn_guard {
struct Item {
    std::uint32_t id;
    std::int32_t count;
    XSpare<8> spare{};
};
// Generation 1 and generation 2 of one root: generation 2 adds `level` in
// the spare bytes of generation 1 (an add-only change).
struct RootV1 {
    std::uint64_t id;
    XString name;
    XVector<Item> items;
    XMap<std::uint32_t, std::int64_t> stats;
    XSpare<16> spare{};
};
struct Root {
    std::uint64_t id;
    XString name;
    XVector<Item> items;
    XMap<std::uint32_t, std::int64_t> stats;
    std::int32_t level;
    XSpare<12> spare{};
};
struct Hit { std::int32_t amount; std::uint16_t source; std::uint16_t crit; };
struct Extras {
    XOptional<std::int32_t> bonus;
    XOptional<XString> title;
    XVariant<Hit, std::int64_t, XVariantSpare<16>> event;
    XVector<XVariant<std::int16_t, float>> marks;
};
// stable_erase_if moves records that are not trivially copyable (an XString
// member) with a raw copy of their inline bytes (XBUFFER_RECORD declares the
// record ordinary).
struct Hero {
    std::uint32_t id;
    XString name;
};
struct Roster {
    XVector<Hero> heroes;
};
// The shared publisher: table 0 is the head, table 1 the units, at slots the
// server gives each connection.
struct Head {
    std::uint64_t tick;
};
struct Unit {
    std::uint32_t id;
    std::int32_t hp;
    XString name;
};
struct View {
    Head head;
    XVector<Unit> units;
};
}  // namespace warn_guard

XBUFFER_RECORD(warn_guard::Hit, amount, source, crit)
XBUFFER_RECORD(warn_guard::Extras, bonus, title, event, marks)
XBUFFER_REGISTER_SCHEMA_NAME(warn_guard::Extras, "warn_guard.Extras")
XBUFFER_RECORD(warn_guard::Item, id, count, spare)
XBUFFER_RECORD(warn_guard::RootV1, id, name, items, stats, spare)
XBUFFER_RECORD(warn_guard::Root, id, name, items, stats, level, spare)
XBUFFER_REGISTER_SCHEMA_NAME(warn_guard::RootV1, "warn_guard.Root")
XBUFFER_REGISTER_SCHEMA_NAME(warn_guard::Root, "warn_guard.Root")
XBUFFER_SCHEMA_FAMILY(warn_guard::Root, warn_guard::RootV1)
XBUFFER_RECORD(warn_guard::Hero, id, name)
XBUFFER_RECORD(warn_guard::Roster, heroes)
XBUFFER_REGISTER_SCHEMA_NAME(warn_guard::Roster, "warn_guard.Roster")
XBUFFER_RECORD(warn_guard::Head, tick)
XBUFFER_RECORD(warn_guard::Unit, id, hp, name)
XBUFFER_RECORD(warn_guard::View, head, units)
XBUFFER_REGISTER_SCHEMA_NAME(warn_guard::View, "warn_guard.View")
XBUFFER_PIN_SCHEMA(warn_guard::Root, "record[s:64,a:8]{@0:u64,@8:xstring[s:12,a:4]{data:rel32,size:u32,capacity:u32}{inline:10},@20:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:16,a:4]{@0:u32,@4:i32,@8:spare[8]}>,@32:xflatmap[s:12,a:4]{data:rel32,size:u32,capacity:u32}<u32,i64>,@44:i32,@48:spare[12]}");

namespace {
int failures = 0;
void need(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

namespace xs = xbuffer::xsync;
enum : unsigned { kHead = 0, kUnit = 1 };
using GuardConn = xs::XSyncConn<xs::XSyncFreeSlots<kUnit, 4>>;
using GuardUnits = xs::XSyncDirtyTable<kUnit, warn_guard::Unit>;

// The server's world as the unit table's source: the world, the images and
// this tick's dirty members (bit i: member i).
struct UnitSource {
    XUntypedBuffer* world;
    XUntypedBuffer* images;
    const std::vector<std::uint64_t>* bits;
    std::uint64_t dirty(std::uint32_t i) const { return (*bits)[i]; }
    warn_guard::Unit& image(std::uint32_t i) const { return images->root<warn_guard::View>().units[i]; }
    void load(std::uint32_t i, warn_guard::Unit& r, std::uint64_t m) const {
        const warn_guard::Unit& u = world->root<warn_guard::View>().units[i];
        if (m & 1) r.id = u.id;
        if (m & 2) r.hp = u.hp;
        if (m & 4) r.name = std::string_view(u.name);
    }
};

// The client's view: the head, and units at the slots the server gave them.
struct UnitTarget {
    using tables = std::tuple<warn_guard::Head, warn_guard::Unit>;
    template <unsigned K> static constexpr bool keyed = K == kUnit;
    XUntypedBuffer* view;
    std::vector<bool> held;
    warn_guard::View& v() { return view->root<warn_guard::View>(); }
    template <unsigned K> std::int64_t find(std::uint32_t id) {
        if constexpr (K == kHead) return id == 0 ? 0 : -1;
        else return id < held.size() && held[id] ? std::int64_t(id) : -1;
    }
    template <unsigned K> auto& record(std::int64_t h) {
        if constexpr (K == kHead) return v().head;
        else return v().units[std::uint32_t(h)];
    }
    template <unsigned K> std::int64_t enter(std::uint32_t slot) {
        if (slot >= v().units.size()) {
            v().units.resize(slot + 1u);
            held.resize(std::size_t(slot) + 1);
        }
        held[slot] = true;
        return std::int64_t(slot);
    }
    template <unsigned K> void leave(std::uint32_t slot, std::int64_t h) {
        xs::XRecordBody<warn_guard::Unit>::clear(v().units[std::uint32_t(h)]);
        held[slot] = false;
    }
};

// A key message enters three units; the next message has a leave (its slot
// goes back to the connection's free slots), changes and an enter.
void shared_publisher() {
    using warn_guard::View;
    const auto cap = XUntypedBuffer::maximum_capacity(1u << 20).with_growth(XGrowPolicy::Automatic);
    auto world = XUntypedBuffer::create<View>(4096, cap);
    auto images = XUntypedBuffer::create<View>(4096, cap);
    std::vector<std::uint64_t> bits;
    const char* names[] = {"scout", "archer", "a knight with a long name", "mage"};
    for (std::uint32_t i = 0; i < 4; ++i) {
        auto& u = world.root<View>().units.emplace_back();
        u.id = 10 + i;
        u.hp = 100;
        u.name = names[i];
        images.root<View>().units.emplace_back();
        bits.push_back(7);
    }
    xs::XSyncPublisher pub;
    GuardUnits units;
    units.resize(4);
    xs::XSyncOut out;
    GuardConn conn{};
    GuardConn::cold_type cold;
    const UnitSource source{&world, &images, &bits};
    auto client = XUntypedBuffer::create<View>(4096, cap);
    UnitTarget target{&client, {}};
    xs::XSyncCursor cursor;
    XReceiver<XLink::from_server> rx(XUntypedBuffer::maximum_capacity(1u << 20));
    std::vector<std::int32_t> slot(4, -1);
    auto publish = [&](std::uint64_t tick) {
        world.root<View>().head.tick = tick;
        pub.begin_tick(std::uint32_t(tick));
        std::vector<std::int32_t> changed;
        for (std::size_t i = 0; i < bits.size(); ++i)
            if (bits[i]) changed.push_back(std::int32_t(i));
        units.publish(pub, changed, source);
        bits.assign(bits.size(), 0);
    };

    publish(1);
    {
        const std::vector<std::int32_t> enter{0, 1, 2};
        xs::XSyncMessage<GuardConn> m(pub, conn, cold, out, world.root<View>().head, 0x5eedu);
        units.enters(m, source, enter, [&](std::size_t r, std::uint32_t s) { slot[std::size_t(enter[r])] = std::int32_t(s); });
        m.finish();
    }
    need(static_cast<bool>(rx.apply_sync(out.view(), cursor, target)), "key message");

    world.root<View>().units[1].hp = 90;
    bits[1] = 2;
    publish(2);
    {
        const std::vector<std::int32_t> gone{0}, gone_slot{slot[0]};
        const std::vector<std::int32_t> stay{1, 2}, stay_slot{slot[1], slot[2]}, enter{3};
        xs::XSyncMessage<GuardConn> m(pub, conn, cold, out, world.root<View>().head);
        units.leaves(m, gone, gone_slot);
        units.changes(m, stay, stay_slot);
        units.enters(m, source, enter, [&](std::size_t r, std::uint32_t s) { slot[std::size_t(enter[r])] = std::int32_t(s); });
        m.finish();
    }
    need(static_cast<bool>(rx.apply_sync(out.view(), cursor, target)), "delta message");
    const View& w = world.root<View>();
    View& v = target.v();
    need(v.head.tick == 2, "client head");
    for (std::uint32_t i = 1; i < 4; ++i)
        need(target.held[std::size_t(slot[i])] &&
                 xs::XRecordBody<warn_guard::Unit>::same(v.units[std::uint32_t(slot[i])], w.units[i]),
             "client units");
    need(!target.held[std::size_t(slot[0])], "the unit that left is gone");
}

#if XBUFFER_SHM_PUBLISH
// A shared memory publication: a lease read and a copy read.
void shm_publication() {
    using warn_guard::Roster;
    const std::string name = "xb_warn_" + std::to_string(static_cast<unsigned long>(::getpid()));
    (void)XShmPublisher<Roster>::remove(name);
    auto pub = XShmPublisher<Roster>::create(name, XShmOptions{3, 4, 1u << 16});
    need(static_cast<bool>(pub), "shared region");
    if (!pub) return;
    auto roster = XBuffer<Roster>::create(4096, XUntypedBuffer::maximum_capacity(1u << 16));
    need(roster.edit([](Roster& r) { r.heroes.emplace_back().name = "a hero in shared memory"; }), "edit");
    auto published = pub->publish(roster);
    need(published && published->published, "publish");
    auto reader = XShmReader<Roster>::open(name);
    need(static_cast<bool>(reader), "reader");
    if (reader) {
        std::size_t n = 0;
        need(static_cast<bool>(reader->read([&](const XView<Roster>& v) { n = v->heroes.size(); })) && n == 1, "lease read");
        auto copy = XBuffer<Roster>::create(4096, XUntypedBuffer::maximum_capacity(1u << 16));
        need(reader->copy_into(copy) && copy.read([](const Roster& r) { return r.heroes.size() == 1; }), "copy read");
    }
    (void)XShmPublisher<Roster>::remove(name);
}
#endif
}  // namespace

int main() {
    using warn_guard::Root;
    const auto cap = XUntypedBuffer::maximum_capacity(1u << 20).with_growth(XGrowPolicy::Automatic);
    auto buffer = XBuffer<Root>::create(4096, cap);
    auto root = buffer.root();
    root.id() = 7;
    root.name() = "warning guard";
    root.stats().insert_or_assign(1u, std::int64_t{2});
    root.level() = 3;
    need(buffer.edit([](Root& r) {
        r.items.emplace_back().id = 1;
        r.items.emplace_back().count = 2;
    }), "edit");

    std::string image;
    buffer.save_verified_into(image);
    need(image == buffer.save_verified(), "save_verified_into and save_verified give the same bytes");
    auto loaded = XBuffer<Root>::load(image, cap);
    need(loaded.read([](const Root& r) { return r.items.size() == 2 && r.level == 3; }), "load");

    XReceiver<XLink::server_peer> peer(XUntypedBuffer::maximum_capacity(1u << 20));
    need(static_cast<bool>(peer.load<Root>(image)), "receiver load");
    XReceiver<XLink::from_client> uplink(XUntypedBuffer::maximum_capacity(1u << 20));
    need(static_cast<bool>(uplink.view<Root>(image)), "receiver view");

    XDeltaBaseline baseline;
    XDeltaCursor cursor;
    std::string delta;
    (void)buffer.save_delta_into(delta, baseline);
    auto replica = XBuffer<Root>::create(4096, cap);
    need(static_cast<bool>(peer.apply_delta(replica, delta, cursor)), "key delta");
    root.level() = 4;
    (void)buffer.save_delta_into(delta, baseline);
    need(static_cast<bool>(peer.apply_delta(replica, delta, cursor)), "small delta");
    need(replica.read([](const Root& r) { return r.level == 4; }), "replica follows");

    auto copy = buffer.clone();
    need(copy.save_verified() == buffer.save_verified(), "clone");
    auto into = XBuffer<Root>::create(4096, cap);
    buffer.clone_into(into);
    need(into.save_verified() == buffer.save_verified(), "clone_into");
    need(static_cast<bool>(XBuffer<Root>::load(buffer.save_compact(), cap).has_root()), "save_compact");

    std::string ack;
    const XSchemaHelloResult hello =
        accept_schema_hello<Root>(make_schema_hello<warn_guard::RootV1>("old client"), ack, "server");
    need(hello.accepted(), "an add-only family member is accepted");
    need(static_cast<bool>(read_schema_ack<warn_guard::RootV1>(ack)), "ack");

    auto roster = XUntypedBuffer::create<warn_guard::Roster>(4096, cap);
    {
        auto& heroes = roster.root<warn_guard::Roster>().heroes;
        for (std::uint32_t i = 0; i < 5; ++i) {
            auto& hero = heroes.emplace_back();
            hero.id = i;
            hero.name = i == 3 ? "a hero whose name is out of line" : "hero";
        }
        need(heroes.stable_erase_if([](const warn_guard::Hero& h) { return h.id % 2 == 0; }) == 3, "stable_erase_if");
        need(heroes.size() == 2 && heroes[0].id == 1 && heroes[1].id == 3 &&
                 std::string_view(heroes[1].name) == "a hero whose name is out of line",
             "stable_erase_if keeps the order and the payloads");
    }

    shared_publisher();
#if XBUFFER_SHM_PUBLISH
    shm_publication();
#endif

    using warn_guard::Extras;
    auto extras = XBuffer<Extras>::create(4096, cap);
    auto x = extras.root();
    x.bonus() = 5;
    x.title().emplace() = "a title longer than an inline string";
    x.event().emplace<warn_guard::Hit>(10, std::uint16_t{2}, std::uint16_t{1});
    need(extras.edit([](Extras& e) {
        e.marks.emplace_back() = 2.5f;
        e.marks.emplace_back().emplace<std::int16_t>(std::int16_t{-3});
    }), "edit optional and one-of values");
    auto extras_back = XBuffer<Extras>::load(extras.save_verified(), cap);
    need(extras_back.read([](const Extras& e) {
        std::int64_t sum = 0;
        for (const auto& m : e.marks) m.visit([&](const auto& v) { sum += static_cast<std::int64_t>(v); });
        return e.bonus.value_or(0) == 5 && e.title && e.event.holds<warn_guard::Hit>() && sum == -1;
    }), "load optional and one-of values");
    need(extras_back.read([](const Extras& e) { return !to_json(e).empty(); }), "dump optional and one-of values");

    if (failures != 0) return 1;
    std::puts("test_public_headers_warnings: passed");
    return 0;
}

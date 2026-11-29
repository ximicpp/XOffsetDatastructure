// XOptional<T> (docs/USER_GUIDE.md section 2.4): an optional value in place,
// { head_[alignof(T)], value_ }, a library aggregate with a library field list,
// so every walk of the library sees an ordinary record. This test pins
//   - the layout facts (size, alignment, no implicit padding, aggregate,
//     trivially copyable and no validation for a plain T, in-place lifetime
//     and SHIFT for a record holding XOptional<XString>);
//   - the two compatibility texts (wire signature, name signature);
//   - the API (emplace, assignment, reset, of, value_or, absent reads T{});
//   - every path over values that hold optionals: full-tier round trip,
//     bounds-tier view, admit, a state byte of 2..255 (accepted, absent), a
//     corrupted bool or container inside the value (rejected), SHIFT insert and
//     erase, delta sync, save_compact, clone, relayout, a fixed message, a
//     shared-delta record body;
//   - the add-only family: an XOptional of a plain type taken from XSpare;
//   - proxies and JSON.
// Records use field lists, so this runs in every build; no try/catch: also
// built as test_xoptional_noexc.
#include "../xoffset_receiver.hpp"
#include "../xoffset_dump.hpp"
#include "../xoffset_fixed_message.hpp"
#include "../xoffset_schema_names.hpp"
#include "../xoffset_shared_delta.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

using namespace XOffsetDatastructure;
namespace xs = XOffsetDatastructure::xsync;

namespace {
int failures = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                            \
        }                                                                          \
    } while (0)
} // namespace

namespace xopt {
struct Stat { std::int32_t hp{}; std::int32_t mp{}; };
struct Unit {
    std::int32_t id{};
    XOptional<std::int32_t> hp;
    XOptional<XString> nick;
    XOptional<Stat> stat;
};
struct World {
    std::uint64_t tick{};
    XOptional<std::int64_t> boss;
    XVector<Unit> units;
    XVector<XOptional<std::int64_t>> xs;
    XOptional<XVector<std::int32_t>> list;
    XOptional<bool> flag;
    XOptional<std::uint8_t> small;
    XOptional<std::array<std::int16_t, 3>> triple;
    std::int32_t tail{};
};
// A fixed message: no arena container, no implicit padding.
struct Tick {
    std::uint32_t id{};
    std::uint32_t seq{};
    XOptional<std::int32_t> hp;
    XOptional<Stat> stat;
};
// Name-signature examples of docs/SCHEMA_EVOLUTION.md section 8.
struct Hp { std::int32_t id{}; XOptional<std::int32_t> hp; };
struct HasStat { XOptional<Stat> stat; };
} // namespace xopt
XOFFSET_RECORD(xopt::Stat, hp, mp)
XOFFSET_RECORD(xopt::Unit, id, hp, nick, stat)
XOFFSET_RECORD(xopt::World, tick, boss, units, xs, list, flag, small, triple, tail)
XOFFSET_RECORD(xopt::Tick, id, seq, hp, stat)
XOFFSET_RECORD(xopt::Hp, id, hp)
XOFFSET_RECORD(xopt::HasStat, stat)
XOFFSET_REGISTER_SCHEMA_NAME(xopt::World, "test.xoptional.World")

// Add-only family: v2 takes XOptional fields of plain types from v1's XSpare
// bytes (all-zero bytes are an absent optional).
namespace xopt::v1 {
struct Hero { std::int32_t id{}; XString name; XSpare<8> spare{}; };
struct Root { std::uint64_t uid{}; XVector<Hero> heroes; std::int32_t level{}; XSpare<16> spare{}; };
} // namespace xopt::v1
namespace xopt::v2 {
struct Hero { std::int32_t id{}; XString name; XOptional<std::int32_t> star; };
struct Root { std::uint64_t uid{}; XVector<Hero> heroes; std::int32_t level{}; XOptional<std::int64_t> vip; };
} // namespace xopt::v2
XOFFSET_RECORD(xopt::v1::Hero, id, name, spare)
XOFFSET_RECORD(xopt::v1::Root, uid, heroes, level, spare)
XOFFSET_RECORD(xopt::v2::Hero, id, name, star)
XOFFSET_RECORD(xopt::v2::Root, uid, heroes, level, vip)
XOFFSET_REGISTER_SCHEMA_NAME(xopt::v1::Root, "test.xoptional.Family")
XOFFSET_REGISTER_SCHEMA_NAME(xopt::v2::Root, "test.xoptional.Family")
XOFFSET_SCHEMA_FAMILY(xopt::v2::Root, xopt::v1::Root)

namespace {
using xopt::Stat;
using xopt::Unit;
using xopt::World;

template <class T>
consteval bool names_are(std::string_view text) {
    return detail::schema_names::name_signature<T>() == text;
}

// ---- compile-time layout facts ---------------------------------------------
template <class T, std::size_t Size, std::size_t Align>
consteval bool layout_is() {
    using O = XOptional<T>;
    return sizeof(O) == Size && alignof(O) == Align && sizeof(O) == alignof(T) + sizeof(T) &&
           std::is_aggregate_v<O> && std::is_standard_layout_v<O> && !has_implicit_padding_v<O> &&
           is_wire_admitted_v<O> && wire_record_layout<O>::ordinary_members &&
           StableEraseOrdinaryMembers<O>::value && detail::is_xoptional_v<O> && detail::is_xoptional_v<const O>;
}
static_assert(layout_is<std::uint8_t, 2, 1>());
static_assert(layout_is<std::int32_t, 8, 4>());
static_assert(layout_is<std::int64_t, 16, 8>());
static_assert(layout_is<double, 16, 8>());
static_assert(layout_is<XString, 16, 4>());
static_assert(layout_is<XVector<std::int64_t>, 16, 4>());
static_assert(layout_is<Stat, 12, 4>());
static_assert(layout_is<std::array<std::int16_t, 3>, 8, 2>());
static_assert(!detail::is_xoptional_v<Stat> && !detail::is_xoptional_v<XSpare<8>>);

// A plain T: trivially copyable, nothing to validate.
static_assert(std::is_trivially_copyable_v<XOptional<std::int32_t>> && std::is_trivially_copyable_v<XOptional<Stat>>);
static_assert(!detail::wire_value_needs_validation_v<XOptional<std::int32_t>>);
static_assert(!detail::wire_value_needs_validation_v<XOptional<Stat>>);
static_assert(!detail::wire_value_needs_validation_v<xopt::Tick>);
// The value is walked whatever the state: a bool or a container inside is checked.
static_assert(detail::wire_value_needs_validation_v<XOptional<bool>>);
static_assert(detail::wire_value_needs_validation_v<XOptional<XString>>);
// In-place lifetime and the SHIFT path for a record that holds an optional string.
static_assert(detail::inplace_lifetime_supported<Unit>() && detail::shift_relocate_supported<Unit>());
static_assert(is_wire_admitted_v<World> && !has_implicit_padding_v<World>);
static_assert(is_fixed_message_v<xopt::Tick>);
static_assert(!is_fixed_message_v<Unit>);   // XString inside

// The state byte: absent is zero, so a value-initialized optional is all zero.
static_assert(static_cast<std::uint8_t>(XOptionalState::absent) == 0 &&
              static_cast<std::uint8_t>(XOptionalState::present) == 1);
static_assert(!XOptional<std::int32_t>{}.has_value() && *XOptional<std::int32_t>{} == 0);
static_assert(XOptional<std::int32_t>::of(5).has_value() && *XOptional<std::int32_t>::of(5) == 5);
static_assert(XOptional<std::int32_t>{}.value_or(9) == 9 && XOptional<std::int32_t>::of(5).value_or(9) == 5);

// ---- compatibility texts (docs/SCHEMA_EVOLUTION.md section 8) --------------
static_assert(std::string_view(wire_abi_signature<XOptional<std::int64_t>>()) == "xoptional[s:16,a:8]<i64>");
static_assert(std::string_view(wire_abi_signature<XOptional<XString>>()) ==
              "xoptional[s:16,a:4]<xstring[s:12,a:4]{data:rel32,size:u32,capacity:u32}{inline:10}>");
static_assert(std::string_view(wire_abi_signature<XOptional<Stat>>()) ==
              "xoptional[s:12,a:4]<record[s:8,a:4]{@0:i32,@4:i32}>");
static_assert(std::string_view(wire_abi_signature<xopt::Hp>()) == "record[s:12,a:4]{@0:i32,@4:xoptional[s:8,a:4]<i32>}");
XOFFSET_PIN_SCHEMA(xopt::Unit,
    "record[s:40,a:4]{@0:i32,@4:xoptional[s:8,a:4]<i32>,"
    "@12:xoptional[s:16,a:4]<xstring[s:12,a:4]{data:rel32,size:u32,capacity:u32}{inline:10}>,"
    "@28:xoptional[s:12,a:4]<record[s:8,a:4]{@0:i32,@4:i32}>}");
// An optional is not the bare value: another layout, another hash.
static_assert(std::string_view(wire_abi_signature<XOptional<std::int32_t>>()) !=
              std::string_view(wire_abi_signature<std::int32_t>()));
static_assert(names_are<xopt::Hp>("{id:0,hp:4?}"));
static_assert(names_are<xopt::HasStat>("{stat:0?{hp:0,mp:4}}"));
static_assert(names_are<Unit>("{id:0,hp:4?,nick:12?,stat:28?{hp:0,mp:4}}"));
static_assert(schema_name_digest_v<xopt::Hp> == detail::fnv1a("{id:0,hp:4?}"));

// ---- the family ------------------------------------------------------------
static_assert(schema_family_successor_v<xopt::v2::Root, xopt::v1::Root>);
static_assert(wire_schema_hash_v<xopt::v2::Root>() == wire_schema_hash_v<xopt::v1::Root>());

XBuffer::MaximumCapacity cap() { return XBuffer::maximum_capacity(1u << 20); }
constexpr std::string_view kLong = "a-rather-long-nickname-on-the-heap";

void api() {
    XOptional<std::int32_t> a;
    CHECK(!a && !a.has_value() && *a == 0 && a.value_or(7) == 7);
    a = 5;
    CHECK(a && *a == 5 && a.value_or(7) == 5);
    a.emplace() = 9;
    CHECK(a && *a == 9);
    CHECK(a.emplace(3) == 3 && *a == 3);
    a.reset();
    CHECK(!a && *a == 0 && a.value_ == 0);
    a.head_[0] = XOptionalState{2};   // every other state value reads absent
    CHECK(!a.has_value());
    XOptional<Stat> s;
    s.emplace().mp = 4;
    CHECK(s && s->hp == 0 && s->mp == 4);
    s = Stat{1, 2};
    CHECK(s->hp == 1 && (*s).mp == 2);
    s.reset();
    CHECK(!s && s->hp == 0 && s->mp == 0);
    // Writing through operator-> does not change the state.
    s->hp = 8;
    CHECK(!s && s.value_.hp == 8);
    auto c = XOptional<Stat>::of(Stat{3, 4});
    XOptional<Stat> d = c;
    CHECK(d && d->hp == 3 && d->mp == 4);
    xopt::Hp h{1, {}};
    CHECK(h.id == 1 && !h.hp);
    xopt::Hp h2{.id = 2, .hp = XOptional<std::int32_t>::of(100)};
    CHECK(h2.hp && *h2.hp == 100);
}

TypedXBuffer<World> world() {
    auto b = TypedXBuffer<World>::create(4096, cap());
    b.edit([](World& v) {
        v.tick = 1;
        v.boss = std::int64_t{42};
        for (int i = 0; i < 6; ++i) {
            Unit& u = v.units.emplace_back();
            u.id = i;
            if (i % 2) u.hp = 100 + i;
            if (i >= 3) u.nick = kLong;
            if (i == 2) u.nick = std::string_view("inline");
            if (i == 4) u.stat.emplace() = Stat{5, 6};
        }
        v.xs.push_back(XOptional<std::int64_t>{});
        v.xs.push_back(XOptional<std::int64_t>::of(7));
        v.list.emplace().push_back(11);
        v.list->push_back(12);
        v.flag = true;
        v.small = std::uint8_t{200};
        v.triple.emplace() = {1, 2, 3};
    });
    return b;
}

bool world_ok(const World& g) {
    return g.tick == 1 && g.boss && *g.boss == 42 && g.units.size() == 6 && !g.units[0].hp &&
           g.units[0].hp.value_ == 0 && *g.units[1].hp == 101 && !g.units[0].nick &&
           g.units[2].nick->view() == "inline" && g.units[3].nick->view() == kLong && !g.units[3].stat &&
           g.units[4].stat && g.units[4].stat->mp == 6 && g.xs.size() == 2 && !g.xs[0] && *g.xs[1] == 7 &&
           g.list && g.list->size() == 2 && (*g.list)[1] == 12 && g.flag && *g.flag && *g.small == 200 &&
           g.triple && (*g.triple)[2] == 3;
}

std::size_t offset_in(const XBuffer& b, const void* field) {
    return static_cast<std::size_t>(static_cast<const char*>(field) - static_cast<const char*>(b.get_address()));
}

void round_trip_and_tiers() {
    auto w = world();
    w.read([](const World& g) { CHECK(world_ok(g)); });
    const std::string wire = w.save_verified();
    auto full = TypedXBuffer<World>::try_load_verified(wire, cap());
    CHECK(full.has_value());
    if (full) CHECK(world_ok(full->plain_root()));
    XReceiver<XLink::from_client> client(cap());
    auto view = client.view<World>(wire);
    CHECK(view.has_value());
    if (view) CHECK(world_ok(view->root()));
    XReceiver<XLink::server_peer> peer(cap());
    auto admitted = peer.load<World>(wire);
    CHECK(admitted.has_value());
    if (admitted) CHECK(world_ok(admitted->root<World>()));

    // A state byte of 2..255 is accepted on every tier and reads absent.
    {
        auto b = world();
        b.plain_root().boss.head_[0] = XOptionalState{0x7f};
        b.plain_root().units[1].hp.head_[0] = XOptionalState{2};
        b.plain_root().list.head_[0] = XOptionalState{255};
        const std::string odd = b.save_verified();
        auto got = TypedXBuffer<World>::try_load_verified(odd, cap());
        CHECK(got.has_value());
        if (got) {
            const World& g = got->plain_root();
            CHECK(!g.boss && *g.boss == 42 && !g.units[1].hp && !g.list && g.list->size() == 2);
        }
        auto v = client.view<World>(odd);
        CHECK(v.has_value());
        if (v) CHECK(!v->root().units[1].hp);
        CHECK(peer.load<World>(odd).has_value());
    }
    // A corrupted bool or container inside the value is rejected as usual,
    // whatever the state.
    {
        auto b = world();
        const std::string good = b.save_verified(XSaveOptions{XWireEmission::dense});
        std::string bad = good;
        bad[offset_in(b, &b.plain_root().flag.value_)] = char(2);
        CHECK(!TypedXBuffer<World>::try_load_verified(bad, cap()).has_value());
        CHECK(!client.view<World>(bad).has_value());
        b.plain_root().flag.reset();   // absent: the bool byte is still checked
        std::string bad2 = b.save_verified(XSaveOptions{XWireEmission::dense});
        bad2[offset_in(b, &b.plain_root().flag.value_)] = char(3);
        CHECK(!TypedXBuffer<World>::try_load_verified(bad2, cap()).has_value());
        std::string bad3 = good;
        const std::size_t size_at = offset_in(b, &b.plain_root().list.value_) + 4;   // size_ of the vector head
        const std::uint32_t huge = 1u << 30;
        std::memcpy(&bad3[size_at], &huge, sizeof huge);
        CHECK(!TypedXBuffer<World>::try_load_verified(bad3, cap()).has_value());
        CHECK(!client.view<World>(bad3).has_value());
    }
}

// SHIFT insert and erase in the middle of a vector of records that hold an
// optional (heap) string, then a save that verifies.
void shift_paths() {
    auto w = world();
    w.edit([](World& v) {
        Unit fresh{};
        fresh.id = 99;
        v.units.insert(v.units.begin() + 1, fresh);
        v.units.erase(v.units.begin() + 3);
    });
    w.read([](const World& v) {
        CHECK(v.units.size() == 6 && v.units[1].id == 99 && !v.units[1].nick && v.units[2].id == 1 &&
              *v.units[2].hp == 101 && v.units[3].id == 3 && v.units[3].nick->view() == kLong &&
              v.units[5].nick->view() == kLong && v.units[4].stat->hp == 5);
    });
    CHECK(TypedXBuffer<World>::try_load_verified(w.save_verified(), cap()).has_value());
}

// A reset() frees a container's block: the compact image shrinks. Delta sync
// carries resets and emplaces; clone and relayout keep the values.
void reset_delta_compact_clone_relayout() {
    auto w = world();
    const std::size_t before = w.save_compact().size();
    XDeltaBaseline base;
    XBuffer held(4096, cap());
    XDeltaCursor cur;
    XReceiver<XLink::from_server> rx(cap());
    std::string delta;
    w.save_delta_into(delta, base);
    CHECK(bool(rx.apply_delta<World>(held, delta, cur)));
    w.edit([](World& v) {
        v.units[3].nick.reset();
        v.units[4].nick.reset();
        v.units[5].nick.reset();
        v.units[0].hp = 5;
        v.boss.reset();
        v.list.reset();
        v.units[2].stat.emplace().hp = 77;
    });
    const std::size_t after = w.save_compact().size();
    CHECK(after < before);
    w.save_delta_into(delta, base);
    CHECK(bool(rx.apply_delta<World>(held, delta, cur)));
    const World& h = held.root<World>();
    CHECK(!h.units[3].nick && h.units[3].nick->size() == 0 && *h.units[0].hp == 5 && !h.boss &&
          h.boss.value_ == 0 && !h.list && h.list->empty() && h.units[2].stat->hp == 77);
    // An emplace after a reset.
    w.edit([](World& v) {
        v.units[3].nick = kLong;
        v.list.emplace().push_back(1);
    });
    w.save_delta_into(delta, base);
    CHECK(bool(rx.apply_delta<World>(held, delta, cur)));
    CHECK(held.root<World>().units[3].nick->view() == kLong && held.root<World>().list->size() == 1);

    auto compact = TypedXBuffer<World>::try_load_verified(w.save_compact(), cap());
    CHECK(compact.has_value());
    if (compact) CHECK(compact->plain_root().units[3].nick->view() == kLong && !compact->plain_root().boss);

    auto copy = w.clone();
    CHECK(copy.plain_root().units[3].nick->view() == kLong && *copy.plain_root().units[0].hp == 5);

    CHECK(w.relayout().has_value());
    w.read([](const World& v) {
        CHECK(v.units[3].nick->view() == kLong && *v.units[0].hp == 5 && !v.boss && v.list->size() == 1 &&
              v.units[2].stat->hp == 77);
    });
    CHECK(TypedXBuffer<World>::try_load_verified(w.save_verified(), cap()).has_value());
}

void fixed_message_and_shared_delta() {
    xopt::Tick t{};
    t.id = 1;
    t.seq = 2;
    t.hp = 30;
    alignas(8) std::byte bytes[64]{};
    CHECK(write_fixed_message<xopt::Tick>(std::span<std::byte>(bytes, sizeof(xopt::Tick)), t) == sizeof t);
    auto v = view_fixed_message<xopt::Tick>(std::span<const std::byte>(bytes, sizeof(xopt::Tick)));
    CHECK(v.record != nullptr);
    if (v.record) CHECK(v.record->hp && *v.record->hp == 30 && !v.record->stat);

    // A shared-delta record body: the optionals are plain members.
    xopt::Tick a{};
    a.id = 5;
    a.hp = 4;
    a.stat = Stat{7, 8};
    char body[128];
    char* end = xs::XRecordBody<xopt::Tick>::put_whole(body, a);
    CHECK(xs::XRecordBody<xopt::Tick>::check_whole(body, end) == end);
    xopt::Tick b{};
    CHECK(xs::XRecordBody<xopt::Tick>::apply_whole(body, b) == end);
    CHECK(std::memcmp(&a, &b, sizeof a) == 0 && b.stat->mp == 8);
    xopt::Tick c{};
    const std::uint64_t mask = xs::XRecordBody<xopt::Tick>::changed(a, c);
    CHECK(mask == 0b1101);   // id, hp, stat
    end = xs::XRecordBody<xopt::Tick>::put_change(body, a, std::uint64_t(1) << 2);
    CHECK(xs::XRecordBody<xopt::Tick>::check_change(body, end) == end);
    CHECK(xs::XRecordBody<xopt::Tick>::apply_change(body, c) == end);
    CHECK(c.hp && *c.hp == 4 && c.id == 0 && !c.stat);
}

void family() {
    auto a = TypedXBuffer<xopt::v1::Root>::create(4096, cap());
    a.edit([](xopt::v1::Root& r) {
        r.uid = 9;
        r.heroes.emplace_back().id = 1;
    });
    auto b2 = TypedXBuffer<xopt::v2::Root>::try_load_verified(a.save_verified(), cap());
    CHECK(b2.has_value());
    if (b2) CHECK(b2->plain_root().uid == 9 && !b2->plain_root().vip && !b2->plain_root().heroes[0].star);
    auto c = TypedXBuffer<xopt::v2::Root>::create(4096, cap());
    c.edit([](xopt::v2::Root& r) {
        r.uid = 8;
        r.vip = std::int64_t{3};
        r.heroes.emplace_back().star = 5;
    });
    const std::string w2 = c.save_verified();
    auto b1 = TypedXBuffer<xopt::v1::Root>::try_load_verified(w2, cap());
    CHECK(b1.has_value());
    if (b1) {
        CHECK(b1->plain_root().uid == 8 && b1->plain_root().heroes.size() == 1);
        // The older version keeps the newer fields' bytes and sends them on.
        auto back = TypedXBuffer<xopt::v2::Root>::try_load_verified(b1->save_verified(), cap());
        CHECK(back.has_value());
        if (back) CHECK(*back->plain_root().vip == 3 && *back->plain_root().heroes[0].star == 5);
    }
}

void proxies_and_json() {
    auto w = world();
    auto root = w.ref<World>();
    auto boss = root.boss();
    CHECK(boss.has_value() && bool(boss) && boss.value().get() == 42);
    auto u0 = root.units()[0];
    CHECK(!u0.hp() && !u0.hp().has_value() && u0.hp().valid() && u0.hp().value().get() == 0);
    u0.hp() = 77;
    CHECK(u0.hp() && u0.hp().value().get() == 77);
    CHECK(u0.hp().set(78) && u0.hp().value() == 78);
    u0.hp().reset();
    CHECK(!u0.hp() && u0.hp().value().get() == 0);
    // value() never changes the state; writes through it do not either.
    CHECK(u0.hp().value().set(5) && !u0.hp() && w.plain_root().units[0].hp.value_ == 5);
    // A string value: the value proxy allocates (the buffer may move).
    const std::string longer(300, 'z');
    CHECK(u0.nick().set(longer) && u0.nick() && u0.nick().value().copy() == longer);
    u0.nick() = "short";
    CHECK(u0.nick().value().copy() == "short");
    u0.stat().emplace().field<&Stat::mp>() = 3;
    CHECK(u0.stat() && u0.stat().value().get().mp == 3);
    CHECK(u0.stat().set(Stat{1, 2}) && u0.stat().value().get().hp == 1);
    u0.stat().emplace(Stat{4, 5});
    CHECK(u0.stat().value().get().mp == 5);
    auto list = root.list();
    CHECK(list && list.value().size() == 2);
    list.reset();
    CHECK(!list && list.value().size() == 0);
    for (int i = 0; i < 2000; ++i) list.emplace().push_back(i);   // grows past the reservation
    CHECK(list && list.value().size() == 1);
    // A moved buffer: the proxies follow it.
    for (int i = 0; i < 64; ++i) root.units().emplace_back().nick() = std::string(200, char('a' + i % 26));
    CHECK(u0.nick().value().copy() == "short" && u0.stat().value().get().hp == 4 && root.units().size() == 70);
    // A proxy that names nothing: absent, and writes record the miss.
    auto gone = root.units()[1000];
    CHECK(!gone.hp().has_value() && !gone.hp() && !gone.hp().valid());
    CHECK(!gone.hp().set(1));
    CHECK(w.error() == XErrc::out_of_range);
    w.clear_error();
    gone.hp().reset();
    CHECK(w.error() == XErrc::out_of_range);
    w.clear_error();
    // A stale proxy (its buffer's content replaced): absent, writes refused.
    u0.hp() = 1;
    auto held = root.units()[0].hp();
    CHECK(held.has_value());
    (void)w.reset();
    CHECK(!held.has_value() && !held.set(3));
    CHECK(w.error() == XErrc::stale);
    w.clear_error();

    auto j = world();
    j.read([](const World& v) {
        const std::string s = to_json(v);
        CHECK(s.find("\"boss\":42") != std::string::npos);
        CHECK(s.find("{\"id\":0,\"hp\":null,\"nick\":null,\"stat\":null}") != std::string::npos);
        CHECK(s.find("\"nick\":\"inline\"") != std::string::npos);
        CHECK(s.find("\"stat\":{\"hp\":5,\"mp\":6}") != std::string::npos);
        CHECK(s.find("\"xs\":[null,7]") != std::string::npos);
        CHECK(s.find("\"list\":[11,12]") != std::string::npos);
        CHECK(s.find("\"flag\":true") != std::string::npos && s.find("\"triple\":[1,2,3]") != std::string::npos);
        CHECK(s.find("head_") == std::string::npos && s.find("value_") == std::string::npos);
    });
}

} // namespace

int main() {
    api();
    round_trip_and_tiers();
    shift_paths();
    reset_delta_compact_clone_relayout();
    fixed_message_and_shared_delta();
    family();
    proxies_and_json();
    if (failures) {
        std::fprintf(stderr, "test_xoptional: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("test_xoptional: ok\n");
    return 0;
}

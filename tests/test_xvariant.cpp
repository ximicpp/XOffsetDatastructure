// XVariant<Ts...> (docs/USER_GUIDE.md section 2.5): one of several plain
// alternatives in place, { bytes_[SIZE] }, the storage first and the index
// byte after it, a library aggregate with a library field list, so every walk
// of the library sees an ordinary record. An alternative is a type every byte
// pattern of which is valid and that owns no block, so no walk needs the
// index. This test pins
//   - the layout facts (storage size, alignment, size, index position,
//     XVariantSpare, trivially copyable, no validation, ordinary);
//   - the two compatibility texts (wire signature, name signature), that the
//     alternative list is in the hash and the alternatives' names in the
//     name digest;
//   - the API (emplace zeroes the unused bytes, holds, get_if, visit, reset,
//     assignment), nesting (XVector<XVariant>, XOptional<XVariant>, an
//     alternative holding an XOptional, an XVariant inside an XVariant);
//   - every path over values that hold variants: full-tier round trip,
//     bounds-tier view, admit, SHIFT insert and erase, delta sync,
//     save_compact, clone, relayout, a fixed message, a shared-delta body;
//   - an index this program does not know: accepted on every tier, opaque,
//     relayed unchanged (the add-only family below appends an alternative);
//   - the add-only family: an alternative appended into room reserved with
//     XVariantSpare, an XVariant taken from XSpare;
//   - proxies and JSON.
// Records use field lists, so this runs in every build; no try/catch: also
// built as test_xvariant_noexc.
#include "../xbuffer_receiver.hpp"
#include "../xbuffer_dump.hpp"
#include "../xbuffer_fixed_message.hpp"
#include "../xbuffer_schema_names.hpp"
#include "../xbuffer_shared_delta.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

using namespace xbuffer;
namespace xs = xbuffer::xsync;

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

namespace xvar {
struct Damage { std::int32_t amount{}; std::int32_t source{}; };
struct Heal { std::int64_t amount{}; };
struct Buff { std::int32_t id{}; std::int32_t x{}; std::int32_t y{}; };
// Damage with a field renamed (same layout).
struct Hit { std::int32_t amount{}; std::int32_t origin{}; };
enum class Mode : std::uint8_t { idle = 0, walk = 1, run = 2 };
// An alternative that holds an XOptional of a plain type.
struct Tagged { Mode mode{}; std::uint8_t level[3]{}; XOptional<std::int32_t> target; };
using Inner = XVariant<std::int16_t, Mode>;
using Event = XVariant<Damage, Heal, Buff>;
struct Unit { std::int32_t id{}; std::int32_t hp{}; Event ev; XString name; std::int32_t tail{}; };
struct World {
    std::uint64_t tick{};
    Event ev;
    XVector<Unit> units;
    XVector<Event> events;
    XOptional<Event> maybe;
    XVariant<Tagged, Inner, Heal> nested;
    std::int32_t tail{};
    std::int32_t tail2{};
};
// A fixed message: no arena container, no implicit padding.
struct Tick { std::uint32_t id{}; std::uint32_t seq{}; Event ev; };
// Name-signature example of docs/SCHEMA_EVOLUTION.md section 8.
struct Pair { std::int64_t seq{}; XVariant<Damage, Heal> ev; };
// The same layout with the alternatives in another order, or a field renamed.
struct Swapped { std::int64_t seq{}; XVariant<Heal, Damage> ev; };
struct Renamed { std::int64_t seq{}; XVariant<Hit, Heal> ev; };
} // namespace xvar
XBUFFER_RECORD(xvar::Damage, amount, source)
XBUFFER_RECORD(xvar::Heal, amount)
XBUFFER_RECORD(xvar::Buff, id, x, y)
XBUFFER_RECORD(xvar::Hit, amount, origin)
XBUFFER_RECORD(xvar::Tagged, mode, level, target)
XBUFFER_RECORD(xvar::Unit, id, hp, ev, name, tail)
XBUFFER_RECORD(xvar::World, tick, ev, units, events, maybe, nested, tail, tail2)
XBUFFER_RECORD(xvar::Tick, id, seq, ev)
XBUFFER_RECORD(xvar::Pair, seq, ev)
XBUFFER_RECORD(xvar::Swapped, seq, ev)
XBUFFER_RECORD(xvar::Renamed, seq, ev)
XBUFFER_REGISTER_SCHEMA_NAME(xvar::World, "test.xvariant.World")
XBUFFER_REGISTER_SCHEMA_NAME(xvar::Pair, "test.xvariant.Pair")
XBUFFER_REGISTER_SCHEMA_NAME(xvar::Swapped, "test.xvariant.Pair")
XBUFFER_REGISTER_SCHEMA_NAME(xvar::Renamed, "test.xvariant.Pair")

// Add-only family: v2 appends Buff into the room v1 reserved with
// XVariantSpare<12, 8>, and takes an XVariant from v1's XSpare bytes (all-zero
// bytes are an empty variant).
namespace xvar::v1 {
using Event = XVariant<Damage, Heal, XVariantSpare<12, 8>>;
struct Root { std::uint64_t uid{}; Event ev; XVector<Event> log; std::int32_t level{}; XSpare<16> spare{}; };
} // namespace xvar::v1
namespace xvar::v2 {
using Event = XVariant<Damage, Heal, Buff>;
struct Root { std::uint64_t uid{}; Event ev; XVector<Event> log; std::int32_t level{}; XVariant<Damage, Heal> extra; };
} // namespace xvar::v2
XBUFFER_RECORD(xvar::v1::Root, uid, ev, log, level, spare)
XBUFFER_RECORD(xvar::v2::Root, uid, ev, log, level, extra)
XBUFFER_REGISTER_SCHEMA_NAME(xvar::v1::Root, "test.xvariant.Family")
XBUFFER_REGISTER_SCHEMA_NAME(xvar::v2::Root, "test.xvariant.Family")
XBUFFER_SCHEMA_FAMILY(xvar::v2::Root, xvar::v1::Root)

namespace {
using xvar::Buff;
using xvar::Damage;
using xvar::Event;
using xvar::Heal;
using xvar::Unit;
using xvar::World;

template <class T>
consteval bool names_are(std::string_view text) {
    return detail::schema_names::name_signature<T>() == text;
}

// ---- compile-time layout facts ---------------------------------------------
template <class V, std::size_t Storage, std::size_t Align, std::size_t Size, std::size_t Count>
consteval bool layout_is() {
    return V::storage_size == Storage && alignof(V) == Align && sizeof(V) == Size &&
           V::alternative_count == Count && sizeof(V) == (Storage + 1 + Align - 1) / Align * Align &&
           std::is_aggregate_v<V> && std::is_standard_layout_v<V> && std::is_trivially_copyable_v<V> &&
           !has_implicit_padding_v<V> && is_wire_admitted_v<V> && !detail::wire_value_needs_validation_v<V> &&
           wire_record_layout<V>::ordinary_members && StableEraseOrdinaryMembers<V>::value &&
           detail::is_xvariant_v<V> && detail::is_xvariant_v<const V>;
}
static_assert(layout_is<Event, 12, 8, 16, 3>());
static_assert(layout_is<XVariant<std::uint8_t>, 1, 1, 2, 1>());
static_assert(layout_is<XVariant<std::uint8_t, std::int16_t>, 2, 2, 4, 2>());
static_assert(layout_is<xvar::Inner, 2, 2, 4, 2>());
static_assert(layout_is<XVariant<std::int32_t, std::array<std::uint8_t, 7>>, 7, 4, 8, 2>());
static_assert(layout_is<XVariant<xvar::Tagged, xvar::Inner, Heal>, 12, 8, 16, 3>());
// Reserves count toward the storage and alignment, not the index.
static_assert(layout_is<xvar::v1::Event, 12, 8, 16, 2>());
static_assert(layout_is<XVariant<std::uint8_t, XVariantSpare<3>>, 3, 2, 4, 1>());
static_assert(layout_is<XVariant<std::uint8_t, XVariantSpare<3, 1>>, 3, 1, 4, 1>());
static_assert(layout_is<XVariant<std::uint16_t, XVariantSpare<8>>, 8, 8, 16, 1>());
static_assert(Event::index_of<Damage> == 1 && Event::index_of<Heal> == 2 && Event::index_of<Buff> == 3 &&
              Event::index_of<std::int32_t> == 0);
static_assert(XVariant<Damage, XVariantSpare<4>, Heal>::index_of<Heal> == 2);
static_assert(!detail::is_xvariant_v<Damage> && !detail::is_xvariant_v<XOptional<Event>>);
static_assert(detail::is_xvariant_spare_v<XVariantSpare<4>> && !detail::is_xvariant_spare_v<XSpare<4>>);
// Records that hold variants: in-place lifetime and SHIFT.
static_assert(detail::inplace_lifetime_supported<Unit>() && detail::shift_relocate_supported<Unit>());
static_assert(is_wire_admitted_v<World> && !has_implicit_padding_v<World>);
static_assert(!detail::wire_value_needs_validation_v<xvar::Tick> && is_fixed_message_v<xvar::Tick>);
static_assert(!detail::wire_value_needs_validation_v<XOptional<Event>>);
// The scope rule.
static_assert(variant_detail::in_scope<Damage> && variant_detail::in_scope<xvar::Tagged> &&
              variant_detail::in_scope<xvar::Inner> && variant_detail::in_scope<XOptional<std::int32_t>>);
static_assert(!variant_detail::in_scope<bool> && !variant_detail::in_scope<XString> &&
              !variant_detail::in_scope<XOptional<bool>> && !variant_detail::in_scope<XVector<std::int32_t>>);
static_assert(!is_wire_admitted_v<XVariant<bool, std::int32_t>>);
static_assert(!is_wire_admitted_v<XVariant<XOptional<bool>, std::int32_t>>);

// A value-initialized variant is all zero and empty.
static_assert(Event{}.empty() && Event{}.index() == 0 && !Event{}.unknown());

// ---- compatibility texts (docs/SCHEMA_EVOLUTION.md section 8) --------------
static_assert(std::string_view(wire_abi_signature<Event>()) ==
              "xvariant[s:16,a:8,n:12]<record[s:8,a:4]{@0:i32,@4:i32}|record[s:8,a:8]{@0:i64}|"
              "record[s:12,a:4]{@0:i32,@4:i32,@8:i32}>");
// Reserves are not listed: they show only through s, a and n.
static_assert(std::string_view(wire_abi_signature<xvar::v1::Event>()) ==
              "xvariant[s:16,a:8,n:12]<record[s:8,a:4]{@0:i32,@4:i32}|record[s:8,a:8]{@0:i64}>");
static_assert(std::string_view(wire_abi_signature<xvar::Inner>()) == "xvariant[s:4,a:2,n:2]<i16|enum<u8char>>");
static_assert(std::string_view(wire_abi_signature<XOptional<xvar::Inner>>()) ==
              "xoptional[s:6,a:2]<xvariant[s:4,a:2,n:2]<i16|enum<u8char>>>");
XBUFFER_PIN_SCHEMA(xvar::Pair,
    "record[s:24,a:8]{@0:i64,@8:xvariant[s:16,a:8,n:8]<record[s:8,a:4]{@0:i32,@4:i32}|record[s:8,a:8]{@0:i64}>}");
static_assert(names_are<xvar::Pair>("{seq:0,ev:8({amount:0,source:4}|{amount:0})}"));
static_assert(names_are<xvar::Unit>("{id:0,hp:4,ev:8({amount:0,source:4}|{amount:0}|{id:0,x:4,y:8}),name:24,tail:36}"));
static_assert(names_are<XVariant<xvar::Tagged, xvar::Inner>>("({mode:0,level:1[],target:4?}|(|))"));
static_assert(schema_name_digest_v<xvar::Pair> == detail::fnv1a("{seq:0,ev:8({amount:0,source:4}|{amount:0})}"));
// The alternative list is in the hash; the alternatives' names in the digest.
static_assert(wire_schema_hash_v<xvar::Pair>() != wire_schema_hash_v<xvar::Swapped>());
static_assert(wire_schema_hash_v<xvar::Pair>() == wire_schema_hash_v<xvar::Renamed>());
static_assert(schema_name_digest_v<xvar::Pair> != schema_name_digest_v<xvar::Renamed>);

// ---- the family ------------------------------------------------------------
static_assert(schema_family_successor_v<xvar::v2::Root, xvar::v1::Root>);
static_assert(wire_schema_hash_v<xvar::v2::Root>() == wire_schema_hash_v<xvar::v1::Root>());

XUntypedBuffer::MaximumCapacity cap() { return XUntypedBuffer::maximum_capacity(1u << 20); }
constexpr std::string_view kLong = "a-rather-long-name-on-the-heap";

bool bytes_zero(const Event& e, std::size_t from, std::size_t to) {
    for (std::size_t i = from; i < to; ++i)
        if (e.bytes_[i] != std::byte{0}) return false;
    return true;
}

struct Count {
    int damage = 0, heal = 0, buff = 0;
    void operator()(const Damage&) { ++damage; }
    void operator()(const Heal&) { ++heal; }
    void operator()(const Buff&) { ++buff; }
};

void api() {
    Event e;
    CHECK(e.empty() && !e.unknown() && !e.holds<Damage>() && !e.get_if<Heal>());
    Buff& b = e.emplace<Buff>(1, 2, 3);
    CHECK(b.y == 3 && e.index() == 3 && e.holds<Buff>() && e.get_if<Buff>() == &b);
    CHECK(std::to_integer<int>(e.bytes_[Event::storage_size]) == 3 && bytes_zero(e, 13, 16));
    // A smaller alternative: the rest of the storage becomes 0.
    e.emplace<Damage>(7, 8);
    CHECK(e.index() == 1 && e.get_if<Damage>()->source == 8 && bytes_zero(e, 8, 12) && bytes_zero(e, 13, 16));
    CHECK(!e.get_if<Buff>() && !e.holds<Heal>());
    // The arguments may name the value held now.
    const Damage* d = e.get_if<Damage>();
    e.emplace<Damage>(d->source, d->amount);
    CHECK(e.get_if<Damage>()->amount == 8 && e.get_if<Damage>()->source == 7);
    e = Heal{-5};
    CHECK(e.holds<Heal>() && e.get_if<Heal>()->amount == -5);
    e = *e.get_if<Heal>();   // self-assignment
    CHECK(e.get_if<Heal>()->amount == -5);
    Count c;
    CHECK(e.visit(c) && c.heal == 1 && c.damage == 0);
    const Event& ce = e;
    CHECK(ce.get_if<Heal>()->amount == -5 && ce.holds<Heal>());
    Count cc;
    CHECK(ce.visit(cc) && cc.heal == 1);
    CHECK(e.visit([](auto& alt) { alt = std::remove_reference_t<decltype(alt)>{}; }) && e.get_if<Heal>()->amount == 0);
    e.reset();
    CHECK(e.empty() && bytes_zero(e, 0, sizeof e) && !e.visit(c) && c.heal == 1);
    // An index this program does not know.
    e.bytes_[Event::storage_size] = std::byte{9};
    CHECK(e.unknown() && !e.empty() && e.index() == 9 && !e.holds<Damage>() && !e.get_if<Buff>() && !e.visit(c));
    // Copies are bytes.
    Event f;
    f.emplace<Buff>(4, 5, 6);
    Event g = f;
    CHECK(std::memcmp(&f, &g, sizeof f) == 0 && g.get_if<Buff>()->x == 5);
    // Nesting: an alternative that holds an XOptional, an XVariant inside one.
    XVariant<xvar::Tagged, xvar::Inner, Heal> n;
    n.emplace<xvar::Tagged>().target = 4;
    CHECK(n.get_if<xvar::Tagged>()->target && *n.get_if<xvar::Tagged>()->target == 4);
    n.emplace<xvar::Inner>().emplace<xvar::Mode>(xvar::Mode::run);
    CHECK(n.get_if<xvar::Inner>()->holds<xvar::Mode>() && *n.get_if<xvar::Inner>()->get_if<xvar::Mode>() == xvar::Mode::run);
    XOptional<Event> o;
    o.emplace().emplace<Damage>(1, 1);
    CHECK(o && o->holds<Damage>());
}

XBuffer<World> world() {
    auto b = XBuffer<World>::create(4096, cap());
    b.edit([](World& v) {
        v.tick = 1;
        v.ev.emplace<Heal>(42);
        for (int i = 0; i < 6; ++i) {
            Unit& u = v.units.emplace_back();
            u.id = i;
            if (i % 3 == 1) u.ev.emplace<Damage>(i, 100 + i);
            if (i % 3 == 2) u.ev.emplace<Buff>(i, i * 2, i * 3);
            if (i >= 3) u.name = kLong;
        }
        v.events.emplace_back();
        v.events.emplace_back().emplace<Buff>(7, 8, 9);
        v.events.push_back(Event{});
        v.events.back() = Heal{11};
        v.maybe.emplace().emplace<Damage>(3, 4);
        v.nested.emplace<xvar::Tagged>(xvar::Tagged{xvar::Mode::walk, {1, 2, 3}, XOptional<std::int32_t>::of(5)});
    });
    return b;
}

bool world_ok(const World& g) {
    return g.tick == 1 && g.ev.get_if<Heal>() && g.ev.get_if<Heal>()->amount == 42 && g.units.size() == 6 &&
           g.units[0].ev.empty() && g.units[1].ev.get_if<Damage>()->source == 101 &&
           g.units[2].ev.get_if<Buff>()->y == 6 && g.units[3].name.view() == kLong && g.units[3].ev.empty() &&
           g.units[4].ev.holds<Damage>() && g.events.size() == 3 && g.events[0].empty() &&
           g.events[1].get_if<Buff>()->y == 9 && g.events[2].get_if<Heal>()->amount == 11 && g.maybe &&
           g.maybe->get_if<Damage>()->source == 4 && g.nested.get_if<xvar::Tagged>()->mode == xvar::Mode::walk &&
           *g.nested.get_if<xvar::Tagged>()->target == 5;
}

std::size_t offset_in(const XUntypedBuffer& b, const void* field) {
    return static_cast<std::size_t>(static_cast<const char*>(field) - static_cast<const char*>(b.get_address()));
}
template <class T> std::size_t offset_in(const XBuffer<T>& b, const void* field) { return offset_in(b.raw(), field); }

void round_trip_and_tiers() {
    auto w = world();
    w.read([](const World& g) { CHECK(world_ok(g)); });
    const std::string wire = w.save_verified();
    auto full = XBuffer<World>::try_load(wire, cap());
    CHECK(full.has_value());
    if (full) CHECK(world_ok(full->plain_root()));
    XReceiver<XLink::from_client> client(cap());
    auto view = client.view<World>(wire);
    CHECK(view.has_value());
    if (view) CHECK(world_ok(view->root()));
    XReceiver<XLink::server_peer> peer(cap());
    auto admitted = peer.load_untyped<World>(wire);
    CHECK(admitted.has_value());
    if (admitted) CHECK(world_ok(admitted->root<World>()));

    // Every byte pattern is a valid variant: an unknown index and nonzero
    // unused storage bytes are accepted on every tier, as opaque bytes.
    {
        auto b = world();
        const std::string good = b.save_verified(XSaveOptions{XWireEmission::dense});
        std::string odd = good;
        const std::size_t at = offset_in(b, &b.plain_root().ev);
        odd[at + Event::storage_size] = char(0xee);
        odd[at + 10] = char(0x55);   // an unused storage byte of Heal
        odd[at + 15] = char(0x66);   // a byte after the index
        auto got = XBuffer<World>::try_load(odd, cap());
        CHECK(got.has_value());
        if (got) {
            const World& g = got->plain_root();
            CHECK(g.ev.unknown() && g.ev.index() == 0xee && !g.ev.get_if<Heal>());
            // Re-sent unchanged.
            CHECK(got->save_verified(XSaveOptions{XWireEmission::dense}) == odd);
        }
        auto v = client.view<World>(odd);
        CHECK(v.has_value());
        if (v) CHECK(v->root().ev.unknown());
        CHECK(peer.load_untyped<World>(odd).has_value());
    }
}

// SHIFT insert and erase in the middle of a vector of records that hold a
// variant and a heap string, then a save that verifies.
void shift_paths() {
    auto w = world();
    w.edit([](World& v) {
        Unit fresh{};
        fresh.id = 99;
        fresh.ev.emplace<Buff>(9, 9, 9);
        v.units.insert(v.units.begin() + 1, fresh);
        v.units.erase(v.units.begin() + 3);
        v.events.insert(v.events.begin(), v.events[1]);
        v.events.erase(v.events.begin() + 2);
    });
    w.read([](const World& v) {
        CHECK(v.units.size() == 6 && v.units[1].id == 99 && v.units[1].ev.get_if<Buff>()->x == 9 &&
              v.units[2].id == 1 && v.units[2].ev.get_if<Damage>()->source == 101 && v.units[3].id == 3 &&
              v.units[3].name.view() == kLong && v.units[4].ev.holds<Damage>() && v.units[5].name.view() == kLong);
        CHECK(v.events.size() == 3 && v.events[0].holds<Buff>() && v.events[1].empty() && v.events[2].holds<Heal>());
    });
    CHECK(XBuffer<World>::try_load(w.save_verified(), cap()).has_value());
}

void delta_compact_clone_relayout() {
    auto w = world();
    XDeltaBaseline base;
    XUntypedBuffer held(4096, cap());
    XDeltaCursor cur;
    XReceiver<XLink::from_server> rx(cap());
    std::string delta;
    w.save_delta_into(delta, base);
    CHECK(bool(rx.apply_delta<World>(held, delta, cur)));
    w.edit([](World& v) {
        v.ev.emplace<Damage>(1, 2);
        v.units[0].ev = Heal{5};
        v.units[1].ev.reset();
        v.events[1].emplace<Damage>(3, 3);
        v.maybe.reset();
        v.nested.emplace<Heal>(77);
    });
    w.save_delta_into(delta, base);
    CHECK(bool(rx.apply_delta<World>(held, delta, cur)));
    {
        const World& h = held.root<World>();
        CHECK(h.ev.get_if<Damage>()->source == 2 && h.units[0].ev.get_if<Heal>()->amount == 5 &&
              h.units[1].ev.empty() && h.events[1].holds<Damage>() && !h.maybe && h.maybe->empty() &&
              h.nested.get_if<Heal>()->amount == 77);
    }
    auto compact = XBuffer<World>::try_load(w.save_compact(), cap());
    CHECK(compact.has_value());
    if (compact) CHECK(compact->plain_root().ev.holds<Damage>() && compact->plain_root().units[3].name.view() == kLong);
    auto copy = w.clone();
    CHECK(copy.plain_root().units[0].ev.get_if<Heal>()->amount == 5 && copy.plain_root().nested.holds<Heal>());
    CHECK(w.relayout().has_value());
    w.read([](const World& v) {
        CHECK(v.ev.holds<Damage>() && v.units[0].ev.holds<Heal>() && v.units[3].name.view() == kLong &&
              v.events[2].get_if<Heal>()->amount == 11);
    });
    CHECK(XBuffer<World>::try_load(w.save_verified(), cap()).has_value());
}

void fixed_message_and_shared_delta() {
    xvar::Tick t{};
    t.id = 1;
    t.seq = 2;
    t.ev.emplace<Buff>(1, 2, 3);
    alignas(8) std::byte bytes[64]{};
    CHECK(write_fixed_message<xvar::Tick>(std::span<std::byte>(bytes, sizeof(xvar::Tick)), t) == sizeof t);
    auto v = view_fixed_message<xvar::Tick>(std::span<const std::byte>(bytes, sizeof(xvar::Tick)));
    CHECK(v.record != nullptr);
    if (v.record) CHECK(v.record->ev.get_if<Buff>() && v.record->ev.get_if<Buff>()->y == 3);
    // An unknown index in a fixed message: accepted, opaque.
    bytes[8 + Event::storage_size] = std::byte{200};
    auto u = view_fixed_message<xvar::Tick>(std::span<const std::byte>(bytes, sizeof(xvar::Tick)));
    CHECK(u.record != nullptr);
    if (u.record) CHECK(u.record->ev.unknown());

    // A shared-delta record body: the variant is one plain member.
    xvar::Tick a{};
    a.id = 5;
    a.ev.emplace<Heal>(4);
    char body[128];
    char* end = xs::XRecordBody<xvar::Tick>::put_whole(body, a);
    CHECK(xs::XRecordBody<xvar::Tick>::check_whole(body, end) == end);
    xvar::Tick b{};
    CHECK(xs::XRecordBody<xvar::Tick>::apply_whole(body, b) == end);
    CHECK(std::memcmp(&a, &b, sizeof a) == 0 && b.ev.get_if<Heal>()->amount == 4);
    xvar::Tick c{};
    const std::uint64_t mask = xs::XRecordBody<xvar::Tick>::changed(a, c);
    CHECK(mask == 0b101);   // id, ev
    end = xs::XRecordBody<xvar::Tick>::put_change(body, a, std::uint64_t(1) << 2);
    CHECK(xs::XRecordBody<xvar::Tick>::check_change(body, end) == end);
    CHECK(xs::XRecordBody<xvar::Tick>::apply_change(body, c) == end);
    CHECK(c.ev.get_if<Heal>() && c.ev.get_if<Heal>()->amount == 4 && c.id == 0);
}

// A newer writer appends an alternative (Buff) into the room the older
// version reserved: the older reader sees an unknown index, keeps the bytes
// and relays them; the newer reader reads the value. And back.
void family() {
    auto c = XBuffer<xvar::v2::Root>::create(4096, cap());
    c.edit([](xvar::v2::Root& r) {
        r.uid = 8;
        r.ev.emplace<Buff>(1, 2, 3);
        r.log.emplace_back().emplace<Damage>(4, 5);
        r.log.emplace_back().emplace<Buff>(6, 7, 8);
        r.extra.emplace<Heal>(9);
    });
    const std::string w2 = c.save_verified();
    auto b1 = XBuffer<xvar::v1::Root>::try_load(w2, cap());
    CHECK(b1.has_value());
    XReceiver<XLink::from_client> client(cap());
    auto view = client.view<xvar::v1::Root>(w2);
    CHECK(view.has_value());
    if (view) CHECK(view->root().ev.unknown() && view->root().ev.index() == 3);
    if (b1) {
        xvar::v1::Root& r = b1->plain_root();
        int seen = 0;
        CHECK(r.uid == 8 && r.ev.unknown() && !r.ev.empty() && !r.ev.holds<Damage>() && !r.ev.get_if<Heal>() &&
              !r.ev.visit([&](const auto&) { ++seen; }) && seen == 0);
        CHECK(r.log.size() == 2 && r.log[0].get_if<Damage>()->source == 5 && r.log[1].unknown());
        // The older version edits other fields and sends the newer bytes on.
        r.level = 3;
        r.log.emplace_back().emplace<Heal>(10);
        auto back = XBuffer<xvar::v2::Root>::try_load(b1->save_verified(), cap());
        CHECK(back.has_value());
        if (back) {
            const xvar::v2::Root& n = back->plain_root();
            CHECK(n.ev.get_if<Buff>() && n.ev.get_if<Buff>()->y == 3 && n.log[1].get_if<Buff>()->y == 8 &&
                  n.log[1].get_if<Buff>()->x == 7 && n.log[2].get_if<Heal>()->amount == 10 && n.level == 3 &&
                  n.extra.get_if<Heal>()->amount == 9);
        }
    }
    // An older writer: the newer reader reads its alternatives, and an empty
    // variant where the older version had spare bytes.
    auto a = XBuffer<xvar::v1::Root>::create(4096, cap());
    a.edit([](xvar::v1::Root& r) {
        r.uid = 9;
        r.ev.emplace<Heal>(1);
        r.log.emplace_back().emplace<Damage>(2, 3);
    });
    auto b2 = XBuffer<xvar::v2::Root>::try_load(a.save_verified(), cap());
    CHECK(b2.has_value());
    if (b2) {
        const xvar::v2::Root& n = b2->plain_root();
        CHECK(n.uid == 9 && n.ev.get_if<Heal>()->amount == 1 && n.log[0].holds<Damage>() && n.extra.empty());
    }
}

void proxies_and_json() {
    auto w = world();
    auto root = w.raw().ref<World>();
    auto ev = root.ev();
    CHECK(ev.index() == 2 && !ev.empty() && ev.holds<Heal>() && !ev.holds<Damage>());
    CHECK(ev.get<Heal>().amount().get() == 42 && ev.get<Heal>().valid());
    CHECK(!ev.get<Damage>().valid() && ev.get<Damage>().amount().get() == 0);
    ev.emplace<Damage>(3, 4).source() = 40;
    CHECK(ev.holds<Damage>() && ev.get<Damage>().source().get() == 40 && w.plain_root().ev.get_if<Damage>()->amount == 3);
    ev.reset();
    CHECK(ev.empty() && ev.index() == 0);
    auto u1 = root.units()[1];
    CHECK(u1.ev().holds<Damage>() && u1.ev().get<Damage>().field<&Damage::source>().get() == 101);
    auto buff = u1.ev().emplace<Buff>();
    buff.x() = 5;
    CHECK(u1.ev().get<Buff>().x().get() == 5);
    // Nesting through proxies.
    auto nested = root.nested();
    CHECK(nested.get<xvar::Tagged>().target().value().get() == 5);
    nested.emplace<xvar::Inner>().emplace<std::int16_t>(std::int16_t{-3});
    CHECK(nested.get<xvar::Inner>().get<std::int16_t>().get() == -3);
    CHECK(root.maybe() && root.maybe().value().holds<Damage>());
    root.maybe().reset();
    CHECK(!root.maybe() && root.maybe().value().empty());
    // A moved buffer: the proxies follow it.
    for (int i = 0; i < 64; ++i) root.units().emplace_back().name() = std::string(200, char('a' + i % 26));
    CHECK(u1.ev().get<Buff>().x().get() == 5 && root.units().size() == 70);
    // A proxy that names nothing: empty, and writes record the miss.
    auto gone = root.units()[1000].ev();
    CHECK(gone.empty() && gone.index() == 0 && !gone.holds<Damage>() && !gone.valid());
    CHECK(!gone.emplace<Damage>(1, 1).valid());
    CHECK(w.error() == XErrc::out_of_range);
    w.clear_error();
    gone.reset();
    CHECK(w.error() == XErrc::out_of_range);
    w.clear_error();
    // A stale proxy (its buffer's content replaced).
    auto held = root.units()[1].ev();
    CHECK(held.holds<Buff>());
    (void)w.reset();
    CHECK(held.empty() && !held.holds<Buff>() && !held.emplace<Heal>(1).valid());
    CHECK(w.error() == XErrc::stale);
    w.clear_error();

    auto j = world();
    j.edit([](World& v) { v.units[5].ev.bytes_[Event::storage_size] = std::byte{7}; });
    j.read([](const World& v) {
        const std::string s = to_json(v);
        CHECK(s.find("\"ev\":{\"index\":2,\"value\":{\"amount\":42}}") != std::string::npos);
        CHECK(s.find("{\"id\":0,\"hp\":0,\"ev\":null,") != std::string::npos);
        CHECK(s.find("\"ev\":{\"index\":3,\"value\":{\"id\":2,\"x\":4,\"y\":6}}") != std::string::npos);
        CHECK(s.find("\"ev\":{\"index\":7}") != std::string::npos);
        CHECK(s.find("\"events\":[null,{\"index\":3,") != std::string::npos);
        CHECK(s.find("\"maybe\":{\"index\":1,\"value\":{\"amount\":3,\"source\":4}}") != std::string::npos);
        CHECK(s.find("\"nested\":{\"index\":1,\"value\":{\"mode\":1,\"level\":[1,2,3],\"target\":5}}") !=
              std::string::npos);
        CHECK(s.find("bytes_") == std::string::npos);
    });
}

} // namespace

int main() {
    api();
    round_trip_and_tiers();
    shift_paths();
    delta_compact_clone_relayout();
    fixed_message_and_shared_delta();
    family();
    proxies_and_json();
    if (failures) {
        std::fprintf(stderr, "test_xvariant: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("test_xvariant: ok\n");
    return 0;
}

// Schema evolution, conversion core (xoffset_evolution.hpp): one case per row
// of the rule table, hooks and `handles`, enum checks, keyed containers,
// optional fields, one-of fields, capacity, the plan text, and that every converted object
// saves to a wire its own version verifies.
#include "../xoffset_evolution.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace XOffsetDatastructure;

namespace {
int failures = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                            \
        }                                                                          \
    } while (0)

template <typename F>
std::string failure_of(F&& f) {
    try {
        f();
    } catch (const XException& e) {
        return e.what();
    }
    return {};
}
} // namespace

// ---- two versions of a small game schema ------------------------------------

namespace v1 {
enum class Rarity : std::uint8_t { common = 0, rare = 1 };
struct Vec3 { float x, y, z; };
struct Item {
    std::int32_t id;
    std::int32_t count;
    Rarity rarity;
    XString label;
};
struct Player {
    XString name;
    std::int32_t level;
    std::int32_t gold;          // becomes int64 in v2 (hook)
    std::int32_t mp;            // reordered in v2
    std::int32_t hp;
    std::int32_t legacy_flags;  // removed in v2
    XString nick;               // renamed to display_name in v2 (hook)
    Vec3 pos;                   // same shape in v2: one block copy
    std::int32_t slots[3];
    XVector<Item> bag;
    XSet<Rarity> seen;
    XMap<Rarity, XString> titles;
    XMap<std::int32_t, Item> stash;
};
} // namespace v1

namespace v2 {
enum class Rarity : std::uint8_t { common = 0, rare = 1, epic = 2 };
struct Vec3 { float x, y, z; };
struct Item {
    std::int32_t id;
    std::int32_t count;
    Rarity rarity;
    XString label;
    std::int32_t durability;    // added
};
struct Player {
    XString name;
    std::int32_t level;
    std::int64_t gold;
    std::int32_t hp;
    std::int32_t mp;
    XString display_name;
    Vec3 pos;
    std::int32_t slots[3];
    XVector<Item> bag;
    XSet<Rarity> seen;
    XMap<Rarity, XString> titles;
    XMap<std::int32_t, Item> stash;
    XVector<std::int32_t> achievements;  // added
};
} // namespace v2

XOFFSET_REGISTER_SCHEMA_NAME(v1::Player, "test.evolution.Player")
XOFFSET_REGISTER_SCHEMA_NAME(v2::Player, "test.evolution.Player")

template <> struct XOffsetDatastructure::xevolve<v1::Player, v2::Player> {
    static constexpr std::string_view handles[] = {"gold", "nick", "display_name"};
    static void upgrade(const v1::Player& from, v2::Player& to, XEvolveContext& ctx) {
        to.gold = ctx.widen<std::int64_t>(from.gold);
        to.display_name.assign(from.nick.view());
        if (const v2::Player* base = ctx.base<v2::Player>())  // keep what v1 cannot carry
            to.achievements = base->achievements;
    }
    static void downgrade(const v2::Player& from, v1::Player& to, XEvolveContext& ctx) {
        to.gold = ctx.checked_narrow<std::int32_t>(from.gold, "gold");
        to.nick.assign(from.display_name.view());
    }
};

// A nested hook: durability defaults to 100 when an old item arrives.
template <> struct XOffsetDatastructure::xevolve<v1::Item, v2::Item> {
    static void upgrade(const v1::Item&, v2::Item& to, XEvolveContext&) { to.durability = 100; }
    static void downgrade(const v2::Item&, v1::Item&, XEvolveContext&) {}
};

static_assert(wire_root_type_id_v<v1::Player>() == wire_root_type_id_v<v2::Player>());
static_assert(wire_schema_hash_v<v1::Player>() != wire_schema_hash_v<v2::Player>());
static_assert(detail::evolve::block_copy<v1::Vec3, v2::Vec3>(), "same shape and names: one memcpy");
static_assert(!detail::evolve::block_copy<v1::Item, v2::Item>());

// Same layout, swapped names: schema_hash cannot tell them apart, the name
// digest can.
namespace swap_a { struct S { std::int32_t hp; std::int32_t mp; }; }
namespace swap_b { struct S { std::int32_t mp; std::int32_t hp; }; }
XOFFSET_REGISTER_SCHEMA_NAME(swap_a::S, "test.evolution.Swap")
XOFFSET_REGISTER_SCHEMA_NAME(swap_b::S, "test.evolution.Swap")
static_assert(wire_schema_hash_v<swap_a::S>() == wire_schema_hash_v<swap_b::S>());
static_assert(schema_name_digest_v<swap_a::S> != schema_name_digest_v<swap_b::S>);
static_assert(!detail::evolve::block_copy<swap_a::S, swap_b::S>());

// Optional fields: the inner record is reordered and extended, the root's
// fields are reordered and one is added. XOptional is an ordinary record of
// the library (head_, value_), so it converts by those names.
namespace opt_a {
struct Stats { std::int32_t hp; std::int32_t mp; };
struct Hero {
    std::int32_t id;
    XOptional<Stats> stats;
    XOptional<XString> title;
    XVector<XOptional<Stats>> history;
};
}
namespace opt_b {
struct Stats { std::int32_t mp; std::int32_t hp; std::int32_t armor; };
struct Hero {
    XOptional<XString> title;
    std::int32_t id;
    XOptional<Stats> stats;
    XVector<XOptional<Stats>> history;
    std::int64_t added;
};
}
XOFFSET_REGISTER_SCHEMA_NAME(opt_a::Hero, "test.evolution.OptionalHero")
XOFFSET_REGISTER_SCHEMA_NAME(opt_b::Hero, "test.evolution.OptionalHero")
static_assert(!detail::evolve::block_copy<XOptional<opt_a::Stats>, XOptional<opt_b::Stats>>());
static_assert(detail::evolve::block_copy<XOptional<opt_a::Stats>, XOptional<opt_a::Stats>>());

// One-of fields: alternatives convert by position. The record alternative is
// reordered and extended, so the storage grows from 8 to 12 bytes and the
// index byte moves from offset 8 to 12; the enum alternative gains an
// enumerator; b appends an alternative to ev and drops one of wide.
namespace var_a {
enum class Mode : std::uint8_t { idle, run };
struct Hit { std::int32_t amount; std::int32_t source; };
using Event = XVariant<Hit, std::int32_t, Mode>;
struct Hero {
    std::int32_t id;
    Event ev;
    XVector<Event> log;
    XOptional<XVariant<std::int16_t, Hit>> last;
    XVariant<std::uint8_t, std::uint16_t, std::uint32_t> wide;
};
}
namespace var_b {
enum class Mode : std::uint8_t { idle, run, jump };
struct Hit { std::int32_t source; std::int32_t amount; std::int32_t crit; };
struct Heal { std::int32_t amount; };
using Event = XVariant<Hit, std::int32_t, Mode, Heal>;
struct Hero {
    Event ev;
    std::int32_t id;
    XVector<Event> log;
    XOptional<XVariant<std::int16_t, Hit>> last;
    XVariant<std::uint8_t, std::uint16_t> wide;
};
}
XOFFSET_REGISTER_SCHEMA_NAME(var_a::Hero, "test.evolution.VariantHero")
XOFFSET_REGISTER_SCHEMA_NAME(var_b::Hero, "test.evolution.VariantHero")
static_assert(var_a::Event::storage_size == 8 && var_b::Event::storage_size == 12);
static_assert(detail::evolve::kind_of<var_a::Event>() == detail::evolve::Kind::variant);
static_assert(detail::evolve::convertible<var_a::Event, var_b::Event>());
static_assert(!detail::evolve::convertible<XVariant<std::int32_t, float>, XVariant<float, std::int32_t>>());
static_assert(detail::evolve::block_copy<var_a::Event, var_a::Event>());
static_assert(!detail::evolve::block_copy<var_a::Event, var_b::Event>());
// A record whose variant holds an enum is never copied as bytes.
struct WithEnum { XVariant<std::int32_t, var_a::Mode> v; };
static_assert(detail::evolve::has_enum<WithEnum>());

// A hook replaces the positional default: here the alternatives are
// reordered and widened, which the default rules cannot convert.
namespace hook_a { struct Box { std::int32_t id; XVariant<std::int32_t, float> v; }; }
namespace hook_b { struct Box { std::int32_t id; XVariant<float, std::int64_t> v; }; }
XOFFSET_REGISTER_SCHEMA_NAME(hook_a::Box, "test.evolution.VariantBox")
XOFFSET_REGISTER_SCHEMA_NAME(hook_b::Box, "test.evolution.VariantBox")
template <> struct XOffsetDatastructure::xevolve<XVariant<std::int32_t, float>, XVariant<float, std::int64_t>> {
    static void upgrade(const XVariant<std::int32_t, float>& from, XVariant<float, std::int64_t>& to,
                        XEvolveContext&) {
        if (const auto* i = from.get_if<std::int32_t>()) to = std::int64_t{*i};
        else if (const auto* f = from.get_if<float>()) to = *f;
    }
};

// String keys longer than an inline string (found by fuzz_schema_evolution:
// a key copied outside every payload could not hold them).
namespace keys_a { struct K { XMap<XString, std::int32_t> by_name; XSet<XString> names; }; }
namespace keys_b { struct K { XSet<XString> names; std::int32_t extra; XMap<XString, std::int32_t> by_name; }; }
XOFFSET_REGISTER_SCHEMA_NAME(keys_a::K, "test.evolution.Keys")
XOFFSET_REGISTER_SCHEMA_NAME(keys_b::K, "test.evolution.Keys")

namespace {

void fill_v1(v1::Player& p) {
    p.name = "susu";
    p.level = 42;
    p.gold = -7;
    p.mp = 11;
    p.hp = 22;
    p.legacy_flags = 0x55;
    p.nick = "a nickname longer than the inline limit";
    p.pos = {1.5f, -2.0f, 3.25f};
    for (int i = 0; i < 3; ++i) p.slots[i] = 10 + i;
    for (int i = 0; i < 20; ++i) {
        auto& it = p.bag.emplace_back();
        it.id = i;
        it.count = i * 3;
        it.rarity = i % 2 ? v1::Rarity::rare : v1::Rarity::common;
        it.label = "item-" + std::to_string(i) + (i % 3 ? "" : " with a long label");
    }
    p.seen.insert(v1::Rarity::common);
    p.seen.insert(v1::Rarity::rare);
    p.titles.try_emplace(v1::Rarity::rare).first->second = "the rare one";
    for (int k : {5, -3, 99}) {
        auto& it = p.stash.try_emplace(k).first->second;
        it.id = k;
        it.count = 1;
        it.rarity = v1::Rarity::rare;
        it.label = "stash";
    }
}

template <typename T>
TypedXBuffer<T> reload(TypedXBuffer<T>& b) {
    // Defense in depth: the converted object saves to a compact wire that its
    // own version verifies.
    return TypedXBuffer<T>::load_verified(b.save_compact());
}

void upgrade_rules() {
    auto src = TypedXBuffer<v1::Player>::create(1 << 14);
    fill_v1(src.plain_root());
    auto wire = src.save_compact();
    auto received = TypedXBuffer<v1::Player>::load_verified(wire);  // the old version, fully verified

    auto up = evolve<v2::Player>(received);
    auto checked = reload(up);
    const v2::Player& p = checked.plain_root();
    CHECK(p.name.view() == "susu");                     // same name, same type
    CHECK(p.level == 42);
    CHECK(p.gold == -7);                                // hook: widened
    CHECK(p.hp == 22 && p.mp == 11);                    // reordered, matched by name
    CHECK(p.display_name.view() == "a nickname longer than the inline limit");  // rename via hook
    CHECK(p.pos.x == 1.5f && p.pos.y == -2.0f && p.pos.z == 3.25f);
    CHECK(p.slots[0] == 10 && p.slots[2] == 12);
    CHECK(p.bag.size() == 20);
    for (int i = 0; i < 20; ++i) {
        const auto& it = p.bag[i];
        CHECK(it.id == i && it.count == i * 3);
        CHECK(it.rarity == (i % 2 ? v2::Rarity::rare : v2::Rarity::common));
        CHECK(it.label.view() == "item-" + std::to_string(i) + (i % 3 ? "" : " with a long label"));
        CHECK(it.durability == 100);                    // added, nested hook
    }
    CHECK(p.seen.size() == 2 && p.seen.contains(v2::Rarity::rare));
    CHECK(p.titles.size() == 1 && p.titles.find(v2::Rarity::rare)->second.view() == "the rare one");
    CHECK(p.stash.size() == 3 && p.stash.find(-3)->second.durability == 100);
    CHECK(p.achievements.empty());                      // added: initial value
    CHECK(checked.save_compact() == up.save_compact());
}

v2::Player& make_v2(TypedXBuffer<v2::Player>& b) {
    auto& p = b.plain_root();
    p.name = "server";
    p.level = 7;
    p.gold = 1234567;
    p.hp = 1;
    p.mp = 2;
    p.display_name = "dn";
    p.slots[1] = 5;
    auto& it = p.bag.emplace_back();
    it.id = 1;
    it.rarity = v2::Rarity::rare;
    it.durability = 3;
    p.seen.insert(v2::Rarity::common);
    p.achievements.push_back(9);
    return p;
}

void downgrade_rules() {
    auto src = TypedXBuffer<v2::Player>::create(1 << 14);
    make_v2(src);
    auto down = evolve<v1::Player>(src);
    auto checked = reload(down);
    const v1::Player& p = checked.plain_root();
    CHECK(p.name.view() == "server" && p.level == 7 && p.gold == 1234567);
    CHECK(p.hp == 1 && p.mp == 2);
    CHECK(p.legacy_flags == 0);                         // removed in v2: initial value
    CHECK(p.nick.view() == "dn");
    CHECK(p.slots[1] == 5);
    CHECK(p.bag.size() == 1 && p.bag[0].rarity == v1::Rarity::rare);
    CHECK(p.seen.size() == 1);

    // checked_narrow: out of range fails the whole conversion, naming the field.
    src.plain_root().gold = std::int64_t(1) << 40;
    auto why = failure_of([&] { (void)evolve<v1::Player>(src); });
    CHECK(why.find("schema evolution") != std::string::npos);
    CHECK(why.find("gold: value out of range") != std::string::npos);
    src.plain_root().gold = 0;

    // Enum value the old version does not have: fails, with the path.
    src.plain_root().bag[0].rarity = v2::Rarity::epic;
    why = failure_of([&] { (void)evolve<v1::Player>(src); });
    CHECK(why.find("bag.rarity") != std::string::npos);
    CHECK(why.find("not an enumerator") != std::string::npos);
    src.plain_root().bag[0].rarity = v2::Rarity::common;

    // Same for a set key and a map key.
    src.plain_root().seen.insert(v2::Rarity::epic);
    why = failure_of([&] { (void)evolve<v1::Player>(src); });
    CHECK(why.find("seen") != std::string::npos);
    src.plain_root().seen.erase(v2::Rarity::epic);
    src.plain_root().titles.try_emplace(v2::Rarity::epic);
    why = failure_of([&] { (void)evolve<v1::Player>(src); });
    CHECK(why.find("titles") != std::string::npos);
    src.plain_root().titles.erase(v2::Rarity::epic);
    CHECK(failure_of([&] { (void)evolve<v1::Player>(src); }).empty());
}

void round_trip_and_base() {
    // Downgrade then upgrade: every field both versions have comes back.
    auto src = TypedXBuffer<v2::Player>::create(1 << 14);
    auto& orig = make_v2(src);
    auto down = evolve<v1::Player>(src);
    auto back = evolve<v2::Player>(down);
    const auto& p = back.plain_root();
    CHECK(p.name.view() == orig.name.view() && p.gold == orig.gold && p.hp == orig.hp);
    CHECK(p.display_name.view() == orig.display_name.view());
    CHECK(p.bag.size() == 1 && p.bag[0].durability == 100);   // v1 cannot carry it
    CHECK(p.achievements.empty());

    // With the server's own object as base, the hook keeps what v1 lost.
    XEvolveOptions o;
    o.with_base(&orig);
    auto merged = evolve<v2::Player>(down, o);
    CHECK(merged.plain_root().achievements.size() == 1 && merged.plain_root().achievements[0] == 9);
}

void identity_is_compact_copy() {
    auto src = TypedXBuffer<v1::Player>::create(1 << 14);
    fill_v1(src.plain_root());
    auto same = evolve<v1::Player>(src);
    CHECK(same.save_compact() == src.save_compact());
}

void capacity_limit() {
    auto src = TypedXBuffer<v1::Player>::create(1 << 16);
    fill_v1(src.plain_root());
    for (int i = 0; i < 400; ++i) src.plain_root().bag.emplace_back().label = std::string(64, 'x');
    XEvolveOptions o;
    o.maximum_capacity = 8192;
    auto why = failure_of([&] { (void)evolve<v2::Player>(src, o); });
    CHECK(why.find("maximum capacity") != std::string::npos);
}

void swapped_fields_by_name() {
    auto a = TypedXBuffer<swap_a::S>::create();
    a.plain_root().hp = 1;
    a.plain_root().mp = 2;
    auto b = evolve<swap_b::S>(a);
    CHECK(b.plain_root().hp == 1 && b.plain_root().mp == 2);
}

void long_string_keys() {
    auto a = TypedXBuffer<keys_a::K>::create(4096, XBuffer::maximum_capacity(1 << 20).with_growth(XGrowPolicy::Automatic));
    const std::string long_key(100, 'k');
    a.plain_root().by_name[long_key] = 7;
    a.plain_root().by_name["s"] = 1;
    a.plain_root().names.emplace((long_key + "!").c_str());
    auto b = evolve<keys_b::K>(a);
    CHECK(b.plain_root().by_name.size() == 2 && b.plain_root().by_name.find(long_key) != b.plain_root().by_name.end());
    CHECK(b.plain_root().by_name.find(long_key)->second == 7);
    CHECK(b.plain_root().names.size() == 1 && b.plain_root().names.begin()->view() == long_key + "!");
    auto back = evolve<keys_a::K>(b);
    CHECK(back.save_compact() == evolve<keys_a::K>(a).save_compact());
}

void optional_fields() {
    auto a = TypedXBuffer<opt_a::Hero>::create(4096, XBuffer::maximum_capacity(1 << 20).with_growth(XGrowPolicy::Automatic));
    const std::string long_title(40, 't');  // a heap block
    {
        auto& h = a.plain_root();
        h.id = 7;
        h.stats = opt_a::Stats{100, 20};
        h.title = long_title;
        h.history.emplace_back();  // absent
        h.history.emplace_back() = opt_a::Stats{1, 2};
    }
    auto b = evolve<opt_b::Hero>(a);
    {
        const auto& r = b.plain_root();
        CHECK(r.id == 7 && r.added == 0);
        CHECK(r.stats && r.stats->hp == 100 && r.stats->mp == 20 && r.stats->armor == 0);
        CHECK(r.title && r.title->view() == long_title);
        CHECK(r.history.size() == 2 && !r.history[0] && r.history[0]->hp == 0);
        CHECK(r.history[1] && r.history[1]->hp == 1 && r.history[1]->mp == 2 && r.history[1]->armor == 0);
    }
    // Back: armor and added are dropped; the same object as an identity copy.
    CHECK(evolve<opt_a::Hero>(b).save_compact() == evolve<opt_a::Hero>(a).save_compact());

    // Absent fields stay absent and read T{}.
    a.plain_root().stats.reset();
    a.plain_root().title.reset();
    auto c = evolve<opt_b::Hero>(a);
    CHECK(!c.plain_root().stats && c.plain_root().stats->hp == 0 && !c.plain_root().title);
    auto saved = TypedXBuffer<opt_b::Hero>::load(c.save_verified());
    CHECK(!saved.plain_root().stats && saved.plain_root().history.size() == 2);

    const std::string plan = evolve_plan<opt_a::Hero, opt_b::Hero>();
    std::fputs(plan.c_str(), stdout);
    CHECK(plan.find("stats: convert") != std::string::npos);
    CHECK(plan.find("armor: init (added)") != std::string::npos);
    CHECK(plan.find("added: init (added)") != std::string::npos);
}

void variant_fields() {
    const auto cap = XBuffer::maximum_capacity(1 << 20).with_growth(XGrowPolicy::Automatic);
    auto a = TypedXBuffer<var_a::Hero>::create(4096, cap);
    {
        auto& h = a.plain_root();
        h.id = 7;
        h.ev = var_a::Hit{100, 3};
        h.log.emplace_back();                          // empty
        h.log.emplace_back() = std::int32_t(-5);
        h.log.emplace_back() = var_a::Mode::run;
        h.log.emplace_back() = var_a::Hit{1, 2};
        h.last.emplace() = var_a::Hit{9, 8};
        h.wide = std::uint16_t(500);
    }
    auto b = evolve<var_b::Hero>(a);
    {
        const auto& r = b.plain_root();
        CHECK(r.id == 7);
        const var_b::Hit* hit = r.ev.get_if<var_b::Hit>();
        CHECK(hit && hit->amount == 100 && hit->source == 3 && hit->crit == 0);
        // The index is at the target's storage size, the old offset is a value byte.
        CHECK(r.ev.index() == 1 && r.ev.bytes_[12] == std::byte{1} && r.ev.bytes_[8] == std::byte{0});
        CHECK(r.log.size() == 4 && r.log[0].empty());
        CHECK(r.log[1].get_if<std::int32_t>() && *r.log[1].get_if<std::int32_t>() == -5);
        CHECK(r.log[2].get_if<var_b::Mode>() && *r.log[2].get_if<var_b::Mode>() == var_b::Mode::run);
        CHECK(r.log[3].get_if<var_b::Hit>() && r.log[3].get_if<var_b::Hit>()->source == 2);
        CHECK(r.last && r.last->get_if<var_b::Hit>() && r.last->get_if<var_b::Hit>()->amount == 9);
        CHECK(r.wide.get_if<std::uint16_t>() && *r.wide.get_if<std::uint16_t>() == 500);
    }
    // The converted object verifies as its own version, and converts back.
    auto saved = TypedXBuffer<var_b::Hero>::load_verified(b.save_verified(), cap);
    CHECK(saved.plain_root().ev.holds<var_b::Hit>());
    CHECK(evolve<var_a::Hero>(b).save_compact() == evolve<var_a::Hero>(a).save_compact());

    // Empty to empty.
    a.plain_root().ev.reset();
    a.plain_root().last.reset();
    auto c = evolve<var_b::Hero>(a);
    CHECK(c.plain_root().ev.empty() && !c.plain_root().last);

    // A source alternative without a counterpart in the target fails.
    a.plain_root().wide = std::uint32_t(70000);
    std::string why = failure_of([&] { (void)evolve<var_b::Hero>(a); });
    CHECK(why.find("wide: XVariant alternative has no counterpart in the target version") != std::string::npos);
    a.plain_root().wide.reset();

    // An index the source does not know (a later version's alternative) fails.
    a.plain_root().ev.bytes_[var_a::Event::storage_size] = std::byte{9};
    CHECK(a.plain_root().ev.unknown());
    why = failure_of([&] { (void)evolve<var_b::Hero>(a); });
    CHECK(why.find("ev: XVariant index unknown to the source version") != std::string::npos);
    a.plain_root().ev.reset();

    // Back: Heal has no counterpart in a, jump is not an enumerator of a's Mode.
    b.plain_root().ev = var_b::Heal{4};
    why = failure_of([&] { (void)evolve<var_a::Hero>(b); });
    CHECK(why.find("ev: XVariant alternative has no counterpart") != std::string::npos);
    b.plain_root().ev = var_b::Mode::jump;
    why = failure_of([&] { (void)evolve<var_a::Hero>(b); });
    CHECK(why.find("ev: enum value is not an enumerator of the target enum") != std::string::npos);

    const std::string plan = evolve_plan<var_a::Hero, var_b::Hero>();
    std::fputs(plan.c_str(), stdout);
    CHECK(plan.find("ev: convert (index checked)") != std::string::npos);
    CHECK(plan.find("crit: init (added)") != std::string::npos);
    CHECK(plan.find("3: enum (checked)") != std::string::npos);
    CHECK(plan.find("wide: convert (index checked)") != std::string::npos);
    CHECK(plan.find("3: fail (no counterpart)") != std::string::npos);

    // A hook converts what the positional default cannot.
    auto h = TypedXBuffer<hook_a::Box>::create(4096, cap);
    h.plain_root().id = 1;
    h.plain_root().v = std::int32_t(-40);
    auto hb = evolve<hook_b::Box>(h);
    CHECK(hb.plain_root().id == 1 && hb.plain_root().v.get_if<std::int64_t>() &&
          *hb.plain_root().v.get_if<std::int64_t>() == -40);
    h.plain_root().v = 2.5f;
    hb = evolve<hook_b::Box>(h);
    CHECK(hb.plain_root().v.get_if<float>() && *hb.plain_root().v.get_if<float>() == 2.5f);
    const std::string hook_plan = evolve_plan<hook_a::Box, hook_b::Box>();
    std::fputs(hook_plan.c_str(), stdout);
    CHECK(hook_plan.find("v: xevolve::upgrade") != std::string::npos);
}

void plan_text() {
    const std::string plan = evolve_plan<v1::Player, v2::Player>();
    std::fputs(plan.c_str(), stdout);
    CHECK(plan.find("gold: hook") != std::string::npos);
    CHECK(plan.find("display_name: hook") != std::string::npos);
    CHECK(plan.find("nick: hook (removed)") != std::string::npos);
    CHECK(plan.find("legacy_flags: drop (removed)") != std::string::npos);
    CHECK(plan.find("achievements: init (added)") != std::string::npos);
    CHECK(plan.find("pos: copy") != std::string::npos);
    CHECK(plan.find("bag: convert") != std::string::npos);
    CHECK(plan.find("durability: init (added)") != std::string::npos);
    CHECK(plan.find("rarity: enum (checked)") != std::string::npos);
    CHECK(plan.find("seen: convert (keys checked)") != std::string::npos);
    CHECK(plan.find("then xevolve::upgrade") != std::string::npos);
    const std::string down = evolve_plan<v2::Player, v1::Player>();
    CHECK(down.find("then xevolve::downgrade") != std::string::npos);
    CHECK(down.find("legacy_flags: init (added)") != std::string::npos);
}

} // namespace

int main() {
    upgrade_rules();
    downgrade_rules();
    round_trip_and_base();
    identity_is_compact_copy();
    capacity_limit();
    swapped_fields_by_name();
    long_string_keys();
    optional_fields();
    variant_fields();
    plan_text();
    if (failures) {
        std::fprintf(stderr, "test_schema_evolution: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("test_schema_evolution: all passed");
    return 0;
}

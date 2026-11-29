// Two releases of a small schema for test_schema_freeze: game1 is release 1,
// game2 release 2 (Item and Rarity unchanged, Player changed).
#ifndef XOFFSET_TEST_SCHEMA_FREEZE_SCHEMAS_HPP
#define XOFFSET_TEST_SCHEMA_FREEZE_SCHEMAS_HPP
#include "xoffset_evolution.hpp"

namespace game1 {
using namespace XOffsetDatastructure;
enum class Rarity : std::uint8_t { common = 0, rare = 1, legendary = 9 };
struct Item { std::int32_t id; Rarity rarity; std::uint8_t flags[3]; XString label; };
struct Player {
    XString name;
    std::int32_t level;
    std::int32_t slots[2][3];
    XVector<Item> items;
    XMap<std::int32_t, XString> notes;
    XSet<Rarity> seen;
};
} // namespace game1

namespace game2 {
using namespace XOffsetDatastructure;
using game1::Rarity;
using game1::Item;
struct Player {
    XString name;
    std::int64_t level;
    std::int32_t slots[2][3];
    XVector<Item> items;
    XMap<std::int32_t, XString> notes;
    XSet<Rarity> seen;
    XVector<std::byte> blob;
};
} // namespace game2

// A schema with optional fields, frozen on its own (optional.lock).
namespace optional1 {
using namespace XOffsetDatastructure;
using game1::Rarity;
struct Stats { std::int32_t hp; std::int32_t mp; };
struct Hero {
    std::int32_t id;
    XOptional<Stats> stats;
    XOptional<XString> title;
    XVector<XOptional<std::int64_t>> marks;
    XOptional<Rarity> rarity;
    XOptional<XVector<std::uint16_t>> list;
};
} // namespace optional1

// A schema with one-of fields and a reserve, frozen on its own (variant.lock).
namespace variant1 {
using namespace XOffsetDatastructure;
using game1::Rarity;
struct Hit { std::int32_t amount; std::int32_t source; };
struct Move { std::int16_t dx; std::int16_t dy; };
struct Hero {
    std::int64_t id;
    XVariant<Hit, Move, std::int64_t, Rarity, XVariantSpare<16, 8>> ev;
    XVector<XVariant<std::uint16_t, Move>> log;
    XOptional<XVariant<std::int32_t, Hit>> last;
    XVariant<XVariant<std::uint8_t, Rarity>, std::array<std::uint16_t, 3>, XVariantSpare<4, 2>> nested;
};
} // namespace variant1

XOFFSET_REGISTER_SCHEMA_NAME(game1::Player, "test.freeze.Player")
XOFFSET_REGISTER_SCHEMA_NAME(game2::Player, "test.freeze.Player")
XOFFSET_REGISTER_SCHEMA_NAME(optional1::Hero, "test.freeze.OptionalHero")
XOFFSET_REGISTER_SCHEMA_NAME(variant1::Hero, "test.freeze.VariantHero")
#endif

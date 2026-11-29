// Game server demo: the schema (shared with examples/game_server) and helpers
// every process uses.
#ifndef GS_GAME_HPP
#define GS_GAME_HPP

#include "game_server/game_schema.hpp"  // examples/game_server: Player, City, Alliance, Command, ConfigTable
#include "gs/protocol.hpp"

#include <cstdint>
#include <string>

namespace gs {

using namespace XOffsetDatastructure;

inline XBuffer::MaximumCapacity grow_to(std::size_t bytes) {
    return XBuffer::maximum_capacity(bytes).with_growth(XGrowPolicy::Automatic);
}

// Redis keys: one value per entity, holding its saved arena bytes.
inline std::string player_key(std::uint64_t id) { return "gs:player:" + std::to_string(id); }
inline std::string city_key(std::uint64_t id) { return "gs:city:" + std::to_string(id); }
inline std::string alliance_key(std::uint64_t id) { return "gs:alliance:" + std::to_string(id); }
// The directory: which logic node owns a player that moved off its home node.
inline std::string route_key(std::uint64_t id) { return "gs:route:" + std::to_string(id); }

inline std::uint32_t home_node(std::uint64_t player_id, std::uint32_t nodes) { return std::uint32_t(player_id % nodes); }
inline std::uint32_t alliance_node(std::uint64_t alliance_id, std::uint32_t nodes) {
    return std::uint32_t(alliance_id % nodes);
}

// What a new player starts with. minimal: 3 heroes and 1 item (264 bytes
// saved). slg: 40 heroes and 200 kinds of items (about 5 KiB), closer to a
// real SLG account, and collect also adds one item.
enum class NewPlayerProfile { minimal, slg };

inline bool parse_profile(const std::string& s, NewPlayerProfile& out) {
    if (s == "minimal") out = NewPlayerProfile::minimal;
    else if (s == "slg") out = NewPlayerProfile::slg;
    else return false;
    return true;
}

constexpr std::uint32_t kSlgHeroes = 40;
constexpr std::uint32_t kSlgItemKinds = 200;
constexpr std::uint32_t kSlgFirstItem = 1000;

inline void add_slg_profile(TypedXBuffer<game::Player>& p) {
    p.edit(
        [](game::Player& v) {
            for (std::uint32_t hero = std::uint32_t(v.heroes.size()) + 1; hero <= kSlgHeroes; ++hero) {
                game::Hero& h = v.heroes.emplace_back();
                h.id = hero;
                h.level = 1;
                h.star = 1;
            }
            for (std::uint32_t i = 0; i < kSlgItemKinds; ++i) v.items.emplace(kSlgFirstItem + i, std::int64_t(i % 7 + 1));
        },
        8192);
}

// collect under the slg profile: one more of an item that rotates with the gold.
inline void collect_item(TypedXBuffer<game::Player>& p) {
    p.edit(
        [](game::Player& v) {
            const std::uint32_t item = kSlgFirstItem + std::uint32_t((v.gold / 100) % kSlgItemKinds);
            v.items[item] += 1;
        },
        64);
}

// The static configuration table, as the offline tool would build it.
inline std::string build_config() {
    auto t = TypedXBuffer<game::ConfigTable>::create(512, grow_to(kConfigLimit));
    t.root().version() = 1;
    t.edit(
        [](game::ConfigTable& c) {
            auto add = [&](game::Building b, std::int32_t max_level, std::int64_t gold) {
                game::BuildingConfig& e = c.buildings.emplace_back();
                e.building = std::uint32_t(b);
                e.max_level = max_level;
                e.gold_per_level = gold;
            };
            add(game::Building::town_hall, 25, 200);
            add(game::Building::farm, kFarmMaxLevel, kFarmGoldPerLevel);
            add(game::Building::barracks, 20, 150);
        },
        256);
    return t.save_compact();
}

}  // namespace gs

#endif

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

// Redis keys: one value per entity, holding its saved arena bytes. Who may
// write them is in the owner records (store.hpp).
inline std::string player_key(std::uint64_t id) { return "gs:player:" + std::to_string(id); }
inline std::string city_key(std::uint64_t id) { return "gs:city:" + std::to_string(id); }
inline std::string alliance_key(std::uint64_t id) { return "gs:alliance:" + std::to_string(id); }
// Where a login goes first; a node that does not hold the player answers
// redirect with the node that does.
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

// PlayerT: game::Player, or game_v1::Player in gs_logic_v1 (the previous
// release of the server).
template <typename PlayerT>
void add_slg_profile(TypedXBuffer<PlayerT>& p) {
    p.edit(
        [](PlayerT& v) {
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
template <typename PlayerT>
void collect_item(TypedXBuffer<PlayerT>& p) {
    p.edit(
        [](PlayerT& v) {
            const std::uint32_t item = kSlgFirstItem + std::uint32_t((v.gold / 100) % kSlgItemKinds);
            v.items[item] += 1;
        },
        64);
}

// The static configuration table, as the offline tool would build it
// (gs_logic --write-config writes one to a file, --config-file reads it).
inline std::string build_config(std::int64_t farm_gold_per_level = kFarmGoldPerLevel, std::uint32_t version = 1) {
    auto t = TypedXBuffer<game::ConfigTable>::create(512, grow_to(kConfigLimit));
    t.root().version() = version;
    t.edit(
        [&](game::ConfigTable& c) {
            auto add = [&](game::Building b, std::int32_t max_level, std::int64_t gold) {
                game::BuildingConfig& e = c.buildings.emplace_back();
                e.building = std::uint32_t(b);
                e.max_level = max_level;
                e.gold_per_level = gold;
            };
            add(game::Building::town_hall, 25, 200);
            add(game::Building::farm, kFarmMaxLevel, farm_gold_per_level);
            add(game::Building::barracks, 20, 150);
        },
        256);
    return t.save_compact();
}

}  // namespace gs

#endif

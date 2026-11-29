// Game server demo: the frames of a migration between logic nodes and the
// rule that settles one the source did not hear back about (README
// "Migration"). Header-only, so the layout is in one place and unit-tested.
//
//   source                         target                       gateway
//   marks the player migrating;
//   its commands: retry_later
//   n_migrate ------------------>  loads both images,
//                                  transfer (Redis: owner
//                                  record source -> target)
//                                  ok: takes the player over
//                <--- n_migrate_ack(ok)    l_moved -----------> routes the
//                                  key deltas ----------------> session there
//   drops the player,
//   l_moved -------------------------------------------------->  (already there)
//
// The target answers n_migrate_ack(fail) when it cannot take the player (no
// memory, images refused, draining, or the owner record is not the
// source's): the source serves the player again. With no answer within 2 s,
// or when the link to the target drops, the source moves the owner record
// from its token to a new token of its own (the same transfer script) and
// Redis decides: still the source's (the target never moved it, and now
// cannot) -> the source serves it again with the new token; the target's ->
// the migration happened; anyone else's -> the source gives it up.
#ifndef GS_MIGRATE_HPP
#define GS_MIGRATE_HPP

#include "gs/net.hpp"
#include "gs/protocol.hpp"
#include "gs/store.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace gs {

constexpr std::uint64_t kMigrateTimeoutUs = 2'000'000;  // no ack by then: Redis decides
constexpr std::size_t kMaxTokenBytes = 64;

struct MigrateFrame {
    std::uint64_t player = 0;
    std::uint64_t migration = 0;  // the source's id of this attempt; the ack names it
    std::uint32_t from_node = 0;
    std::uint32_t gateway = 0;    // the gateway the player is bound to
    std::uint32_t last_seq = 0;   // the sequence rules move with the player
    std::string token;            // the source's owner token: the target transfers from it
    std::string player_wire, city_wire;
};

// The fixed fields add up to 40 bytes and the token and the player wire are
// padded to 8, so both wires start 8-byte aligned in the receive buffer.
inline std::string encode_migrate(const MigrateFrame& m) {
    std::string b;
    b.reserve(40 + m.token.size() + m.player_wire.size() + m.city_wire.size() + 16);
    put_u64(b, m.player);
    put_u64(b, m.migration);
    put_u32(b, m.from_node);
    put_u32(b, m.gateway);
    put_u32(b, m.last_seq);
    put_u32(b, std::uint32_t(m.token.size()));
    put_u32(b, std::uint32_t(m.player_wire.size()));
    put_u32(b, 0);
    b += m.token;
    b.append(server_pad(m.token.size()), '\0');
    b += m.player_wire;
    b.append(server_pad(m.player_wire.size()), '\0');
    b += m.city_wire;
    return b;
}

// False when the body is too short or the token is over kMaxTokenBytes.
inline bool decode_migrate(std::string_view body, MigrateFrame& m) {
    Reader r{body};
    m.player = r.u64();
    m.migration = r.u64();
    m.from_node = r.u32();
    m.gateway = r.u32();
    m.last_seq = r.u32();
    const std::size_t tsize = r.u32();
    const std::size_t psize = r.u32();
    (void)r.u32();
    if (!r.ok || tsize > kMaxTokenBytes) return false;
    const std::string_view rest = r.rest();
    const std::size_t player_at = tsize + server_pad(tsize);
    if (player_at > rest.size() || psize > rest.size() - player_at) return false;
    const std::size_t city_at = player_at + psize + server_pad(psize);
    if (city_at > rest.size()) return false;
    m.token.assign(rest.substr(0, tsize));
    m.player_wire.assign(rest.substr(player_at, psize));
    m.city_wire.assign(rest.substr(city_at));
    return true;
}

struct MigrateAck {
    std::uint64_t player = 0;
    std::uint64_t migration = 0;
    bool ok = false;
};

inline std::string encode_migrate_ack(const MigrateAck& a) {
    std::string b;
    put_u64(b, a.player);
    put_u64(b, a.migration);
    put_u8(b, a.ok ? 1 : 0);
    b.append(3, '\0');
    put_u32(b, 0);
    return b;
}

inline bool decode_migrate_ack(std::string_view body, MigrateAck& a) {
    Reader r{body};
    a.player = r.u64();
    a.migration = r.u64();
    a.ok = r.u8() == 1;
    return r.ok;
}

// l_moved: u64 player, u32 node now holding it, u32 node it came from.
inline std::string encode_moved(std::uint64_t player, std::uint32_t to, std::uint32_t from) {
    std::string b;
    put_u64(b, player);
    put_u32(b, to);
    put_u32(b, from);
    return b;
}

// What Redis said to the source's transfer of the owner record from its old
// token to a new one of its own, after a migration got no answer.
enum class MigrationOutcome : std::uint8_t {
    retry,  // Redis did not answer: ask again
    kept,   // the record was the source's and is now its new token: it serves the player again
    moved,  // the record is the target's: the migration happened
    lost,   // nobody's, or another node's: the source gives the player up
};

inline MigrationOutcome resolve_outcome(const LoadResult& r, std::uint32_t target) {
    if (r.status == LoadResult::failed) return MigrationOutcome::retry;
    if (r.status == LoadResult::claimed) return MigrationOutcome::kept;
    const auto owner = OwnerToken::parse(r.prev_owner);
    return owner && owner->node == target ? MigrationOutcome::moved : MigrationOutcome::lost;
}

}  // namespace gs

#endif

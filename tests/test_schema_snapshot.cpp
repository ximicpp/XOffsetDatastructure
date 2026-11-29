// A frozen schema snapshot (tools/schema_freeze output) used by a client: only
// the snapshot headers and the handshake, no reflection needed. Built in every
// configuration, so a C++20 field-list build proves that the generated
// XOFFSET_RECORD lines are complete, and that the client computes the
// schema_hash and field-name digest the server's lock file recorded.
#include "schema_freeze/game_v2.hpp"
#include "schema_freeze/optional_v1.hpp"
#include "schema_freeze/variant_v1.hpp"
#include "../xoffset_handshake.hpp"

#include <cstdint>
#include <cstdio>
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

// The root lines of tests/schema_freeze/schema.lock (written by a C++26 build).
constexpr std::uint64_t v1_hash = 0x3a2d14bca3ed4d8cull, v1_digest = 0x38258b0366f6944eull;
constexpr std::uint64_t v2_hash = 0x3f97b5b93fc5601full, v2_digest = 0xa731926e9a4a8adeull;
// The root line of tests/schema_freeze/optional.lock (optional fields).
static_assert(wire_schema_hash_v<optional_v1::Hero>() == 0x131afd90c1274cd3ull);
static_assert(schema_name_digest_v<optional_v1::Hero> == 0xa512035205e13e28ull);
// The root line of tests/schema_freeze/variant.lock (one-of fields, reserves).
static_assert(wire_schema_hash_v<variant_v1::Hero>() == 0x056c6972e37f9821ull);
static_assert(schema_name_digest_v<variant_v1::Hero> == 0x3aab851118544185ull);

template <typename Player>
std::string old_client_message() {
    auto b = TypedXBuffer<Player>::create(4096, XBuffer::maximum_capacity(1 << 20).with_growth(XGrowPolicy::Automatic));
    auto& p = b.plain_root();
    p.name = "old client";
    p.level = 7;
    p.slots[1][2] = 5;
    auto& item = p.items.emplace_back();
    item.id = 3;
    item.rarity = game_v1::Rarity::legendary;
    item.label = "a label longer than an inline string";
    p.notes[1] = "note";
    p.seen.insert(game_v1::Rarity::rare);
    return b.save_compact();
}

template <typename Player>
void round_trip() {
    const std::string wire = old_client_message<Player>();
    auto back = TypedXBuffer<Player>::load_verified(wire, XBuffer::maximum_capacity(1 << 20));
    const auto& p = back.plain_root();
    CHECK(p.name.view() == "old client" && p.level == 7 && p.slots[1][2] == 5);
    CHECK(p.items.size() == 1 && p.items[0].rarity == game_v1::Rarity::legendary);
    CHECK(p.items[0].label.view() == "a label longer than an inline string");
    CHECK(p.notes.size() == 1 && p.seen.size() == 1);
    CHECK(peek_wire_fingerprint(wire).fingerprint == wire_fingerprint_v<Player>);
}

// The snapshot with optional fields: present and absent values round-trip.
void optional_round_trip() {
    auto b = TypedXBuffer<optional_v1::Hero>::create(4096, XBuffer::maximum_capacity(1 << 20).with_growth(XGrowPolicy::Automatic));
    auto& h = b.plain_root();
    h.id = 4;
    h.stats = optional_v1::Stats{10, 20};
    h.title = "a title longer than an inline string";
    h.marks.emplace_back();
    h.marks.emplace_back() = std::int64_t{-3};
    h.rarity = optional_v1::Rarity::legendary;
    auto back = TypedXBuffer<optional_v1::Hero>::load_verified(b.save_compact(), XBuffer::maximum_capacity(1 << 20));
    const auto& r = back.plain_root();
    CHECK(r.id == 4 && r.stats && r.stats->mp == 20 && r.title && r.title->view() == "a title longer than an inline string");
    CHECK(r.marks.size() == 2 && !r.marks[0] && r.marks[1] && *r.marks[1] == -3);
    CHECK(r.rarity && *r.rarity == optional_v1::Rarity::legendary && !r.list);
}

// The snapshot with one-of fields: held, empty and nested values round-trip.
void variant_round_trip() {
    auto b = TypedXBuffer<variant_v1::Hero>::create(4096, XBuffer::maximum_capacity(1 << 20).with_growth(XGrowPolicy::Automatic));
    auto& h = b.plain_root();
    h.id = 5;
    h.ev = variant_v1::Hit{30, 2};
    h.log.emplace_back() = variant_v1::Move{-1, 1};
    h.log.emplace_back();
    h.last.emplace() = std::int32_t{8};
    h.nested.emplace<XVariant<std::uint8_t, variant_v1::Rarity>>() = variant_v1::Rarity::rare;
    auto back = TypedXBuffer<variant_v1::Hero>::load_verified(b.save_compact(), XBuffer::maximum_capacity(1 << 20));
    const auto& r = back.plain_root();
    CHECK(r.id == 5 && r.ev.get_if<variant_v1::Hit>() && r.ev.get_if<variant_v1::Hit>()->amount == 30);
    CHECK(r.log.size() == 2 && r.log[0].holds<variant_v1::Move>() && r.log[1].empty());
    CHECK(r.last && r.last->get_if<std::int32_t>() && *r.last->get_if<std::int32_t>() == 8);
    const auto* inner = r.nested.get_if<XVariant<std::uint8_t, variant_v1::Rarity>>();
    CHECK(inner && inner->holds<variant_v1::Rarity>() && *inner->get_if<variant_v1::Rarity>() == variant_v1::Rarity::rare);
}
} // namespace

static_assert(wire_schema_hash_v<game_v1::Player>() == v1_hash);
static_assert(wire_schema_hash_v<game_v2::Player>() == v2_hash);
static_assert(schema_name_digest_v<game_v1::Player> == v1_digest);
static_assert(schema_name_digest_v<game_v2::Player> == v2_digest);

int main() {
    round_trip<game_v1::Player>();
    round_trip<game_v2::Player>();
    optional_round_trip();
    variant_round_trip();
    // The hello of an old client carries the version the server froze.
    const std::string hello = make_schema_hello<game_v1::Player>("old-client");
    CHECK(!hello.empty() && peek_wire_fingerprint(hello));
    if (failures) {
        std::fprintf(stderr, "test_schema_snapshot: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("test_schema_snapshot: all passed");
    return 0;
}

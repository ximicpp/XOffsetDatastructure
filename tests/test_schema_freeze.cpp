// tools/schema_freeze (xoffset_schema_freeze.hpp): freezing two releases
// writes the checked-in snapshots and lock file byte for byte (the snapshots
// are compiled into this test, so their pins hold), the second snapshot
// refers to the first for unchanged types, snapshots with optional fields
// and with one-of fields (alternatives and reserves) keep the signature, and `check` passes or fails as the lock rules say.
//
//   test_schema_freeze <source dir of tests/schema_freeze>
#include "schema_freeze/schemas.hpp"
#include "schema_freeze/game_v2.hpp"
#include "schema_freeze/optional_v1.hpp"
#include "schema_freeze/variant_v1.hpp"
#include "../xoffset_schema_freeze.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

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

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}
} // namespace

// Release 3 in development: a new generation, both releases in its lineage.
namespace game3 {
using namespace XOffsetDatastructure;
struct Player {
    XString name;
    std::int64_t level;
    std::int32_t slots[2][3];
    XVector<game1::Item> items;
    XMap<std::int32_t, XString> notes;
    XSet<game1::Rarity> seen;
    XVector<std::byte> blob;
    std::int32_t guild_id;
};
}
// A new fingerprint, but release 2 is neither in the lineage nor an earlier
// version of its family.
namespace game4 {
using namespace XOffsetDatastructure;
struct Player { XString name; std::int64_t level; std::int32_t extra; };
}
// Release 2's layout with a field renamed (level -> rank).
namespace game_renamed {
using namespace XOffsetDatastructure;
struct Player {
    XString name;
    std::int64_t rank;
    std::int32_t slots[2][3];
    XVector<game1::Item> items;
    XMap<std::int32_t, XString> notes;
    XSet<game1::Rarity> seen;
    XVector<std::byte> blob;
};
}

XOFFSET_REGISTER_SCHEMA_NAME(game3::Player, "test.freeze.Player")
XOFFSET_REGISTER_SCHEMA_NAME(game4::Player, "test.freeze.Player")
XOFFSET_REGISTER_SCHEMA_NAME(game_renamed::Player, "test.freeze.Player")
XOFFSET_SCHEMA_LINEAGE(game2::Player, game_v1::Player)
XOFFSET_SCHEMA_LINEAGE(game3::Player, game_v1::Player, game_v2::Player)
XOFFSET_SCHEMA_LINEAGE(game4::Player, game_v1::Player)

// The snapshots have the layouts of the releases they froze.
static_assert(wire_schema_hash_v<game_v1::Player>() == wire_schema_hash_v<game1::Player>());
static_assert(wire_schema_hash_v<game_v2::Player>() == wire_schema_hash_v<game2::Player>());
static_assert(schema_name_digest_v<game_v2::Player> == schema_name_digest_v<game2::Player>);
static_assert(std::is_same_v<game_v2::Item, game_v1::Item>, "unchanged types refer to the previous snapshot");
static_assert(std::is_same_v<game_v2::Rarity, game_v1::Rarity>);
static_assert(wire_schema_hash_v<optional_v1::Hero>() == wire_schema_hash_v<optional1::Hero>());
static_assert(wire_abi_signature<optional_v1::Hero>() == wire_abi_signature<optional1::Hero>());
static_assert(schema_name_digest_v<optional_v1::Hero> == schema_name_digest_v<optional1::Hero>);
static_assert(wire_schema_hash_v<variant_v1::Hero>() == wire_schema_hash_v<variant1::Hero>());
static_assert(wire_abi_signature<variant_v1::Hero>() == wire_abi_signature<variant1::Hero>());
static_assert(schema_name_digest_v<variant_v1::Hero> == schema_name_digest_v<variant1::Hero>);
static_assert(sizeof(variant_v1::Hero) == sizeof(variant1::Hero));

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <tests/schema_freeze source dir>\n", argv[0]);
        return 2;
    }
    const fs::path golden = fs::absolute(argv[1]);
    const fs::path work = fs::temp_directory_path() / ("xoffset_schema_freeze_" + std::to_string(::getpid()));
    fs::remove_all(work);
    fs::create_directories(work / "tests" / "schema_freeze");
    fs::current_path(work);

    const std::string lock = "tests/schema_freeze/schema.lock";
    CHECK(detail::freeze::freeze<game1::Player>("v1", "game_v1", "tests/schema_freeze/game_v1.hpp", lock) == 0);
    CHECK(detail::freeze::freeze<game2::Player>("v2", "game_v2", "tests/schema_freeze/game_v2.hpp", lock) == 0);
    CHECK(detail::freeze::freeze<optional1::Hero>("v1", "optional_v1", "tests/schema_freeze/optional_v1.hpp",
                                                  "tests/schema_freeze/optional.lock") == 0);
    CHECK(detail::freeze::freeze<variant1::Hero>("v1", "variant_v1", "tests/schema_freeze/variant_v1.hpp",
                                                 "tests/schema_freeze/variant.lock") == 0);
    for (const char* f : {"game_v1.hpp", "game_v2.hpp", "schema.lock", "optional_v1.hpp", "optional.lock",
                          "variant_v1.hpp", "variant.lock"}) {
        // XOFFSET_UPDATE_GOLDEN=1: an intended change to the tool's output
        // rewrites the checked-in copies (review their diff).
        if (std::getenv("XOFFSET_UPDATE_GOLDEN"))
            fs::copy_file(work / "tests" / "schema_freeze" / f, golden / f, fs::copy_options::overwrite_existing);
        const bool same = read_file(work / "tests" / "schema_freeze" / f) == read_file(golden / f);
        if (!same) std::fprintf(stderr, "%s differs from the checked-in copy\n", f);
        CHECK(same);
    }
    // A version or namespace already in the lock is refused.
    CHECK(detail::freeze::freeze<game2::Player>("v2", "game_v9", "x.hpp", lock) == 2);
    CHECK(detail::freeze::freeze<game2::Player>("v9", "game_v2", "x.hpp", lock) == 2);

    CHECK(detail::freeze::check<game2::Player>(lock) == 0);        // equals v2
    CHECK(detail::freeze::check<game3::Player>(lock) == 0);        // next version, v2 in the lineage
    CHECK(detail::freeze::check<game4::Player>(lock) == 1);        // v2 not in the lineage
    CHECK(detail::freeze::check<game_renamed::Player>(lock) == 1); // same layout as v2, other names
    {
        // What each failure tells the developer to do.
        detail::freeze::Lock parsed;
        std::string error, report;
        CHECK(detail::freeze::read_lock(lock, parsed, error));
        CHECK(!detail::freeze::check_root<game4::Player>(parsed, report));
        CHECK(report.find("XOFFSET_SCHEMA_FAMILY") != std::string::npos &&
              report.find("XOFFSET_SCHEMA_LINEAGE") != std::string::npos &&
              report.find("refused at the handshake") != std::string::npos);
        report.clear();
        CHECK(!detail::freeze::check_root<game_renamed::Player>(parsed, report));
        CHECK(report.find("Revert the rename") != std::string::npos && report.find("ALIAS") == std::string::npos);
        report.clear();
        CHECK(detail::freeze::check_root<game3::Player>(parsed, report));
        CHECK(report.find("new generation after v2") != std::string::npos);
    }
    CHECK(detail::freeze::check<game2::Player>("does-not-exist.lock") == 0);  // nothing frozen yet

    // The command line.
    char prog[] = "schema_freeze", check[] = "check", lockarg[] = "tests/schema_freeze/schema.lock", bad[] = "bogus";
    char* ok_args[] = {prog, check, lockarg};
    CHECK(schema_freeze_main<game2::Player>(3, ok_args) == 0);
    char* bad_args[] = {prog, bad};
    CHECK(schema_freeze_main<game2::Player>(2, bad_args) == 2);
    {
        std::ofstream(lock, std::ios::app) << "garbage line\n";
        CHECK(detail::freeze::check<game2::Player>(lock) == 2);
    }

    fs::current_path(golden);
    fs::remove_all(work);
    if (failures) {
        std::fprintf(stderr, "test_schema_freeze: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("test_schema_freeze: all passed");
    return 0;
}

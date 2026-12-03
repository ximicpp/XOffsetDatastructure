// libFuzzer harness for XIdIndex (xbuffer_id_index.hpp): any bytes as its
// table and counter, then any sequence of operations. Nothing may read or
// write out of bounds or loop without end (ASan, UBSan), whatever the bytes;
// a find never returns a position whose key differs; a rebuild leaves an
// index that finds every live id of the pool.
//
// Input: byte 0 picks the table length class and whether the buffer keeps a
// touch log (a touched_only delta before and after, so the index's touches
// run); then the length, the counter, the pool, the entries and the
// operations, each read from the bytes that are left (0 past the end).
//
// Built as fuzz_id_index (libFuzzer) and as fuzz_id_index_replay
// (replay_main.cpp, any compiler; regressions/id_index/).
#include "../../xbuffer.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace fz_ix {
struct Order {
    std::uint64_t id;
    std::uint64_t qty;
};
struct State {
    xbuffer::XVector<Order> pool;
    xbuffer::XIdIndex index;
};
} // namespace fz_ix
XBUFFER_RECORD(fz_ix::Order, id, qty)
XBUFFER_RECORD(fz_ix::State, pool, index)
XBUFFER_REGISTER_SCHEMA_NAME(fz_ix::State, "fuzz.id_index.State")

namespace {
namespace xo = xbuffer;

struct Bytes {
    const std::uint8_t* p;
    std::size_t n;
    std::uint8_t u8() noexcept {
        if (n == 0) return 0;
        --n;
        return *p++;
    }
    std::uint32_t u32() noexcept {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= std::uint32_t(u8()) << (8 * i);
        return v;
    }
    std::uint64_t u64() noexcept { return std::uint64_t(u32()) | std::uint64_t(u32()) << 32; }
};

[[noreturn]] void fail(const char* what) {
    std::cerr << "fuzz_id_index: " << what << "\n";
    std::abort();
}

constexpr std::uint32_t small_lengths[] = {0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 31, 32, 33, 64, 100, 128, 255, 256, 1000};
constexpr std::uint64_t fresh_base = std::uint64_t(1) << 40;  // pool ids stay below

void run(Bytes in) {
    const std::uint8_t mode = in.u8();
    const bool touches = (mode & 0x80) != 0;
    const std::uint32_t len = (mode & 0x40) != 0 ? in.u32() % 4097u : small_lengths[mode % std::size(small_lengths)];
    const auto cap = xo::maximum_capacity(std::size_t(1) << 26).with_growth(xo::XGrowPolicy::Automatic);
    auto buf = xo::XBuffer<fz_ix::State>::create(std::size_t(1) << 16, cap);
    std::string delta;
    xo::XDeltaBaseline base;
    xo::XDeltaOptions touched;
    touched.touched_only = true;
    if (touches) (void)buf.save_delta_into(delta, base, touched);
    std::uint64_t fresh = fresh_base;
    const auto body = [&](fz_ix::State& s) {
        const std::uint32_t pool = in.u8() % 64u;
        s.pool.resize(pool);
        for (std::uint32_t i = 0; i < pool; ++i) {
            const std::uint8_t c = in.u8();
            s.pool[i].id = c < 200 ? c % 24u : in.u64() % fresh_base;  // duplicates, 0 (free) and wide ids
        }
        s.index.table_.resize(len);
        std::uint32_t* const t = s.index.table_.data();
        for (std::uint32_t i = 0; i < len; ++i) {
            const std::uint8_t c = in.u8();
            t[i] = c < 96 ? 0u : c < 250 ? c % (pool + 3u) + 1u : in.u32();
        }
        const std::uint8_t c = in.u8();
        s.index.count_ = c < 128 ? c : c < 192 ? 0xFFFFFFFFu - c : in.u32();
        s.index.reserved_ = in.u8();
        const auto key_of = [&s](std::uint32_t pos) noexcept {
            return pos < s.pool.size() ? s.pool[pos].id : xo::XIdIndex::no_id;
        };
        // A filter (find's key_of, erase's holds) that takes the positions
        // of one parity only.
        const auto key_in = [&key_of](std::uint32_t parity) {
            return [&key_of, parity](std::uint32_t pos) noexcept {
                return (pos & 1u) == parity ? key_of(pos) : xo::XIdIndex::no_id;
            };
        };
        for (int ops = 0; ops < 2048 && in.n != 0; ++ops) {
            const std::uint8_t op = in.u8();
            switch (op % 8) {
            case 0: {  // find: npos or a position holding the id
                const std::uint8_t c = in.u8();
                const std::uint64_t id = c % 26u;
                if (op & 0x40) {  // through a filter; no_id is never found
                    const std::uint32_t parity = c >> 7;
                    const std::uint32_t at = s.index.find(id, key_in(parity));
                    if (at != xo::XIdIndex::npos && (key_of(at) != id || (at & 1u) != parity))
                        fail("a filtered find returned a position it does not take");
                    if (s.index.find(xo::XIdIndex::no_id, key_in(parity)) != xo::XIdIndex::npos) fail("no_id found");
                } else {
                    const std::uint32_t at = s.index.find(id, key_of);
                    if (at != xo::XIdIndex::npos && key_of(at) != id) fail("find returned a position of another id");
                }
            } break;
            case 1:  // insert an id no entry can name (no pool record holds it)
                s.index.insert(fresh++, s.pool.size() + in.u8(), key_of);
                break;
            case 2:
                (void)s.index.try_insert(fresh++, s.pool.size() + in.u8(), key_of);
                break;
            case 3: {
                const std::uint8_t c = in.u8();
                const std::uint64_t id = c % 26u;
                if (op & 0x40) {  // the search through a holds that takes one parity
                    const std::uint32_t parity = c >> 7;
                    const std::uint32_t at = s.index.erase(id, key_of, [&](std::uint32_t pos, std::uint64_t x) {
                        return (pos & 1u) == parity && key_of(pos) == x;
                    });
                    if (at != xo::XIdIndex::npos && (key_of(at) != id || (at & 1u) != parity))
                        fail("a filtered erase returned a position it does not take");
                } else {
                    const std::uint32_t at = s.index.erase(id, key_of);
                    if (at != xo::XIdIndex::npos && key_of(at) != id) fail("erase returned a position of another id");
                }
            } break;
            case 4:
                s.index.reserve(in.u8() % 200u, key_of);
                break;
            case 5: {  // rebuild: every live id found, the counter right
                s.index.rebuild(std::uint32_t(s.pool.size()), key_of,
                                [&s](std::uint32_t pos) { return s.pool[pos].id != 0; });
                std::uint32_t live = 0;
                for (std::uint32_t i = 0; i < s.pool.size(); ++i) {
                    if (s.pool[i].id == 0) continue;
                    ++live;
                    const std::uint32_t at = s.index.find(s.pool[i].id, key_of);
                    if (at == xo::XIdIndex::npos || key_of(at) != s.pool[i].id) fail("rebuild lost a live id");
                }
                if (s.index.size() != live) fail("rebuild counted wrong");
                if (s.index.capacity() != 0 && s.index.capacity() != std::bit_floor(s.index.capacity()))
                    fail("rebuild left a length that is not a power of two");
            } break;
            case 6:
                if ((op & 0x30) == 0) s.index.clear();
                break;
            case 7:  // the pool changes under the index (now stale)
                if (!s.pool.empty()) s.pool[in.u8() % s.pool.size()].id = in.u8() % 26u;
                break;
            }
        }
    };
    (void)buf.edit(body);
    if (touches) (void)buf.save_delta_into(delta, base, touched);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    run(Bytes{data, size});
    return 0;
}

// Seeds: random inputs of each length class, with and without a touch log.
extern "C" int XBufferFuzzWriteSeeds(const char* dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::mt19937_64 rng(0x1d1d);
    for (int k = 0; k < 64; ++k) {
        std::string input(16 + rng() % 3000, '\0');
        for (char& c : input) c = static_cast<char>(rng());
        input[0] = static_cast<char>(k * 3 + (k & 1) * 0x80 + (k % 5 == 0) * 0x40);
        std::ofstream(fs::path(dir) / ("seed-" + std::to_string(k)), std::ios::binary) << input;
    }
    return 0;
}

#ifdef XBUFFER_FUZZ_SEED_MAIN
int main(int argc, char** argv) {
    if (argc != 2) { std::cerr << "usage: fuzz_id_index_seeds <dir>\n"; return 2; }
    return XBufferFuzzWriteSeeds(argv[1]);
}
#endif

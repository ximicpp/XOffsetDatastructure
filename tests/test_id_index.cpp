// XIdIndex (xbuffer_id_index.hpp; docs/USER_GUIDE.md section 9): an
// index from 64-bit ids to pool positions, kept in the buffer.
//
//   model:  random inserts, erases and finds (10 million by default; argv[1]
//           sets the count) against std::unordered_map, one by one, on an
//           index that grows from empty and on one reserved up front that
//           only takes try_insert;
//   shift:  backward-shift deletion where it is easy to get wrong: a cluster
//           that wraps past the table's end, a whole cluster erased in every
//           order, an entry whose home keeps it in place;
//   books:  two books in one index: find through a filter (no_id), erase
//           through holds;
//   sizes:  reserve's lengths (0.6 load), growth past 7/8, try_insert's
//           refusal, clear, rebuild;
//   paths:  the index through a compact save and load, touched_only deltas to
//           a replica, and a clone promoted to primary: every lookup agrees
//           with the source;
//   schema: the wire signature names the hash function (a record of the same
//           layout is another type) and is pinned; the field list matches
//           reflection (test_schema_describe in a C++26 build).
#include "../xbuffer.hpp"
#include "../xbuffer_receiver.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xo = xbuffer;

namespace ix_test {
struct Order {
    std::uint64_t id;  // 0: a free slot
    std::uint32_t qty;
    std::uint32_t next_free;
};
struct Book {
    std::uint64_t seq;
    xo::XVector<Order> pool;
    xo::XIdIndex index;
};
// Two books' pools and one index of positions book << 24 | slot.
struct Shelf {
    xo::XVector<Order> a;
    xo::XVector<Order> b;
    xo::XIdIndex index;
};
// The layout of XIdIndex under another name.
struct Lookalike {
    xo::XVector<std::uint32_t> table_;
    std::uint32_t count_;
    std::uint32_t reserved_;
};
} // namespace ix_test
XBUFFER_RECORD(ix_test::Order, id, qty, next_free)
XBUFFER_RECORD(ix_test::Book, seq, pool, index)
XBUFFER_RECORD(ix_test::Shelf, a, b, index)
XBUFFER_RECORD(ix_test::Lookalike, table_, count_, reserved_)
XBUFFER_REGISTER_SCHEMA_NAME(ix_test::Book, "test.id_index.Book")
XBUFFER_REGISTER_SCHEMA_NAME(ix_test::Shelf, "test.id_index.Shelf")

namespace {
using ix_test::Book;
using ix_test::Order;
using Ix = xo::XIdIndex;

void need(bool ok, const std::string& what) {
    if (ok) return;
    std::cerr << "FAIL: " << what << "\n";
    std::exit(1);
}

// ---- schema -------------------------------------------------------------------
constexpr std::string_view signature =
    "xidindex[h:fib64]record[s:20,a:4]{@0:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<u32>,@12:u32,@16:u32}";
static_assert(std::string_view(xo::detail::wire_abi_signature<Ix>()) == signature);
static_assert(std::string_view(xo::detail::wire_abi_signature<ix_test::Lookalike>()) !=
              std::string_view(xo::detail::wire_abi_signature<Ix>()));
// The fingerprint of a root holding one (a change of the signature shows here;
// test_schema_pin and tools/sigs hold the hashes of the schemas without one).
static_assert(xo::detail::wire_schema_hash<Book>() == 0x5898c6fe61f050e7ull);
static_assert(sizeof(Ix) == 20 && alignof(Ix) == 4 && std::is_aggregate_v<Ix>);
static_assert(std::is_trivially_copyable_v<Ix> == std::is_trivially_copyable_v<xo::XVector<std::uint32_t>>);

std::size_t home(std::uint64_t id, std::size_t len) {
    const int b = std::countr_zero(len);
    return b == 0 ? 0 : std::size_t((id * Ix::multiplier) >> (64 - b));
}
// Ids 1, 2, ... whose home in a table of len entries is h.
std::vector<std::uint64_t> ids_at(std::size_t h, std::size_t len, std::size_t count, std::uint64_t from = 1) {
    std::vector<std::uint64_t> out;
    for (std::uint64_t id = from; out.size() < count; ++id)
        if (home(id, len) == h) out.push_back(id);
    return out;
}

// A pool position for each id; key_of reads it (any pos: see the header).
struct Pool {
    std::vector<std::uint32_t> free;
    static auto key_of(const Book& b) {
        return [&b](std::uint32_t pos) noexcept { return pos < b.pool.size() ? b.pool[pos].id : Ix::no_id; };
    }
};

void schema_case() {
    const std::string sig = std::string(std::string_view(xo::detail::wire_abi_signature<Book>()));  // not a declaration (MSVC)
    need(sig.find(std::string(signature)) != std::string::npos, "schema: the record holding it carries its signature: " + sig);
    std::printf("  schema: %s, root hash %016llx\n", std::string(signature).c_str(),
                static_cast<unsigned long long>(xo::detail::wire_schema_hash<Book>()));
}

// ---- model --------------------------------------------------------------------
// ops random operations against std::unordered_map: insert (a fresh id; ids
// sequential like exchange order numbers, or random), erase and find (of a
// held id or one never held). Kinds: growing (from empty, insert); reserved
// (reserved for the pool up front, try_insert, never refused); full (a table
// of 2^14 entries and inserts until try_insert refuses at 7/8: long clusters).
enum class Kind { growing, reserved, full };
void model_case(std::uint64_t seed, std::size_t ops, Kind kind) {
    const bool reserved = kind != Kind::growing;
    const std::string name = std::string("model ") +
                             (kind == Kind::growing ? "growing" : kind == Kind::reserved ? "reserved" : "full") +
                             " seed " + std::to_string(seed);
    constexpr std::uint32_t slots = 1u << 14;
    const auto cap = xo::maximum_capacity(std::size_t(1) << 28).with_growth(xo::XGrowPolicy::Automatic);
    auto buf = xo::XBuffer<Book>::create(std::size_t(1) << 20, cap);
    std::unordered_map<std::uint64_t, std::uint32_t> model;
    std::vector<std::uint64_t> held;  // ids in the model, for picks
    std::vector<std::uint32_t> free;
    std::mt19937_64 rng(seed);
    std::uint64_t next_id = 1 + (seed << 32);
    need(buf.edit([&](Book& b) {
             b.pool.resize(slots);
             for (std::uint32_t i = slots; i-- != 0;) free.push_back(i);
             if (kind == Kind::reserved) b.index.reserve(slots, Pool::key_of(b));
             if (kind == Kind::full) b.index.reserve(slots * 3 / 5, Pool::key_of(b));
             if (kind == Kind::full) need(b.index.capacity() == slots, name + ": the full table's length");
         }),
         name + ": setup");
    std::size_t done = 0, refused = 0, grown = 0;
    std::uint32_t last_capacity = 0;
    while (done < ops) {
        const std::size_t chunk = (std::min)(ops - done, std::size_t(1) << 17);
        need(buf.edit([&](Book& b) {
                 const auto key_of = Pool::key_of(b);
                 for (std::size_t k = 0; k < chunk; ++k) {
                     const unsigned op = static_cast<unsigned>(rng() % 16);
                     // Inserts lead while the pool fills (mostly full later).
                     const std::size_t lead = kind == Kind::full ? slots : slots / 2;
                     const bool fill = held.size() < lead ? op < 9 : op < 5;
                     if (fill && !free.empty()) {
                         const std::uint64_t id = rng() % 4 == 0 ? (rng() | 1u) : next_id++;
                         if (model.count(id) != 0) continue;
                         const std::uint32_t pos = free.back();
                         b.pool[pos].id = id;
                         if (reserved) {
                             if (!b.index.try_insert(id, pos, key_of)) {
                                 ++refused;
                                 b.pool[pos].id = 0;
                                 continue;
                             }
                         } else {
                             b.index.insert(id, pos, key_of);
                         }
                         free.pop_back();
                         model.emplace(id, pos);
                         held.push_back(id);
                     } else if (op < 11 && !held.empty()) {  // erase a held id
                         const std::size_t at = rng() % held.size();
                         const std::uint64_t id = held[at];
                         const std::uint32_t pos = b.index.erase(id, key_of);
                         need(pos == model.at(id), name + ": erase returned another position");
                         b.pool[pos].id = 0;
                         free.push_back(pos);
                         model.erase(id);
                         held[at] = held.back();
                         held.pop_back();
                     } else if (op < 12) {  // erase an absent id
                         const std::uint64_t id = (rng() | (std::uint64_t(1) << 63)) & ~std::uint64_t(1);
                         if (model.count(id) == 0) need(b.index.erase(id, key_of) == Ix::npos, name + ": erase of an absent id");
                     } else if (op < 15 && !held.empty()) {  // find a held id
                         const std::uint64_t id = held[rng() % held.size()];
                         need(b.index.find(id, key_of) == model.at(id), name + ": find of a held id");
                     } else {  // find an absent id
                         const std::uint64_t id = next_id + 1 + rng() % 1000;
                         need(b.index.find(id, key_of) == Ix::npos, name + ": find of an absent id");
                     }
                     need(b.index.size() == model.size(), name + ": size");
                     if (b.index.capacity() != last_capacity) {
                         ++grown;
                         last_capacity = b.index.capacity();
                     }
                 }
                 // Every held id, and the load the index promises.
                 for (const auto& [id, pos] : model) need(b.index.find(id, key_of) == pos, name + ": sweep");
                 need(std::uint64_t(b.index.size()) * 8 <= std::uint64_t(b.index.capacity()) * 7, name + ": load past 7/8");
             }),
             name + ": edit");
        done += chunk;
    }
    if (kind == Kind::reserved) need(grown == 1 && refused == 0, name + ": a reserved index grew or refused");
    if (kind == Kind::full) need(grown == 1 && refused != 0, name + ": the full table grew or never refused");
    std::printf("  %s: %zu operations, %zu held at the end, table %u, %zu lengths, %zu refused\n", name.c_str(), ops,
                model.size(), last_capacity, grown, refused);
}

// ---- books ----------------------------------------------------------------------
// Two books share one index (positions book << 24 | slot, as bench/hft): find
// filters with a key_of that gives no_id for the other book's positions,
// erase searches with a holds that rejects them, and erase's key_of reads any
// book (it moves entries of both). Against a model; no_id is never found.
void books_case(std::uint64_t seed, std::size_t ops) {
    using ix_test::Shelf;
    const auto cap = xo::maximum_capacity(std::size_t(1) << 28).with_growth(xo::XGrowPolicy::Automatic);
    auto buf = xo::XBuffer<Shelf>::create(std::size_t(1) << 20, cap);
    constexpr std::uint32_t slots = 1u << 12;
    std::unordered_map<std::uint64_t, std::uint32_t> model;  // id -> book << 24 | slot
    std::vector<std::uint64_t> held;
    std::vector<std::uint32_t> free[2];
    std::mt19937_64 rng(seed);
    std::uint64_t next_id = 1;
    std::size_t finds = 0, erases = 0;
    std::uint32_t table = 0;
    need(buf.edit([&](Shelf& s) {
             s.a.resize(slots);
             s.b.resize(slots);
             for (std::uint32_t i = slots; i-- != 0;) {
                 free[0].push_back(i);
                 free[1].push_back(i);
             }
             const auto pool = [&s](std::uint32_t book) -> xo::XVector<Order>& { return book == 0 ? s.a : s.b; };
             const auto key_of = [&](std::uint32_t r) noexcept {
                 const std::uint32_t book = r >> 24, slot = r & 0xffffff;
                 if (book > 1) return Ix::no_id;
                 const auto& p = pool(book);
                 return slot < p.size() ? p[slot].id : Ix::no_id;
             };
             const auto in_book = [&](std::uint32_t book) {
                 return [&, book](std::uint32_t r) noexcept { return (r >> 24) == book ? key_of(r) : Ix::no_id; };
             };
             const auto holds_in = [&](std::uint32_t book) {
                 return [&, book](std::uint32_t r, std::uint64_t id) noexcept { return (r >> 24) == book && key_of(r) == id; };
             };
             for (std::size_t k = 0; k < ops; ++k) {
                 const unsigned op = static_cast<unsigned>(rng() % 8);
                 const std::uint32_t book = static_cast<std::uint32_t>(rng() % 2);
                 if (op < 4 && !free[book].empty()) {
                     const std::uint64_t id = next_id++;
                     const std::uint32_t slot = free[book].back();
                     free[book].pop_back();
                     pool(book)[slot].id = id;
                     s.index.insert(id, book << 24 | slot, key_of);
                     model.emplace(id, book << 24 | slot);
                     held.push_back(id);
                 } else if (op < 6 && !held.empty()) {
                     const std::size_t at = rng() % held.size();
                     const std::uint64_t id = held[at];
                     const std::uint32_t r = model.at(id), bk = r >> 24;
                     need(s.index.erase(id, key_of, holds_in(bk ^ 1u)) == Ix::npos, "books: erase in the other book");
                     need(s.index.erase(id, key_of, holds_in(bk)) == r, "books: erase");
                     pool(bk)[r & 0xffffff].id = 0;
                     free[bk].push_back(r & 0xffffff);
                     model.erase(id);
                     held[at] = held.back();
                     held.pop_back();
                     ++erases;
                 } else if (!held.empty()) {
                     const std::uint64_t id = held[rng() % held.size()];
                     const std::uint32_t r = model.at(id);
                     need(s.index.find(id, in_book(r >> 24)) == r, "books: find in its book");
                     need(s.index.find(id, in_book((r >> 24) ^ 1u)) == Ix::npos, "books: not in the other book");
                     ++finds;
                 }
                 need(s.index.find(Ix::no_id, in_book(book)) == Ix::npos, "books: no_id is never found");
                 need(s.index.size() == model.size(), "books: size");
             }
             for (const auto& [id, r] : model) need(s.index.find(id, key_of) == r, "books: sweep");
             table = s.index.capacity();
         }),
         "books: edit");
    std::printf("  books seed %llu: %zu operations (%zu finds, %zu erases), %zu held, table %u\n",
                static_cast<unsigned long long>(seed), ops, finds, erases, model.size(), table);
}

// ---- backward shift -------------------------------------------------------------
std::vector<std::uint32_t> table_of(const Book& b) { return {b.index.table_.begin(), b.index.table_.end()}; }

void shift_case() {
    auto buf = xo::XBuffer<Book>::create(std::size_t(1) << 16);
    constexpr std::size_t len = 16;
    need(buf.edit([&](Book& b) {
             b.pool.resize(64);
             b.index.reserve(1, Pool::key_of(b));
             need(b.index.capacity() == len, "shift: reserve(1) is the shortest table");
             const auto key_of = Pool::key_of(b);
             std::uint32_t next = 0;
             const auto add = [&](std::uint64_t id) {
                 b.pool[next].id = id;
                 b.index.insert(id, next, key_of);
                 return next++;
             };
             // A cluster wrapping past the end: three ids at home 15 fill 15, 0, 1;
             // one at home 0 goes to 2.
             const auto at15 = ids_at(15, len, 3), at0 = ids_at(0, len, 1), at3 = ids_at(3, len, 2), at5 = ids_at(5, len, 1);
             const std::uint32_t p0 = add(at15[0]), p1 = add(at15[1]), p2 = add(at15[2]), p3 = add(at0[0]);
             auto t = table_of(b);
             need(t[15] == p0 + 1 && t[0] == p1 + 1 && t[1] == p2 + 1 && t[2] == p3 + 1, "shift: wrapped cluster placed");
             // Erasing the first moves each later one back, across the end.
             need(b.index.erase(at15[0], key_of) == p0, "shift: erase across the end");
             t = table_of(b);
             need(t[15] == p1 + 1 && t[0] == p2 + 1 && t[1] == p3 + 1 && t[2] == 0, "shift: moved back across the end");
             for (const std::uint64_t id : {at15[1], at15[2], at0[0]}) need(b.index.find(id, key_of) != Ix::npos, "shift: found after");
             // An entry whose home lies past the hole stays: 3: A, 4: B (home 3), 5: C (home 5).
             need(b.index.erase(at15[1], key_of) == p1 && b.index.erase(at15[2], key_of) == p2 &&
                      b.index.erase(at0[0], key_of) == p3,
                  "shift: emptied");
             need(b.index.size() == 0 && table_of(b) == std::vector<std::uint32_t>(len, 0u), "shift: empty table");
             const std::uint32_t a = add(at3[0]), bb = add(at3[1]), c = add(at5[0]);
             need(b.index.erase(at3[0], key_of) == a, "shift: erase A");
             t = table_of(b);
             need(t[3] == bb + 1 && t[4] == 0 && t[5] == c + 1, "shift: B moved back, C stayed at its home");
             need(b.index.erase(at3[1], key_of) == bb && b.index.erase(at5[0], key_of) == c, "shift: B, C");
             // A whole cluster of five, erased in every order of a few permutations.
             const auto at9 = ids_at(9, len, 5);
             std::vector<int> order = {0, 1, 2, 3, 4};
             int perms = 0;
             do {
                 next = 0;
                 for (const std::uint64_t id : at9) add(id);
                 for (std::size_t k = 0; k < order.size(); ++k) {
                     need(b.index.erase(at9[std::size_t(order[k])], key_of) == std::uint32_t(order[k]), "shift: cluster erase");
                     for (std::size_t r = k + 1; r < order.size(); ++r)
                         need(b.index.find(at9[std::size_t(order[r])], key_of) == std::uint32_t(order[r]), "shift: cluster find");
                 }
                 need(b.index.size() == 0 && table_of(b) == std::vector<std::uint32_t>(len, 0u), "shift: cluster gone");
                 ++perms;
             } while (std::next_permutation(order.begin(), order.end()));
             need(perms == 120, "shift: permutations");
         }),
         "shift: edit");
}

// ---- sizes ----------------------------------------------------------------------
void sizes_case() {
    const auto cap = xo::maximum_capacity(std::size_t(1) << 28).with_growth(xo::XGrowPolicy::Automatic);
    auto buf = xo::XBuffer<Book>::create(std::size_t(1) << 20, cap);
    need(buf.edit([&](Book& b) {
             const auto key_of = Pool::key_of(b);
             need(b.index.find(1, key_of) == Ix::npos && b.index.erase(1, key_of) == Ix::npos, "sizes: empty index");
             b.index.reserve(100, key_of);
             need(b.index.capacity() == 256, "sizes: reserve(100) is 256 entries (0.6 load)");
             b.index.reserve(10, key_of);
             need(b.index.capacity() == 256, "sizes: reserve never shrinks");
             // The trading day of the plan: 283k live orders at 2^19 entries.
             b.index.reserve(283000, key_of);
             need(b.index.capacity() == (1u << 19), "sizes: reserve(283000) is 2^19 entries");
             b.index.reserve(0, key_of);
             need(b.index.capacity() == (1u << 19), "sizes: reserve(0)");
         }),
         "sizes: reserve");
    auto small = xo::XBuffer<Book>::create(std::size_t(1) << 16, cap);
    need(small.edit([&](Book& b) {
             b.pool.resize(64);
             const auto key_of = Pool::key_of(b);
             b.index.reserve(1, key_of);
             std::uint32_t pos = 0;
             for (; pos < 14; ++pos) {
                 b.pool[pos].id = 100 + pos;
                 need(b.index.try_insert(100 + pos, pos, key_of), "sizes: try_insert below 7/8");
             }
             b.pool[pos].id = 100 + pos;
             need(!b.index.try_insert(100 + pos, pos, key_of) && b.index.size() == 14 && b.index.capacity() == 16,
                  "sizes: try_insert refuses past 7/8, nothing changed");
             b.index.insert(100 + pos, pos, key_of);
             need(b.index.size() == 15 && b.index.capacity() == 32, "sizes: insert grows past 7/8");
             for (std::uint32_t p = 0; p <= pos; ++p) need(b.index.find(100 + p, key_of) == p, "sizes: found after growth");
             // reserve on a held index places every id again.
             b.index.reserve(200, key_of);
             need(b.index.capacity() == 512 && b.index.size() == 15, "sizes: reserve(n, key_of)");
             for (std::uint32_t p = 0; p <= pos; ++p) need(b.index.find(100 + p, key_of) == p, "sizes: found after reserve");
             b.index.clear();
             need(b.index.size() == 0 && b.index.capacity() == 512 && b.index.find(100, key_of) == Ix::npos, "sizes: clear");
             // rebuild from the pool (positions 0..14 live), into a length
             // that is not a power of two: a power of two again.
             b.index.table_.resize(100);
             b.index.count_ = 7;
             b.index.rebuild(64, key_of, [&](std::uint32_t p) { return b.pool[p].id != 0; });
             need(b.index.size() == 15 && b.index.capacity() == 64, "sizes: rebuild");
             for (std::uint32_t p = 0; p <= pos; ++p) need(b.index.find(100 + p, key_of) == p, "sizes: found after rebuild");
         }),
         "sizes: small");
}

// ---- library paths --------------------------------------------------------------
std::string payload_of(const xo::XUntypedBuffer& b) {
    const auto* sm = b.arena();
    return std::string(static_cast<const char*>(b.get_address()), static_cast<std::size_t>(sm->used_end));
}
template <class T> std::string payload_of(const xo::XBuffer<T>& b) { return payload_of(b.raw()); }

// Every id of the source's pool is found at the same position in other.
void same_lookups(const Book& src, const Book& other, const std::string& what) {
    const auto ks = Pool::key_of(src), ko = Pool::key_of(other);
    need(other.index.size() == src.index.size() && other.pool.size() == src.pool.size(), what + ": sizes");
    for (std::uint32_t p = 0; p < src.pool.size(); ++p) {
        const std::uint64_t id = src.pool[p].id;
        if (id == 0) continue;
        need(src.index.find(id, ks) == p && other.index.find(id, ko) == p, what + ": a lookup differs");
    }
    need(other.index.find(~std::uint64_t(0) - 1, ko) == Ix::npos, what + ": an absent id");
}

void paths_case(std::uint64_t seed) {
    const std::string name = "paths seed " + std::to_string(seed);
    const auto cap = xo::maximum_capacity(std::size_t(1) << 28).with_growth(xo::XGrowPolicy::Automatic);
    constexpr std::uint32_t slots = 1u << 15;
    auto src = xo::XBuffer<Book>::create(std::size_t(4) << 20, cap);
    std::vector<std::uint32_t> free;
    std::vector<std::uint64_t> held;
    std::mt19937_64 rng(seed);
    std::uint64_t next_id = 1;
    need(src.edit([&](Book& b) {
             b.pool.resize(slots);
             for (std::uint32_t i = slots; i-- != 0;) free.push_back(i);
             b.index.reserve(slots / 4, Pool::key_of(b));  // grows on the way (a growth touches the whole table)
         }),
         name + ": setup");
    xo::XDeltaBaseline base(seed * 2 + 1);
    xo::XDeltaOptions touched;
    touched.touched_only = true;
    touched.digest = true;  // the receiver checks the digest: an untouched change would fail
    xo::XReceiver<xo::XLink::server_peer> rx(cap);
    xo::XBuffer<Book> replica;
    xo::XDeltaCursor cursor;
    std::string delta;
    const auto send = [&](const std::string& at) {
        (void)src.save_delta_into(delta, base, touched);
        if (delta.empty()) return;
        const xo::XStatus r = rx.apply_delta(replica, delta, cursor);
        need(bool(r), at + ": delta rejected: " + (r ? std::string() : r.error().message));
        need(payload_of(replica) == payload_of(src), at + ": the replica differs");
    };
    send(name + " key");
    std::size_t deltas = 0;
    for (int period = 0; period < 300; ++period) {
        const std::size_t count = rng() % 3 == 0 ? 400 : 1 + rng() % 40;
        need(src.edit([&](Book& b) {
                 const auto key_of = Pool::key_of(b);
                 b.seq += 1;
                 src.touch(&b.seq, sizeof b.seq);
                 for (std::size_t k = 0; k < count; ++k) {
                     if (rng() % 8 < 5 && !free.empty()) {
                         const std::uint32_t pos = free.back();
                         free.pop_back();
                         const std::uint64_t id = next_id++;
                         b.pool[pos].id = id;
                         b.pool[pos].qty = std::uint32_t(rng() % 1000);
                         src.touch(b.pool[pos]);
                         b.index.insert(id, pos, key_of);
                         held.push_back(id);
                     } else if (!held.empty()) {
                         const std::size_t at = rng() % held.size();
                         const std::uint32_t pos = b.index.erase(held[at], key_of);
                         b.pool[pos].id = 0;
                         src.touch(b.pool[pos]);
                         free.push_back(pos);
                         held[at] = held.back();
                         held.pop_back();
                     }
                 }
             }),
             name + ": edit");
        send(name + " period " + std::to_string(period));
        ++deltas;
    }
    same_lookups(src.plain_root(), replica.plain_root(), name + ": replica");
    // A compact save and its load.
    std::string compact;
    src.save_compact_into(compact);
    auto loaded = xo::XBuffer<Book>::load(compact, cap);
    same_lookups(src.plain_root(), loaded.plain_root(), name + ": compact load");
    // The replica promoted: a clone of it takes writes as a primary.
    auto promoted = replica.clone();
    same_lookups(src.plain_root(), promoted.plain_root(), name + ": clone");
    need(promoted.edit([&](Book& b) {
             const auto key_of = Pool::key_of(b);
             for (std::size_t k = 0; k < 200 && !held.empty(); ++k) {
                 const std::uint32_t pos = b.index.erase(held.back(), key_of);
                 need(pos != Ix::npos, name + ": the promoted clone lost an id");
                 b.pool[pos].id = 0;
                 held.pop_back();
             }
             for (const std::uint64_t id : held) need(b.index.find(id, key_of) != Ix::npos, name + ": promoted lookups");
         }),
         name + ": promoted edit");
    std::printf("  %s: %zu deltas to the replica, %u ids, table %u\n", name.c_str(), deltas, src.plain_root().index.size(),
                src.plain_root().index.capacity());
}
} // namespace

int main(int argc, char** argv) {
    const std::size_t ops = argc > 1 ? std::size_t(std::strtoull(argv[1], nullptr, 10)) : std::size_t(10'000'000);
    std::printf("test_id_index\n");
    schema_case();
    shift_case();
    sizes_case();
    model_case(1, ops / 2, Kind::growing);
    model_case(2, ops / 4, Kind::reserved);
    model_case(3, ops - ops / 2 - ops / 4, Kind::full);
    books_case(4, (std::max)(ops / 50, std::size_t(1000)));
    paths_case(7);
    paths_case(8);
    std::printf("all passed\n");
    return 0;
}

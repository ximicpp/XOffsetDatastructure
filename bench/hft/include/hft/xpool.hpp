// HFT demo: the hand-written pool's layout inside one XBuffer (trading plan,
// V1b). Per book, price levels in a sorted array and orders in a slot pool
// with a free list, each level's queue a doubly linked list of slot numbers
// (the records of pool.hpp: PoolLevel, PoolOrder), all in XVectors; the
// order-reference -> slot index is in the buffer as well, so a late joiner
// gets it with the snapshot instead of rebuilding it. Index forms:
//
//   kv     key and slot per entry (12 bytes): XKeyIndex
//   slot   the slot alone (4 bytes: book << 24 | slot, plus one; 0 is empty);
//          a probe reads the key from the pool record: XSlotIndex
//   ext    no index in the buffer: a process-local IdIndex (pool.hpp), which
//          a late joiner rebuilds from the pools, as the hand-written pool's
//
// The in-buffer indexes use open addressing with linear probing and
// backward-shift deletion (no tombstones), a fixed unseeded hash (the same
// slot on every machine), and grow only past 7/8 full: they are sized up
// front for the worst day (`slots`), as a trading process sizes its state
// before the open.
//
// A Touch policy marks what an update changes, for deltas with
// XDeltaOptions::touched_only (case replica); NoTouch compiles to nothing.
#pragma once
#include <cstdint>
#include <vector>

#include "hft/apply.hpp"
#include "hft/model.hpp"
#include "hft/pool.hpp"

namespace hft {

struct XPoolBook {
    std::uint32_t instrument;
    std::int32_t free_head;   // first free slot of `pool`, -1: none
    std::uint64_t symbol;
    XVector<PoolLevel> bids;  // best last: ascending price
    XVector<PoolLevel> asks;  // best last: descending price
    XVector<PoolOrder> pool;  // slots; a free slot links the next free one through `next`
};

struct XKeyIndex {
    std::uint64_t size;
    std::uint64_t mask;
    XVector<std::uint64_t> keys;   // 0: empty (ITCH order references start at 1)
    XVector<std::uint32_t> slots;  // the order's slot in its book's pool
};

struct XSlotIndex {
    std::uint64_t size;
    std::uint64_t mask;
    XVector<std::uint32_t> refs;  // (book << 24 | slot) + 1; 0: empty
};

struct XPoolStateK {
    std::uint64_t seq;
    XVector<XPoolBook> books;
    XVector<Row> rows;
    XKeyIndex index;
};
struct XPoolStateS {
    std::uint64_t seq;
    XVector<XPoolBook> books;
    XVector<Row> rows;
    XSlotIndex index;
};
struct XPoolStateX {
    std::uint64_t seq;
    XVector<XPoolBook> books;
    XVector<Row> rows;
    XIdIndex index;
};
struct XPoolStateE {
    std::uint64_t seq;
    XVector<XPoolBook> books;
    XVector<Row> rows;
};

struct NoTouch {
    template <class T>
    void operator()(const T&) const noexcept {}
    void bytes(const void*, std::size_t) const noexcept {}
};

// Marks changes in buffer `buf` (an XBuffer<S>), for touched_only deltas.
template <class Buf>
struct BufTouch {
    Buf* buf;
    template <class T>
    void operator()(const T& v) const noexcept { buf->touch(v); }
    void bytes(const void* p, std::size_t n) const noexcept { buf->touch(p, n); }
};

inline std::size_t id_hash(std::uint64_t key, std::uint64_t mask) {
    return std::size_t((key * 0x9e3779b97f4a7c15ull) >> 20) & std::size_t(mask);
}
inline bool index_full(std::uint64_t size, std::uint64_t mask) { return (size + 1) * 8 > (mask + 1) * 7; }

// ---- kv: key and slot per entry ---------------------------------------------------
struct KeyIx {
    template <class S>
    static void reserve(S& s, std::size_t slots) {
        std::size_t cap = 16;
        while (cap < slots) cap <<= 1;
        XKeyIndex& x = s.index;
        x.keys.clear();
        x.slots.clear();
        x.keys.resize(cap, std::uint64_t(0));
        x.slots.resize(cap, std::uint32_t(0));
        x.mask = cap - 1;
        x.size = 0;
    }
    template <class S, class T>
    static void grow(S& s, const T& touch) {
        XKeyIndex& x = s.index;
        std::vector<std::uint64_t> k(x.keys.begin(), x.keys.end());
        std::vector<std::uint32_t> v(x.slots.begin(), x.slots.end());
        reserve(s, k.size() * 2);
        for (std::size_t i = 0; i < k.size(); ++i)
            if (k[i]) insert(s, k[i], 0, v[i], NoTouch{});
        touch(x);
    }
    template <class S, class T>
    static void insert(S& s, std::uint64_t key, std::uint32_t /*book*/, std::uint32_t slot, const T& touch) {
        XKeyIndex& x = s.index;
        if (index_full(x.size, x.mask)) grow(s, touch);
        std::uint64_t* keys = x.keys.data();
        const std::size_t m = std::size_t(x.mask);
        std::size_t i = id_hash(key, m);
        while (keys[i] != 0) i = (i + 1) & m;
        keys[i] = key;
        x.slots.data()[i] = slot;
        ++x.size;
        touch.bytes(&keys[i], sizeof keys[i]);
        touch.bytes(&x.slots.data()[i], sizeof(std::uint32_t));
        touch.bytes(&x.size, sizeof x.size);
    }
    template <class S>
    static std::uint32_t find(const S& s, std::uint64_t key, std::uint32_t /*book*/) {
        const XKeyIndex& x = s.index;
        const std::uint64_t* keys = x.keys.data();
        const std::size_t m = std::size_t(x.mask);
        std::size_t i = id_hash(key, m);
        while (keys[i] != key) i = (i + 1) & m;
        return x.slots.data()[i];
    }
    template <class S, class T>
    static void erase(S& s, std::uint64_t key, std::uint32_t /*book*/, const T& touch) {
        XKeyIndex& x = s.index;
        std::uint64_t* keys = x.keys.data();
        std::uint32_t* vals = x.slots.data();
        const std::size_t m = std::size_t(x.mask);
        std::size_t i = id_hash(key, m);
        while (keys[i] != key) i = (i + 1) & m;
        for (std::size_t j = i;;) {
            j = (j + 1) & m;
            if (keys[j] == 0) break;
            const std::size_t home = id_hash(keys[j], m);
            if (((j - home) & m) >= ((j - i) & m)) {
                keys[i] = keys[j];
                vals[i] = vals[j];
                touch.bytes(&keys[i], sizeof keys[i]);
                touch.bytes(&vals[i], sizeof vals[i]);
                i = j;
            }
        }
        keys[i] = 0;
        touch.bytes(&keys[i], sizeof keys[i]);
        --x.size;
        touch.bytes(&x.size, sizeof x.size);
    }
    template <class S>
    static void rebuild(S&) {}  // in the buffer: nothing to do after a late join
};

// ---- slot: the slot alone, the key read from the pool --------------------------------
struct SlotIx {
    static std::uint32_t ref(std::uint32_t book, std::uint32_t slot) { return (book << 24 | slot) + 1; }
    template <class S>
    static std::uint64_t key_of(const S& s, std::uint32_t r) {
        --r;
        return s.books.data()[r >> 24].pool.data()[r & 0xffffff].order.order_id;
    }
    template <class S>
    static void reserve(S& s, std::size_t slots) {
        std::size_t cap = 16;
        while (cap < slots) cap <<= 1;
        XSlotIndex& x = s.index;
        x.refs.clear();
        x.refs.resize(cap, std::uint32_t(0));
        x.mask = cap - 1;
        x.size = 0;
    }
    template <class S>
    static void put(S& s, std::uint64_t key, std::uint32_t r) {
        XSlotIndex& x = s.index;
        std::uint32_t* refs = x.refs.data();
        const std::size_t m = std::size_t(x.mask);
        std::size_t i = id_hash(key, m);
        while (refs[i] != 0) i = (i + 1) & m;
        refs[i] = r;
        ++x.size;
    }
    template <class S, class T>
    static void grow(S& s, const T& touch) {
        XSlotIndex& x = s.index;
        std::vector<std::uint32_t> v(x.refs.begin(), x.refs.end());
        reserve(s, v.size() * 2);
        for (std::uint32_t r : v)
            if (r) put(s, key_of(s, r), r);
        touch(x);
    }
    template <class S, class T>
    static void insert(S& s, std::uint64_t key, std::uint32_t book, std::uint32_t slot, const T& touch) {
        XSlotIndex& x = s.index;
        if (index_full(x.size, x.mask)) grow(s, touch);
        std::uint32_t* refs = x.refs.data();
        const std::size_t m = std::size_t(x.mask);
        std::size_t i = id_hash(key, m);
        while (refs[i] != 0) i = (i + 1) & m;
        refs[i] = ref(book, slot);
        ++x.size;
        touch.bytes(&refs[i], sizeof refs[i]);
        touch.bytes(&x.size, sizeof x.size);
    }
    template <class S>
    static std::uint32_t find(const S& s, std::uint64_t key, std::uint32_t book) {
        const XSlotIndex& x = s.index;
        const std::uint32_t* refs = x.refs.data();
        const std::size_t m = std::size_t(x.mask);
        const PoolOrder* pool = s.books.data()[book].pool.data();
        std::size_t i = id_hash(key, m);
        for (;; i = (i + 1) & m) {
            const std::uint32_t r = refs[i] - 1;
            // An entry of this book compares in its pool; one of another book cannot hold the key.
            if ((r >> 24) == book && pool[r & 0xffffff].order.order_id == key) return r & 0xffffff;
        }
    }
    template <class S, class T>
    static void erase(S& s, std::uint64_t key, std::uint32_t book, const T& touch) {
        XSlotIndex& x = s.index;
        std::uint32_t* refs = x.refs.data();
        const std::size_t m = std::size_t(x.mask);
        const PoolOrder* pool = s.books.data()[book].pool.data();
        std::size_t i = id_hash(key, m);
        for (;; i = (i + 1) & m) {
            const std::uint32_t r = refs[i] - 1;
            if ((r >> 24) == book && pool[r & 0xffffff].order.order_id == key) break;
        }
        for (std::size_t j = i;;) {
            j = (j + 1) & m;
            if (refs[j] == 0) break;
            const std::size_t home = id_hash(key_of(s, refs[j]), m);
            if (((j - home) & m) >= ((j - i) & m)) {
                refs[i] = refs[j];
                touch.bytes(&refs[i], sizeof refs[i]);
                i = j;
            }
        }
        refs[i] = 0;
        touch.bytes(&refs[i], sizeof refs[i]);
        --x.size;
        touch.bytes(&x.size, sizeof x.size);
    }
    template <class S>
    static void rebuild(S&) {}
};

// ---- x: the library's XIdIndex (positions book << 24 | slot) ----------------------
struct XIx {
    // The id at position r (book << 24 | slot), from any book: an erase
    // moves entries of other books.
    template <class S>
    static auto key_of(const S& s) {
        // Any position is taken (xbuffer_id_index.hpp): one outside the
        // pools gives an id no order has, so a table loaded with the full
        // check (a checkpoint, xo_pool_x19_verified) reads nothing outside.
        return [books = s.books.data(), nb = s.books.size()](std::uint32_t r) {
            const std::uint32_t b = r >> 24, i = r & 0xffffff;
            return b < nb && i < books[b].pool.size() ? books[b].pool.data()[i].order.order_id : XIdIndex::no_id;
        };
    }
    // Only this book's entries can hold the key (as SlotIx's find): another
    // book's position, or one past the pool, gives an id no order has.
    static auto key_in(std::uint32_t book, const PoolOrder* pool, std::size_t n) {
        return [book, pool, n](std::uint32_t r) {
            return (r >> 24) == book && (r & 0xffffff) < n ? pool[r & 0xffffff].order.order_id : XIdIndex::no_id;
        };
    }
    template <class S>
    static void reserve(S& s, std::size_t slots) {
        s.index.reserve(std::uint32_t(slots * 3 / 5), [](std::uint32_t) { return std::uint64_t(0); });  // SlotIx's length (0.6 load)
    }
    template <class S, class T>
    [[gnu::always_inline]] static void insert(S& s, std::uint64_t key, std::uint32_t book, std::uint32_t slot, const T&) {
        // (key_of is called only when the table grows.)
        s.index.insert(key, book << 24 | slot, [&s](std::uint32_t r) { return key_of(s)(r); });
    }
    template <class S>
    [[gnu::always_inline]] static std::uint32_t find(const S& s, std::uint64_t key, std::uint32_t book) {
        const auto& pool = s.books.data()[book].pool;
        return s.index.find(key, key_in(book, pool.data(), pool.size())) & 0xffffff;
    }
    template <class S, class T>
    static void erase(S& s, std::uint64_t key, std::uint32_t book, const T&) {
        const PoolOrder* pool = s.books.data()[book].pool.data();
        const std::size_t n = s.books.data()[book].pool.size();
        (void)s.index.erase(key, key_of(s), [book, pool, n](std::uint32_t r, std::uint64_t k) {
            return (r >> 24) == book && (r & 0xffffff) < n && pool[r & 0xffffff].order.order_id == k;
        });
    }
    template <class S>
    static void rebuild(S&) {}
};

// ---- ext: a process-local IdIndex outside the buffer ---------------------------------
struct ExtIx {
    IdIndex ids{1 << 18};  // as the hand-written pool's
    template <class S>
    void reserve(S&, std::size_t) {}
    template <class S, class T>
    void insert(S&, std::uint64_t key, std::uint32_t, std::uint32_t slot, const T&) { ids.insert(key) = slot; }
    template <class S>
    std::uint32_t find(const S&, std::uint64_t key, std::uint32_t) const { return ids.find(key); }
    template <class S, class T>
    void erase(S&, std::uint64_t key, std::uint32_t, const T&) { ids.erase(key); }
    // After a late join: walk every level's queue.
    template <class S>
    void rebuild(const S& s) {
        ids.clear();
        for (std::size_t bi = 0; bi < s.books.size(); ++bi) {
            const XPoolBook& b = s.books[bi];
            const PoolOrder* pool = b.pool.data();
            for (const auto* lv : {&b.bids, &b.asks})
                for (std::size_t li = 0; li < lv->size(); ++li)
                    for (std::int32_t o = (*lv)[li].head; o >= 0; o = pool[o].next)
                        ids.insert(pool[o].order.order_id) = std::uint32_t(o);
        }
    }
};

// The state service on an XPoolState*: `Ix` is KeyIx, SlotIx or ExtIx (whose
// state is the IdIndex it holds).
template <class S, class Ix>
struct XPoolApplier {
    Ix ix;
    std::vector<std::int32_t> book_of;  // by instrument, -1: no book (process-local, rebuilt after a join)

    void index(const S& s) {
        book_of.assign(s.rows.size(), -1);
        for (std::size_t i = 0; i < s.books.size(); ++i) book_of[s.books[i].instrument] = std::int32_t(i);
    }

    void init(S& s, const std::vector<std::uint64_t>& symbols, const std::vector<std::uint32_t>& instruments,
              std::size_t index_slots) {
        s.seq = 0;
        s.rows.resize(symbols.size());
        for (std::size_t i = 0; i < symbols.size(); ++i) {
            Row& r = s.rows[i];
            r = Row{};
            r.symbol = symbols[i];
            r.instrument = std::uint32_t(i);
        }
        s.books.reserve(instruments.size());
        for (auto ins : instruments) {
            XPoolBook& b = s.books.emplace_back();
            b.instrument = ins;
            b.free_head = -1;
            b.symbol = symbols[ins];
            b.pool.reserve(kPoolOrders);
            b.bids.reserve(kPoolLevels);
            b.asks.reserve(kPoolLevels);
        }
        ix.reserve(s, index_slots);
        index(s);
    }

    template <class T = NoTouch>
    void apply(S& s, const Update& u, const T& touch = {}) {
        Row& r = s.rows[u.instrument];
        update_row(r, u);
        const std::int32_t bi = book_of[u.instrument];
        if (bi >= 0 && u.action != 'T') {
            XPoolBook& b = s.books[std::size_t(bi)];
            apply_book(s, b, std::uint32_t(bi), u, touch);
            r.best_bid = b.bids.size() ? b.bids.back().price : 0;
            r.best_ask = b.asks.size() ? b.asks.back().price : 0;
        }
        touch(r);
        s.seq = u.seq;
        touch.bytes(&s.seq, sizeof s.seq);
    }

    template <class T>
    void apply_book(S& s, XPoolBook& b, std::uint32_t bi, const Update& u, const T& touch) {
        const Order& o = u.order;
        const bool bid = o.side == 'B';
        XVector<PoolLevel>& lv = bid ? b.bids : b.asks;
        long li = find_level(lv, o.price, bid);
        if (u.action == 'A') {
            if (li < 0) {
                li = ~li;
                lv.insert(lv.begin() + li, PoolLevel{o.price, 0, 0, -1, -1, 0});
                touch(lv);  // the levels behind it moved (and the array may have)
            }
            std::int32_t sl;
            if (b.free_head >= 0) {
                sl = b.free_head;
                b.free_head = b.pool.data()[sl].next;
            } else {
                sl = std::int32_t(b.pool.size());
                const auto* before = b.pool.data();
                b.pool.emplace_back();
                if (b.pool.data() != before) touch(b.pool);  // the pool moved: all of it
                else touch.bytes(&b.pool, sizeof b.pool);     // its size
            }
            touch.bytes(&b.free_head, sizeof b.free_head);
            PoolOrder* pool = b.pool.data();
            PoolLevel& L = lv[std::size_t(li)];
            pool[sl] = PoolOrder{o, -1, L.tail};
            touch(pool[sl]);
            if (L.tail >= 0) {
                pool[L.tail].next = sl;
                touch.bytes(&pool[L.tail].next, sizeof(std::int32_t));
            } else {
                L.head = sl;
            }
            L.tail = sl;
            L.qty += o.qty;
            ++L.count;
            touch(L);
            ix.insert(s, o.order_id, bi, std::uint32_t(sl), touch);
            return;
        }
        const auto sl = std::int32_t(ix.find(s, o.order_id, bi));
        PoolLevel& L = lv[std::size_t(li)];
        PoolOrder* pool = b.pool.data();
        PoolOrder& po = pool[sl];
        L.qty -= o.qty;
        if (!(u.flags & kRemovesOrder)) {
            po.order.qty -= o.qty;
            touch(po.order.qty);
            touch(L);
            return;
        }
        if (po.prev >= 0) {
            pool[po.prev].next = po.next;
            touch.bytes(&pool[po.prev].next, sizeof(std::int32_t));
        } else {
            L.head = po.next;
        }
        if (po.next >= 0) {
            pool[po.next].prev = po.prev;
            touch.bytes(&pool[po.next].prev, sizeof(std::int32_t));
        } else {
            L.tail = po.prev;
        }
        po.next = b.free_head;
        touch.bytes(&po.next, sizeof po.next);
        b.free_head = sl;
        touch.bytes(&b.free_head, sizeof b.free_head);
        ix.erase(s, o.order_id, bi, touch);
        if (--L.count == 0) {
            lv.erase(lv.begin() + li);
            touch(lv);
        } else {
            touch(L);
        }
    }

    // After a late join: the instrument -> book table, and the index when it is
    // outside the buffer.
    void ready(const S& s) {
        index(s);
        ix.rebuild(s);
    }
};

template <class S>
std::uint64_t digest_xpool(const S& s) {
    std::uint64_t h = mix(1469598103934665603ull, s.seq);
    for (std::size_t bi = 0; bi < s.books.size(); ++bi) {
        const XPoolBook& b = s.books[bi];
        const PoolOrder* pool = b.pool.data();
        h = mix(mix(h, b.instrument), b.symbol);
        for (const auto* lv : {&b.bids, &b.asks}) {
            h = mix(h, lv->size());
            for (long i = long(lv->size()) - 1; i >= 0; --i) {
                const PoolLevel& L = (*lv)[std::size_t(i)];
                h = mix(mix(mix(h, std::uint64_t(L.price)), L.qty), L.count);
                for (std::int32_t o = L.head; o >= 0; o = pool[o].next) h = digest_order(h, pool[o].order);
            }
        }
    }
    for (std::size_t i = 0; i < s.rows.size(); ++i) h = digest_row(h, s.rows[i]);
    return h;
}

}  // namespace hft

XBUFFER_RECORD(hft::PoolOrder, order, next, prev)
XBUFFER_RECORD(hft::PoolLevel, price, qty, count, head, tail, pad)
XBUFFER_RECORD(hft::XPoolBook, instrument, free_head, symbol, bids, asks, pool)
XBUFFER_RECORD(hft::XKeyIndex, size, mask, keys, slots)
XBUFFER_RECORD(hft::XSlotIndex, size, mask, refs)
XBUFFER_RECORD(hft::XPoolStateK, seq, books, rows, index)
XBUFFER_RECORD(hft::XPoolStateS, seq, books, rows, index)
XBUFFER_RECORD(hft::XPoolStateE, seq, books, rows)
XBUFFER_RECORD(hft::XPoolStateX, seq, books, rows, index)
XBUFFER_REGISTER_SCHEMA_NAME(hft::XPoolStateK, "hft.XPoolStateK.v1")
XBUFFER_REGISTER_SCHEMA_NAME(hft::XPoolStateS, "hft.XPoolStateS.v1")
XBUFFER_REGISTER_SCHEMA_NAME(hft::XPoolStateE, "hft.XPoolStateE.v1")
XBUFFER_REGISTER_SCHEMA_NAME(hft::XPoolStateX, "hft.XPoolStateX.v1")

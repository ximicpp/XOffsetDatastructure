#pragma once
// XIdIndex: an index from a 64-bit id to a position in a pool the user keeps
// (for example the slot of an order in an XVector<Order>), stored in the
// buffer next to the pool, so a replica, a late joiner and a clone have it
// without rebuilding it. Experimental (docs/USER_GUIDE.md section 9, "Id index").
//
// It is a record of the library, not a container kind: an XVector of
// entries and two counters, so validation, compact saves, deltas, clones and
// the schema hash take the paths of any record. The hash function is part of
// the wire content (both ends must agree on it, or every lookup misses), so
// the schema hash names it: a different hash function will be a different
// type (XIdIndex2), which a handshake refuses.
//
// Open addressing with linear probing and backward-shift deletion (no
// tombstones). An entry holds a position plus one; 0 is empty, so all-zero
// bytes are an empty table and positions run from 0 to 0xFFFFFFFE. The
// entries hold positions only: a probe compares the id through key_of(pos),
// which reads it from the pool record. The home entry of an id in a table of
// 2^b entries is the top b bits of id * 0x9e3779b97f4a7c15.
//
// Any bytes are safe to use: the table length is read from the vector (a
// length that is not a power of two uses its largest power of two below, and
// a table of fewer than 2 entries holds nothing), a probe takes at most that
// many steps, and count_ is never trusted for an index. A found position may
// be any value, so key_of must take any pos (for example pos < pool.size() ?
// pool[pos].id : no_id); content from a link that is not trusted is rebuilt
// locally (rebuild).
//
// The index touches what it writes, for deltas with
// XDeltaOptions::touched_only (docs/DELTA_SYNC.md): an insert one entry, an
// erase the entries it shifts, a growth the whole table.

#include "xbuffer.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace xbuffer {
    struct XIdIndex {
        // "No position": find and erase of an id that is absent.
        static constexpr std::uint32_t npos = 0xFFFFFFFFu;
        // The one id the index never holds: find of it returns npos, so
        // find's key_of may return it for a pos that cannot hold the id.
        static constexpr std::uint64_t no_id = ~std::uint64_t(0);
        // The hash multiplier (part of the wire content, see above).
        static constexpr std::uint64_t multiplier = 0x9e3779b97f4a7c15ull;
        // The shortest table a growth or reserve makes.
        static constexpr std::uint32_t min_capacity = 16;

        XVector<std::uint32_t> table_;  // length a power of two; an entry holds pos + 1, 0 is empty
        std::uint32_t count_;           // ids held
        std::uint32_t reserved_;        // 0

        // The position of id, or npos. key_of(pos) returns the id of the
        // pool record at pos (any pos: see above). For a pos that cannot hold
        // this id key_of may return no_id instead, a filter that costs one
        // comparison (one book's lookup in a pool of many books).
        template <class KeyOf>
        XBUFFER_DETAIL_INLINE std::uint32_t find(std::uint64_t id, KeyOf&& key_of) const noexcept {
            const std::uint32_t* const t = table_.data();
            const std::uint64_t len = table_.size();
            if (len < 2 || id == no_id) [[unlikely]] return npos;
            const unsigned sh = shift_of(len);
            const std::size_t mask = std::size_t(~std::uint64_t(0) >> sh);
            const std::size_t start = home(id, sh);
            std::size_t i = start;
            do {
                const std::uint32_t e = t[i];
                if (e == 0) return npos;
                if (key_of(e - 1u) == id) return e - 1u;
                i = (i + 1) & mask;
            } while (i != start);
            return npos;
        }

        // Adds id -> pos; the id must be absent and not no_id (debug builds
        // assert both).
        // Past 7/8 load it grows: twice the length and every id placed again,
        // a stall that reserve(n, key_of) before the busy hours avoids. A
        // buffer out of room (without exceptions: the operation's failure is
        // recorded) leaves the index as it was.
        template <class KeyOf>
        XBUFFER_DETAIL_INLINE void insert(std::uint64_t id, std::uint32_t pos, KeyOf&& key_of) {
            assert(pos != npos && "XIdIndex::insert: pos 0xFFFFFFFF is npos");
            assert(id != no_id && "XIdIndex::insert: the id ~0 is no_id");
            assert(find(id, key_of) == npos && "XIdIndex::insert: the id is present");
            if (!place(id, pos)) [[unlikely]] grow_and_place(id, pos, key_of);
        }
        // insert without growing: false (and nothing changed) when the
        // insert would grow the table.
        template <class KeyOf>
        bool try_insert(std::uint64_t id, std::uint32_t pos, KeyOf&& key_of) noexcept {
            assert(pos != npos && "XIdIndex::try_insert: pos 0xFFFFFFFF is npos");
            assert(id != no_id && "XIdIndex::try_insert: the id ~0 is no_id");
            assert(find(id, key_of) == npos && "XIdIndex::try_insert: the id is present");
            (void)key_of;
            return place(id, pos);
        }

        // Removes id: its position, or npos when it is absent. The entries
        // after it in its cluster move back one by one (no tombstones), each
        // to a place no further from its home, which key_of tells: here
        // key_of must return the id at every pos the index holds (no
        // filter). The search for id asks holds(pos, id), by default
        // key_of(pos) == id; a holds that rejects a pos that cannot hold the
        // id first (another book's) is the cheap filter of find.
        template <class KeyOf>
        std::uint32_t erase(std::uint64_t id, KeyOf&& key_of) noexcept {
            return erase(id, key_of, [&key_of](std::uint32_t p, std::uint64_t x) { return key_of(p) == x; });
        }
        template <class KeyOf, class Holds>
        std::uint32_t erase(std::uint64_t id, KeyOf&& key_of, Holds&& holds) noexcept {
            std::uint32_t* const t = table_.data();
            const std::uint64_t len = table_.size();
            if (len < 2) [[unlikely]] return npos;
            const unsigned sh = shift_of(len);
            const std::size_t mask = std::size_t(~std::uint64_t(0) >> sh);
            const std::size_t start = home(id, sh);
            std::size_t i = start;
            for (;;) {
                const std::uint32_t e = t[i];
                if (e == 0) return npos;
                if (holds(e - 1u, id)) break;
                i = (i + 1) & mask;
                if (i == start) return npos;
            }
            const std::uint32_t pos = t[i] - 1u;
            const std::size_t first = i;
            // The hole at i takes each later entry of the cluster whose home
            // is not between i and it; a table without an empty entry (any
            // bytes) stops after one turn.
            for (std::size_t j = (i + 1) & mask; j != first; j = (j + 1) & mask) {
                const std::uint32_t e = t[j];
                if (e == 0) break;
                const std::size_t h = home(key_of(e - 1u), sh);
                if (((j - h) & mask) >= ((j - i) & mask)) {
                    t[i] = e;
                    i = j;
                }
            }
            t[i] = 0;
            --count_;  // (a count from any bytes may wrap: the next insert then grows and counts again)
            touch_entries(first, i, mask);
            return pos;
        }

        // Makes room for n ids at 0.6 load or below without growing: the
        // table length becomes at least bit_ceil(ceil(n / 0.6)), and every id
        // held is placed again (key_of is not called on an empty index).
        template <class KeyOf>
        void reserve(std::uint32_t n, KeyOf&& key_of) {
            const std::uint64_t len = length_for(n);
            if (len <= std::bit_floor(std::uint64_t(table_.size()))) return;
            rehash(len, key_of);
        }

        // Empties the index; the table keeps its length.
        void clear() noexcept {
            if (!table_.empty()) std::memset(table_.data(), 0, table_.size() * sizeof(std::uint32_t));
            count_ = 0;
            touch_all();
        }

        // Rebuilds from the pool: every pos below pool_size for which
        // live(pos) holds goes in under key_of(pos). For content from a link
        // that is not trusted (the table and the counter are then this
        // process's own), and after a change of the pool that the index did
        // not follow. The table keeps its length unless the ids need more.
        template <class KeyOf, class Live>
        void rebuild(std::uint32_t pool_size, KeyOf&& key_of, Live&& live) {
            std::uint32_t live_count = 0;
            for (std::uint32_t p = 0; p < pool_size; ++p)
                if (live(p)) ++live_count;
            const std::uint64_t want = length_for(live_count);
            const std::uint64_t have = std::bit_floor(std::uint64_t(table_.size()));
            if (have < want || have != table_.size()) table_.assign(std::size_t((std::max)(have, want)), 0u);
            // (Zeroed again: a buffer without room left the old table.)
            if (!table_.empty()) std::memset(table_.data(), 0, table_.size() * sizeof(std::uint32_t));
            count_ = 0;
            for (std::uint32_t p = 0; p < pool_size; ++p)
                if (live(p)) (void)place_quiet(key_of(p), p);
            touch_all();
        }

        // Ids held (as counted by this index).
        std::uint32_t size() const noexcept { return count_; }
        bool empty() const noexcept { return count_ == 0; }
        // The table length.
        std::uint32_t capacity() const noexcept { return static_cast<std::uint32_t>(table_.size()); }

    private:
        // For a length of 2^b..2^(b+1)-1 entries (b >= 1): 64 - b, so that
        // ~0 >> shift is the mask 2^b - 1 and the top b bits of a hash are
        // hash >> shift.
        static unsigned shift_of(std::uint64_t len) noexcept {
            return static_cast<unsigned>(std::countl_zero(len)) + 1u;
        }
        static constexpr std::size_t home(std::uint64_t id, unsigned sh) noexcept {
            return std::size_t((id * multiplier) >> sh);
        }
        // bit_ceil(ceil(n / 0.6)), at least min_capacity.
        static constexpr std::uint64_t length_for(std::uint32_t n) noexcept {
            const std::uint64_t want = (std::uint64_t(n) * 5u + 2u) / 3u;
            return (std::max)(std::uint64_t(min_capacity), std::bit_ceil(want));
        }

        // Puts id -> pos in the first empty entry from its home and touches
        // it; false (nothing changed) when the table is shorter than 2
        // entries, holds 7/8 of its power of two (the load limit; at least
        // one entry stays empty), or has no empty entry (any bytes).
        XBUFFER_DETAIL_INLINE bool place(std::uint64_t id, std::uint32_t pos) noexcept {
            std::uint32_t* const t = table_.data();
            const std::uint64_t len = table_.size();
            if (len < 2) [[unlikely]] return false;
            const unsigned sh = shift_of(len);
            const std::size_t mask = std::size_t(~std::uint64_t(0) >> sh);
            if (count_ >= mask - (mask >> 3)) [[unlikely]] return false;
            const std::size_t start = home(id, sh);
            std::size_t i = start;
            do {
                if (t[i] == 0) {
                    t[i] = pos + 1u;
                    ++count_;
                    touch_entries(i, i, mask);
                    return true;
                }
                i = (i + 1) & mask;
            } while (i != start);
            return false;
        }
        // place without the load limit and without a touch (a rehash and a
        // rebuild touch the whole table once).
        std::size_t place_quiet(std::uint64_t id, std::uint32_t pos) noexcept {
            std::uint32_t* const t = table_.data();
            const std::uint64_t len = table_.size();
            if (len < 2) [[unlikely]] return std::size_t(-1);
            const unsigned sh = shift_of(len);
            const std::size_t mask = std::size_t(~std::uint64_t(0) >> sh);
            const std::size_t start = home(id, sh);
            std::size_t i = start;
            do {
                if (t[i] == 0) {
                    t[i] = pos + 1u;
                    ++count_;
                    return i;
                }
                i = (i + 1) & mask;
            } while (i != start);
            return std::size_t(-1);
        }

        template <class KeyOf>
        XBUFFER_DETAIL_NOINLINE void grow_and_place(std::uint64_t id, std::uint32_t pos, KeyOf& key_of) {
            const std::uint64_t len = std::bit_floor(std::uint64_t(table_.size()));
            const std::uint64_t to = len < min_capacity ? min_capacity : len * 2u;
            rehash(to, key_of);
            if (place(id, pos)) [[likely]] return;
            // A buffer without room left the old table: an empty entry
            // still takes the id, past the load limit.
            const std::size_t i = place_quiet(id, pos);
            if (i != std::size_t(-1)) touch_entries(i, i, ~std::size_t(0));
        }

        // A table of to entries (a power of two) holding the same ids.
        template <class KeyOf>
        void rehash(std::uint64_t to, KeyOf& key_of) {
            if (to > std::uint64_t(npos)) [[unlikely]] return;
            std::vector<std::uint32_t> old;
            old.reserve(count_ < table_.size() ? count_ : table_.size());
            for (const std::uint32_t e : table_)
                if (e != 0) old.push_back(e);
            table_.assign(std::size_t(to), 0u);
            if (table_.size() != to) [[unlikely]] return;  // no room: as it was
            count_ = 0;
            for (const std::uint32_t e : old) (void)place_quiet(key_of(e - 1u), e - 1u);
            touch_all();
        }

        // Touches entries first..last (inclusive, mod mask + 1) and count_,
        // when the buffer keeps a touch log: one lookup of the buffer, and
        // the rest out of line.
        XBUFFER_DETAIL_INLINE void touch_entries(std::size_t first, std::size_t last, std::size_t mask) noexcept {
            if (XBufferCore* const core = detail::DeltaAccess::touch_owner(this)) [[unlikely]]
                touch_entries_into(*core, first, last, mask);
        }
        XBUFFER_DETAIL_NOINLINE void touch_entries_into(XBufferCore& core, std::size_t first, std::size_t last,
                                                        std::size_t mask) noexcept {
            const std::uint32_t* const t = table_.data();
            if (first <= last) {
                detail::DeltaAccess::touch_owned(core, t + first, (last - first + 1) * sizeof(std::uint32_t));
            } else {
                detail::DeltaAccess::touch_owned(core, t + first, (mask + 1 - first) * sizeof(std::uint32_t));
                detail::DeltaAccess::touch_owned(core, t, (last + 1) * sizeof(std::uint32_t));
            }
            detail::DeltaAccess::touch_owned(core, &count_, sizeof count_);
        }
        void touch_all() noexcept {
            if (XBufferCore* const core = detail::DeltaAccess::touch_owner(this))
                detail::DeltaAccess::touch_owned_value(*core, *this);
        }
    };
} // namespace xbuffer

namespace xbuffer::schema {
    namespace describe_detail {
        struct id_index_fields {
            using C = XIdIndex;
            XBUFFER_SCHEMA_DETAIL_NAMED_FIELD(C, table_)
            XBUFFER_SCHEMA_DETAIL_NAMED_FIELD(C, count_)
            XBUFFER_SCHEMA_DETAIL_NAMED_FIELD(C, reserved_)
        };
    } // namespace describe_detail
    template <> struct description<XIdIndex>
        : describe_detail::record<XIdIndex, true, describe_detail::bases<>,
              describe_detail::id_index_fields::field_table_,
              describe_detail::id_index_fields::field_count_,
              describe_detail::id_index_fields::field_reserved_> {};
} // namespace xbuffer::schema

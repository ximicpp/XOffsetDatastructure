// Trading demo: the shard state and what changes it, shared by every process
// (examples/trading/trading_schema.hpp is the schema; the book logic is the
// one of examples/trading/trading_state.cpp, the plan's E1).
//
//   - Exchange: a synthetic exchange (the gateway's source), deterministic for
//     a seed. It also keeps the demo's check value `ref`: a hash of the set of
//     resting orders, which every feed packet carries, so any state built from
//     the feed can be compared with the exchange at that packet.
//   - Packet: one period's messages as fixed-size message batches.
//   - StateWriter: the one thread that changes the shard state: the primary,
//     a replica that replays the feed, and the replay tool.
//   - digest(): what the state says (queues in order), for replicas;
//     order_set(): the resting orders as a set, for the exchange's `ref`.
#ifndef TD_BOOK_HPP
#define TD_BOOK_HPP

#include "trading/trading_schema.hpp"
#if TD_SCHEMA_V2
#include "td/schema_v2.hpp"
#endif
#include "xbuffer_fixed_message.hpp"
#include "td/protocol.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace td {

using namespace xbuffer;
using trading::Book;
using trading::Fill;
using trading::kBuy;
using trading::kSell;
using trading::Level;
using trading::Order;
using trading::OrderUpdate;
using trading::Slot;

// The state's schema version this program is built with: 1, the schema of
// examples/trading; 2 (TD_SCHEMA_V2=1: td_state_v2), include/td/schema_v2.hpp.
#if TD_SCHEMA_V2
constexpr int kSchemaVersion = 2;
using v2::Quote;
using v2::ShardState;
#else
constexpr int kSchemaVersion = 1;
using trading::Quote;
using trading::ShardState;
#endif

// ---- Sizes: the worst day, reserved before the open ---------------------------

constexpr std::uint32_t kBooks = 8;
constexpr std::uint32_t kSlotsPerBook = 2048;  // resting orders a book can hold
constexpr std::uint32_t kLevelsPerSide = 64;
constexpr std::uint32_t kIndexIds = kBooks * kSlotsPerBook;
constexpr std::size_t kStateLimit = std::size_t(64) << 20;  // a state buffer never grows past this
static_assert(kBooks < 256 && kSlotsPerBook <= (1u << 24), "positions are book << 24 | slot");

inline const char* const kSymbols[kBooks] = {"ACME", "BOLT", "CRUX", "DYNA", "EPIC", "FLUX", "GLOW", "HALO"};

// Every state buffer of the demo (primary, replica, standby, subscriber,
// checkpoint) has this limit; the primary's reservation means it does not grow.
inline MaximumCapacity state_capacity() { return maximum_capacity(kStateLimit).with_growth(XGrowPolicy::Automatic); }

// ---- Reading the state ---------------------------------------------------------------

inline std::uint32_t pack(std::uint32_t book, std::int32_t slot) { return book << 24 | std::uint32_t(slot); }

// The order id at an index position. The index trusts none of its bytes and
// may ask about any position: XIdIndex::no_id where no order can be.
inline std::uint64_t order_id_at(const ShardState& s, std::uint32_t pos) {
    const std::uint32_t book = pos >> 24, slot = pos & 0xFFFFFFu;
    if (book >= s.books.size()) return XIdIndex::no_id;
    const XVector<Slot>& pool = s.books[book].pool;
    return slot < pool.size() ? pool[slot].order.order_id : XIdIndex::no_id;
}

inline auto key_of(const ShardState& s) {
    return [&s](std::uint32_t pos) { return order_id_at(s, pos); };
}

inline const Order* find_order(const ShardState& s, std::uint64_t id) {
    const std::uint32_t pos = s.orders.find(id, key_of(s));
    if (pos == XIdIndex::npos) return nullptr;
    return &s.books[pos >> 24].pool[pos & 0xFFFFFFu].order;
}

// The level at `price` (bids ascending, asks descending: the best is last),
// or ~ the place it goes.
inline long find_level(const XVector<Level>& lv, std::int64_t price, bool bid) {
    long lo = 0, hi = long(lv.size());
    while (lo < hi) {
        const long mid = lo + (hi - lo) / 2;
        const std::int64_t p = lv[std::uint32_t(mid)].price;
        if (p == price) return mid;
        if (bid ? p < price : p > price) lo = mid + 1;
        else hi = mid;
    }
    return ~lo;
}

inline std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    h = (h ^ v) * 0x100000001b3ull;
    return h ^ (h >> 29);
}

// What the state says (sequence, quotes, every level and every queue in
// order), not its bytes: a compact wire has other bytes for the same state.
// Replicas, checkpoints and readers are compared by it.
inline std::uint64_t digest(const ShardState& s) {
    std::uint64_t h = mix(0xcbf29ce484222325ull, s.seq);
    for (std::uint32_t b = 0; b < s.books.size() && b < s.quotes.size(); ++b) {
        const Quote& q = s.quotes[b];
        h = mix(mix(mix(mix(h, std::uint64_t(q.bid_price)), q.bid_qty), std::uint64_t(q.ask_price)), q.ask_qty);
        h = mix(mix(mix(h, std::uint64_t(q.last_price)), q.volume), q.orders);
        const Book& book = s.books[b];
        const XVector<Slot>& pool = book.pool;
        for (const XVector<Level>* lv : {&book.bids, &book.asks}) {
            h = mix(h, lv->size());
            for (const Level& L : *lv) {
                h = mix(mix(mix(h, std::uint64_t(L.price)), L.qty), L.count);
                std::size_t steps = 0;  // bounded: a queue holds at most the pool
                for (std::int32_t o = L.head; o >= 0 && std::size_t(o) < pool.size() && steps++ < pool.size();
                     o = pool[std::uint32_t(o)].next)
                    h = mix(mix(h, pool[std::uint32_t(o)].order.order_id), pool[std::uint32_t(o)].order.qty);
            }
        }
    }
    return mix(h, s.orders.size());
}

// One resting order's share of the order-set hash.
inline std::uint64_t order_hash(std::uint64_t id, std::uint32_t instrument, std::uint8_t side, std::int64_t price,
                                std::uint32_t qty) {
    std::uint64_t h = mix(mix(mix(mix(mix(0x9e3779b97f4a7c15ull, id), instrument), side), std::uint64_t(price)), qty);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

// The resting orders as a set: the sum of order_hash over them, whatever
// their order in the books. The exchange keeps the same sum (`ref`).
inline std::uint64_t order_set(const ShardState& s) {
    std::uint64_t sum = 0;
    for (const Book& book : s.books)
        for (const Slot& slot : book.pool)
            if (slot.order.order_id != 0)
                sum += order_hash(slot.order.order_id, slot.order.instrument, slot.order.side, slot.order.price,
                                  slot.order.qty);
    return sum;
}

// Version 2's field is checked on its own: digest() reads only the fields
// both versions have, so the digests of a version-1 and a version-2 process
// holding the same state are equal.
#if TD_SCHEMA_V2
// The executions the quotes counted (Quote::trades).
inline std::uint64_t trades(const ShardState& s) {
    std::uint64_t n = 0;
    for (const Quote& q : s.quotes) n += q.trades;
    return n;
}
#else
// A version-1 program never reads its spare bytes; the demo counts the quotes
// whose spare bytes are not all zero only to show that a version-1 replica of
// a version-2 primary holds version 2's field there.
inline std::uint64_t quotes_with_spare_bytes(const ShardState& s) {
    std::uint64_t n = 0;
    for (const Quote& q : s.quotes)
        for (std::uint8_t b : q.spare.bytes)
            if (b != 0) {
                ++n;
                break;
            }
    return n;
}
#endif

// ---- A synthetic exchange -------------------------------------------------------------

struct ExchangeEvent {
    char type;  // 'A' new order, 'X' cancel, 'E' execution
    std::uint64_t order_id;
    std::uint32_t instrument;
    std::uint8_t side;
    std::int64_t price;
    std::uint32_t qty;  // added, cancelled or executed
};

// New orders a few ticks from each book's mid price, cancels and executions of
// resting orders (all of one, or a part). Adds are likelier below `target`
// resting orders and rarer above it, so a long session stays near it.
class Exchange {
public:
    explicit Exchange(std::uint64_t seed, std::size_t target) : rng_(seed), target_(target) {}

    std::vector<ExchangeEvent> events(std::size_t n, bool adds_only = false) {
        std::vector<ExchangeEvent> out;
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t r = rng_() % 100;
            const std::uint64_t add_below = resting_.size() < target_ ? 55 : 35;
            if (adds_only || resting_.empty() || r < add_below) out.push_back(add());
            else out.push_back(reduce(r < add_below + (100 - add_below) / 2 ? 'X' : 'E'));
        }
        return out;
    }

    std::size_t resting() const { return resting_.size(); }
    std::uint64_t ref() const { return ref_; }

private:
    struct Resting {
        std::uint64_t order_id;
        std::uint32_t instrument;
        std::uint8_t side;
        std::int64_t price;
        std::uint32_t qty;
    };
    static std::uint64_t hash_of(const Resting& o) { return order_hash(o.order_id, o.instrument, o.side, o.price, o.qty); }

    ExchangeEvent add() {
        const auto ins = std::uint32_t(rng_() % kBooks);
        const std::uint8_t side = rng_() % 2 ? kBuy : kSell;
        const std::int64_t mid = 10000 + 2500 * std::int64_t(ins);
        const std::int64_t away = 1 + std::int64_t(rng_() % 20);
        const Resting o{next_id_++, ins, side, side == kBuy ? mid - away : mid + away,
                        std::uint32_t(100 * (1 + rng_() % 10))};
        resting_.push_back(o);
        ref_ += hash_of(o);
        return {'A', o.order_id, o.instrument, o.side, o.price, o.qty};
    }
    ExchangeEvent reduce(char type) {
        const auto at = std::size_t(rng_() % resting_.size());
        Resting& o = resting_[at];
        const std::uint32_t qty =
            (rng_() % 2 || o.qty <= 100) ? o.qty : 100 * std::uint32_t(1 + rng_() % (o.qty / 100 - 1));
        const ExchangeEvent e{type, o.order_id, o.instrument, o.side, o.price, qty};
        ref_ -= hash_of(o);
        o.qty -= qty;
        if (o.qty == 0) {
            resting_[at] = resting_.back();
            resting_.pop_back();
        } else {
            ref_ += hash_of(o);
        }
        return e;
    }

    std::mt19937_64 rng_;
    std::size_t target_;
    std::uint64_t next_id_ = 1000001;
    std::uint64_t ref_ = 0;
    std::vector<Resting> resting_;
};

// ---- Packets: a period's messages as fixed-size message batches ----------------------

// The body of a feed frame: FeedHead, then a run of batches, each preceded by
// its size (u64) and padded to 8 bytes, the consecutive messages of one type
// in one batch. The primary reads the records where they arrived.
inline std::string make_packet(FeedHead head, std::uint64_t& seq, const std::vector<ExchangeEvent>& events) {
    std::string body(sizeof head, '\0');
    std::vector<OrderUpdate> updates;
    std::vector<Fill> fills;
    auto flush = [&body](const auto& records) {
        using T = typename std::decay_t<decltype(records)>::value_type;
        if (records.empty()) return;
        const std::size_t bytes = fixed_batch_bytes<T>(std::uint32_t(records.size()));
        const std::uint64_t size = bytes;
        body.append(reinterpret_cast<const char*>(&size), 8);
        const std::size_t at = body.size();
        body.resize(at + (bytes + 7) / 8 * 8, '\0');
        (void)write_fixed_batch<T>(std::span<std::byte>(reinterpret_cast<std::byte*>(body.data() + at), bytes),
                                   std::span<const T>(records));
    };
    head.first_seq = seq + 1;
    for (const ExchangeEvent& e : events) {
        ++seq;
        if (e.type == 'E') {
            flush(updates);
            updates.clear();
            fills.push_back(Fill{seq, e.order_id, e.price, e.qty, 0});
            continue;
        }
        flush(fills);
        fills.clear();
        OrderUpdate u{};
        u.seq = seq;
        u.action = std::uint8_t(e.type);
        u.order.order_id = e.order_id;
        u.order.qty = e.qty;
        if (e.type == 'A') {
            u.order.price = e.price;
            u.order.instrument = e.instrument;
            u.order.side = e.side;
        }
        updates.push_back(u);
    }
    flush(updates);
    flush(fills);
    head.last_seq = seq;
    head.messages = std::uint32_t(events.size());
    std::memcpy(body.data(), &head, sizeof head);
    return body;
}

// f(batch) for each batch of a packet's body (after its FeedHead); false
// when the body is cut short or misaligned.
template <class F>
bool for_each_batch(std::span<const std::byte> batches, F&& f) {
    if (reinterpret_cast<std::uintptr_t>(batches.data()) % 8 != 0) return false;
    std::size_t at = 0;
    while (batches.size() - at >= 8) {
        std::uint64_t bytes;
        std::memcpy(&bytes, batches.data() + at, 8);
        const std::uint64_t padded = (bytes + 7) / 8 * 8;
        if (padded > batches.size() - at - 8) return false;
        f(batches.subspan(at + 8, std::size_t(bytes)));
        at += 8 + std::size_t(padded);
    }
    return at == batches.size();
}

// ---- The state's one writer ------------------------------------------------------------

class StateWriter {
public:
    // Before the open: the shard's buffer with every pool, every level array
    // and the index sized for the worst day, so the session never grows them
    // (a growth is a stall, and the index would place every id again); then
    // every page made resident (prefault), so the session takes no page fault.
    static XBuffer<ShardState> open_state(std::uint32_t shard) {
        auto buf = XBuffer<ShardState>::create(std::size_t(2) << 20, state_capacity());
        (void)buf.edit([&](ShardState& s) {
            s.shard = shard;
            s.quotes.reserve(kBooks);
            s.books.reserve(kBooks);
            for (std::uint32_t b = 0; b < kBooks; ++b) {
                Quote& q = s.quotes.emplace_back();
                std::memcpy(q.symbol, kSymbols[b], std::strlen(kSymbols[b]));
                q.instrument = b;
                Book& book = s.books.emplace_back();
                book.instrument = b;
                book.free_head = -1;
            }
            reserve_worst_day(s);
        });
        buf.prefault();
        return buf;
    }

    // The worst day's room in every level array, every pool and the index:
    // before the open, and in a state loaded from a compact checkpoint (which
    // keeps containers near their length). Then prefault().
    static void reserve_worst_day(ShardState& s) {
        for (Book& book : s.books) {
            book.bids.reserve(kLevelsPerSide);
            book.asks.reserve(kLevelsPerSide);
            book.pool.reserve(kSlotsPerBook);
        }
        s.orders.reserve(kIndexIds, key_of(s));
    }

    explicit StateWriter(XBuffer<ShardState> state) : buf_(std::move(state)) {}

    // One packet's batches, in one pin scope. A message the state already
    // holds (seq at or below the state's: a gap fill that overlaps) is
    // skipped, and so is one past `limit` (the replay tool stops there).
    // While touching (set_touching), everything changed is touched, for a
    // touched_only delta. False when the buffer recorded a failure.
    bool apply(std::span<const std::byte> batches, std::uint64_t limit = ~std::uint64_t(0)) {
        limit_ = limit;
        return buf_.edit([&](ShardState& s) {
            const bool whole = for_each_batch(batches, [&](std::span<const std::byte> batch) {
                const std::uint32_t tag = peek_fixed_batch_tag(batch);
                if (tag == fixed_message_tag_v<OrderUpdate>) {
                    const auto v = view_fixed_batch<OrderUpdate>(batch);
                    if (!v) ++refused_;
                    for (const OrderUpdate& u : v.records) on_update(s, u);
                } else if (tag == fixed_message_tag_v<Fill>) {
                    const auto v = view_fixed_batch<Fill>(batch);
                    if (!v) ++refused_;
                    for (const Fill& f : v.records) on_fill(s, f);
                } else {
                    ++refused_;
                }
            });
            if (!whole) ++refused_;
        });
    }

    // The period's delta for one receiver: only the 64-byte blocks touched
    // since that receiver's last delta are compared. `digest`: the delta
    // carries the whole state's digest, which the receiver checks.
    XDeltaStats delta_into(std::string& out, XDeltaBaseline& base, bool digest) {
        XDeltaOptions o;
        o.touched_only = true;
        o.digest = digest;
        return buf_.save_delta_into(out, base, o);
    }

    // Touches cost the writer (a mark per change); only a writer whose
    // changes go out as touched_only deltas makes them: a primary with a
    // delta replica, and a replica that relays shared deltas. A primary whose
    // replica replays the feed does not. The first touched_only delta of a
    // new baseline compares everything, so touching can start at any time.
    void set_touching(bool on) { touching_ = on; }
    bool touching() const { return touching_; }

    XBuffer<ShardState>& state() { return buf_; }
    std::uint64_t seq() { return buf_.read([](const ShardState& s) { return s.seq; }); }
    std::size_t unknown_orders() const { return unknown_; }
    std::size_t refused() const { return refused_; }
    std::size_t index_growths() const { return index_growths_; }

private:
    void on_update(ShardState& s, const OrderUpdate& u) {
        if (u.seq <= s.seq || u.seq > limit_) return;
        if (u.action == 'A') add(s, u.order, u.seq);
        else if (u.action == 'X') reduce(s, u.order.order_id, u.order.qty, u.seq, nullptr);
        else ++refused_;
        s.seq = u.seq;
        mark(s.seq);
    }
    void on_fill(ShardState& s, const Fill& f) {
        if (f.seq <= s.seq || f.seq > limit_) return;
        reduce(s, f.order_id, f.qty, f.seq, &f);
        s.seq = f.seq;
        mark(s.seq);
    }

    void add(ShardState& s, const Order& o, std::uint64_t seq) {
        if (o.instrument >= s.books.size() || (o.side != kBuy && o.side != kSell)) {
            ++refused_;
            return;
        }
        const std::uint32_t b = o.instrument;
        Book& book = s.books[b];
        const bool bid = o.side == kBuy;
        XVector<Level>& lv = bid ? book.bids : book.asks;
        long li = find_level(lv, o.price, bid);
        if (li < 0) {
            li = ~li;
            lv.insert(lv.begin() + li, Level{o.price, 0, 0, -1, -1, 0});
            mark(lv);  // the levels after it moved
        }
        std::int32_t sl = book.free_head;
        if (sl >= 0) {
            book.free_head = book.pool[std::uint32_t(sl)].next;
        } else {
            sl = std::int32_t(book.pool.size());
            const Slot* before = book.pool.data();
            book.pool.emplace_back();
            if (book.pool.data() != before) mark(book.pool);  // past the reservation: it moved
            else mark(&book.pool, sizeof book.pool);          // its size
        }
        mark(book.free_head);
        Level& L = lv[std::uint32_t(li)];
        Slot& slot = book.pool[std::uint32_t(sl)];
        slot.order = o;
        slot.next = -1;
        slot.prev = L.tail;
        mark(slot);
        if (L.tail >= 0) {
            Slot& last = book.pool[std::uint32_t(L.tail)];
            last.next = sl;
            mark(last.next);
        } else {
            L.head = sl;
        }
        L.tail = sl;
        L.qty += o.qty;
        ++L.count;
        mark(L);
        // The index touches what it writes; try_insert never grows (a growth
        // would be a stall, counted).
        if (!s.orders.try_insert(o.order_id, pack(b, sl), key_of(s))) {
            ++index_growths_;
            s.orders.insert(o.order_id, pack(b, sl), key_of(s));
        }
        ++s.quotes[b].orders;
        update_quote(s, b, seq);
    }

    // A cancel or an execution of qty shares of the order `id`, which the
    // message names by its number only: the index finds it.
    void reduce(ShardState& s, std::uint64_t id, std::uint32_t qty, std::uint64_t seq, const Fill* fill) {
        const std::uint32_t pos = s.orders.find(id, key_of(s));
        if (pos == XIdIndex::npos) {
            ++unknown_;
            return;
        }
        const std::uint32_t b = pos >> 24;
        const auto sl = std::int32_t(pos & 0xFFFFFFu);
        Book& book = s.books[b];
        Slot& slot = book.pool[std::uint32_t(sl)];
        const bool bid = slot.order.side == kBuy;
        XVector<Level>& lv = bid ? book.bids : book.asks;
        const long li = find_level(lv, slot.order.price, bid);
        Level& L = lv[std::uint32_t(li)];
        qty = (std::min)(qty, slot.order.qty);
        L.qty -= qty;
        Quote& q = s.quotes[b];
        if (fill) {
            q.last_price = fill->price;
            q.volume += qty;
#if TD_SCHEMA_V2
            ++q.trades;  // version 2's field (update_quote below touches the quote)
#endif
        }
        if (qty < slot.order.qty) {
            slot.order.qty -= qty;
            mark(slot.order.qty);
            mark(L);
            update_quote(s, b, seq);
            return;
        }
        if (slot.prev >= 0) {
            Slot& prev = book.pool[std::uint32_t(slot.prev)];
            prev.next = slot.next;
            mark(prev.next);
        } else {
            L.head = slot.next;
        }
        if (slot.next >= 0) {
            Slot& next = book.pool[std::uint32_t(slot.next)];
            next.prev = slot.prev;
            mark(next.prev);
        } else {
            L.tail = slot.prev;
        }
        (void)s.orders.erase(id, key_of(s), [pos](std::uint32_t p, std::uint64_t) { return p == pos; });
        slot.order = Order{};
        slot.next = book.free_head;
        slot.prev = -1;
        mark(slot);
        book.free_head = sl;
        mark(book.free_head);
        --q.orders;
        if (--L.count == 0) {
            lv.erase(lv.begin() + li);
            mark(lv);
        } else {
            mark(L);
        }
        update_quote(s, b, seq);
    }

    void update_quote(ShardState& s, std::uint32_t b, std::uint64_t seq) {
        const Book& book = s.books[b];
        Quote& q = s.quotes[b];
        q.seq = seq;
        q.bid_price = book.bids.empty() ? 0 : book.bids.back().price;
        q.bid_qty = book.bids.empty() ? 0 : book.bids.back().qty;
        q.ask_price = book.asks.empty() ? 0 : book.asks.back().price;
        q.ask_qty = book.asks.empty() ? 0 : book.asks.back().qty;
        mark(q);
    }

    template <class T>
    void mark(const T& v) {
        if (touching_) buf_.touch(v);
    }
    void mark(const void* p, std::size_t bytes) {
        if (touching_) buf_.touch(p, bytes);
    }

    XBuffer<ShardState> buf_;
    bool touching_ = false;
    std::uint64_t limit_ = ~std::uint64_t(0);
    std::size_t unknown_ = 0;
    std::size_t refused_ = 0;
    std::size_t index_growths_ = 0;
};

// The state's own consistency, as a reader checks a publication it holds:
// the quotes' order counts add up to the index's, each quote's best prices
// are its book's last levels, and the oldest order of each best bid is found
// through the index at its slot. A torn read would break one of them.
inline bool consistent(const ShardState& s) {
    if (s.quotes.size() != s.books.size()) return false;
    std::uint64_t orders = 0;
    for (std::uint32_t b = 0; b < s.books.size(); ++b) {
        const Book& book = s.books[b];
        const Quote& q = s.quotes[b];
        orders += q.orders;
        if (q.bid_price != (book.bids.empty() ? 0 : book.bids.back().price)) return false;
        if (q.ask_price != (book.asks.empty() ? 0 : book.asks.back().price)) return false;
        if (!book.bids.empty()) {
            const std::int32_t head = book.bids.back().head;
            if (head < 0 || std::size_t(head) >= book.pool.size()) return false;
            const std::uint64_t id = book.pool[std::uint32_t(head)].order.order_id;
            if (s.orders.find(id, key_of(s)) != pack(std::uint32_t(b), head)) return false;
        }
    }
    return orders == s.orders.size();
}

}  // namespace td

#endif

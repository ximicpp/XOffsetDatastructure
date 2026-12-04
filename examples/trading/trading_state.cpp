// A trading state service built on XBuffer, in one process (the trading
// plan's example E1; docs/USER_GUIDE.md section 9: "Id index" and "Shared
// memory publication").
//
// The processes of a trading system's state layer run here as objects in one
// program, so the example needs no network and runs under CTest. Everything
// that passes between them is bytes, exactly what a socket or a shared memory
// ring would carry:
//
//   exchange -> feed gateway --fixed messages--+--> state primary
//                                              |
//                                              +--> replica --touched_only delta--> dashboard
//                                                     |
//                      strategy <--lease read-- shared memory <--publish--+
//                      risk (late joiner) <--snapshot---------------------+
//
//   - Feed gateway: decodes the exchange's protocol once (here a synthetic
//     exchange) into fixed-size messages, OrderUpdate and Fill, written as
//     their own bytes, each with a sequence number: one packet per period,
//     sent to the primary and to the replica alike (a deployment puts it in
//     a shared memory ring both read, or a multicast group both join). They
//     read the records where they are. It keeps its recent packets for gap
//     fills.
//   - State primary: one shard, one XBuffer, one thread. Its books are slot
//     pools with level queues linked by slot numbers, and the order-id index
//     (XIdIndex) is in the buffer too; all of it is sized before the open, so
//     nothing grows during the session. The primary only applies the
//     messages: it touches nothing, writes no delta and no snapshot, so its
//     hot path is the update itself.
//   - Replica: replays the same packets in order with the same code (Shard),
//     which gives it the primary's state at each sequence number, and serves
//     everyone else. Its replay touches what it changes, for the
//     touched_only deltas of a reader that runs no order book logic (the
//     dashboard). It publishes the state into shared memory every 10 ms
//     (XShmPublisher), writes the snapshots of late joiners
//     (save_compact_into), and becomes the primary when the primary fails:
//     its state copied into a standby buffer it made and prefaulted at the
//     open (clone_into), the index included, with no rebuild. Every 50th
//     period it and the primary compare digests at the same sequence number.
//   - Dashboard: runs no order book logic; it follows the replica by deltas
//     (XReceiver<XLink::server_peer>::apply_delta), the path deltas keep
//     next to replay (docs/TRADING.md section 6).
//   - Strategy: reads the latest publication in place, under a lease
//     (XShmReader): top of book, and an order found by its number through
//     the index in the publication.
//   - Risk: joins mid-session. After the handshake it reloads a snapshot of
//     the replica and has the books and the index as they are.
//
// The flows: the deployment check (the handshake of each link, a stale build
// refused), the open, trading periods, publication and lease reads, a late
// joiner, the drift check, the state checked against the exchange's own
// book, the primary's failure and the replica's takeover (the gap filled
// from the gateway, a new replica from a snapshot and the gateway's packets
// after it, the dashboard and the publisher moved to it), and the final
// checks.
#include "trading_schema.hpp"
#include "../../xbuffer_fixed_message.hpp"
#include "../../xbuffer_handshake.hpp"
#include "../../xbuffer_receiver.hpp"
#include "../../xbuffer_shm_publish.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace xbuffer;
using trading::Book;
using trading::Fill;
using trading::kBuy;
using trading::kSell;
using trading::Level;
using trading::Order;
using trading::OrderUpdate;
using trading::Quote;
using trading::ShardState;
using trading::Slot;

// ---- Sizes: what the worst day needs, reserved before the open --------------

constexpr std::uint32_t kBooks = 8;
constexpr std::uint32_t kSlotsPerBook = 2048;  // resting orders a book can hold
constexpr std::uint32_t kLevelsPerSide = 64;
constexpr std::uint32_t kIndexIds = kBooks * kSlotsPerBook;
constexpr std::size_t kStateLimit = 64u << 20;  // the shard's buffer never grows past this
#if XBUFFER_SHM_PUBLISH
constexpr std::size_t kSlotCapacity = 4u << 20;  // a shared memory slot: the largest publication
#endif
static_assert(kBooks < 256 && kSlotsPerBook <= (1u << 24), "positions are book << 24 | slot");

constexpr std::size_t kOpenOrders = 4000;       // resting at the open
constexpr std::size_t kMessagesPerPeriod = 48;  // one period is 1 ms of feed time
constexpr int kPeriods = 200;
#if XBUFFER_SHM_PUBLISH
constexpr int kPublishEvery = 10;  // the replica publishes every 10 ms
#endif
// Every 50th period the primary and the replica compare digests of their
// states at the same sequence number (the drift check of replay), and the
// replica's delta to the dashboard carries its digest, which the dashboard
// checks: a hash pass over the whole state on each side. This run is 200 ms
// long; a deployment does it about once a minute, or has two replicas
// compare with each other, which keeps the pass off the primary.
constexpr int kDigestEvery = 50;
constexpr int kLateJoinAt = 100;
constexpr int kFailAt = 150;  // the primary fails after it applies this period, before the replica replays it

const char* const kSymbols[kBooks] = {"ACME", "BOLT", "CRUX", "DYNA", "EPIC", "FLUX", "GLOW", "HALO"};

// Every buffer of the shard's state (the primary's, the replica's, the
// dashboard's, the late joiner's): it grows on demand below the limit (the
// day's reservation means the primary's and the replica's do not).
MaximumCapacity state_capacity() { return maximum_capacity(kStateLimit).with_growth(XGrowPolicy::Automatic); }

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

// ---- Reading the state (any process) -------------------------------------------

std::uint32_t pack(std::uint32_t book, std::int32_t slot) { return book << 24 | std::uint32_t(slot); }

// The order id at an index position (book << 24 | slot). The index trusts
// nothing of its bytes and may ask about any position, so every position
// has an answer: XIdIndex::no_id where no order can be.
std::uint64_t order_id_at(const ShardState& s, std::uint32_t pos) {
    const std::uint32_t book = pos >> 24, slot = pos & 0xFFFFFFu;
    if (book >= s.books.size()) return XIdIndex::no_id;
    const XVector<Slot>& pool = s.books[book].pool;
    return slot < pool.size() ? pool[slot].order.order_id : XIdIndex::no_id;
}

auto key_of(const ShardState& s) {
    return [&s](std::uint32_t pos) { return order_id_at(s, pos); };
}

// The resting order `id`, or null.
const Order* find_order(const ShardState& s, std::uint64_t id) {
    const std::uint32_t pos = s.orders.find(id, key_of(s));
    if (pos == XIdIndex::npos) return nullptr;
    return &s.books[pos >> 24].pool[pos & 0xFFFFFFu].order;
}

// The level at `price` (bids ascending, asks descending: the best is last),
// or ~ the place it goes.
long find_level(const XVector<Level>& lv, std::int64_t price, bool bid) {
    long lo = 0, hi = long(lv.size());
    while (lo < hi) {
        const long mid = lo + (hi - lo) / 2;
        const std::int64_t p = lv[std::size_t(mid)].price;
        if (p == price) return mid;
        if (bid ? p < price : p > price) lo = mid + 1;
        else hi = mid;
    }
    return ~lo;
}

std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    h = (h ^ v) * 0x100000001b3ull;
    return h ^ (h >> 29);
}

// A digest of what the state says (sequence, quotes, every level and every
// queue in order), not of its bytes: a compact snapshot has other bytes for
// the same state. Replicas are compared by it.
std::uint64_t digest(const ShardState& s) {
    std::uint64_t h = mix(0xcbf29ce484222325ull, s.seq);
    for (std::size_t b = 0; b < s.books.size() && b < s.quotes.size(); ++b) {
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
                     o = pool[std::size_t(o)].next)
                    h = mix(mix(h, pool[std::size_t(o)].order.order_id), pool[std::size_t(o)].order.qty);
            }
        }
    }
    return mix(h, s.orders.size());
}

// ---- A synthetic exchange: the orders it holds are the reference ------------------

// What the exchange's protocol says, decoded (a stand-in for ITCH and the like).
struct ExchangeEvent {
    char type;  // 'A' new order, 'X' cancel, 'E' execution
    std::uint64_t order_id;
    std::uint32_t instrument;
    std::uint8_t side;
    std::int64_t price;
    std::uint32_t qty;  // added, cancelled or executed
};

class SyntheticExchange {
public:
    struct Resting {
        std::uint64_t order_id;
        std::uint32_t instrument;
        std::uint8_t side;
        std::int64_t price;
        std::uint32_t qty;
    };

    // n events: new orders a few ticks from each book's mid price, and
    // cancels and executions of resting orders (all of one, or a part).
    std::vector<ExchangeEvent> events(std::size_t n, bool adds_only = false) {
        std::vector<ExchangeEvent> out;
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t r = rng_() % 100;
            if (adds_only || resting_.empty() || r < 45) out.push_back(add());
            else out.push_back(reduce(r < 75 ? 'X' : 'E'));
        }
        return out;
    }

    const std::vector<Resting>& resting() const { return resting_; }

    // The best price on one side of a book, 0 when that side is empty.
    std::int64_t best(std::uint32_t instrument, std::uint8_t side) const {
        std::int64_t best = 0;
        for (const Resting& o : resting_)
            if (o.instrument == instrument && o.side == side &&
                (best == 0 || (side == kBuy ? o.price > best : o.price < best)))
                best = o.price;
        return best;
    }

private:
    ExchangeEvent add() {
        const auto ins = std::uint32_t(rng_() % kBooks);
        const std::uint8_t side = rng_() % 2 ? kBuy : kSell;
        const std::int64_t mid = 10000 + 2500 * std::int64_t(ins);
        const std::int64_t away = 1 + std::int64_t(rng_() % 20);
        const Resting o{next_id_++, ins, side, side == kBuy ? mid - away : mid + away,
                        std::uint32_t(100 * (1 + rng_() % 10))};
        resting_.push_back(o);
        return {'A', o.order_id, o.instrument, o.side, o.price, o.qty};
    }
    ExchangeEvent reduce(char type) {
        const auto at = std::size_t(rng_() % resting_.size());
        Resting& o = resting_[at];
        const std::uint32_t qty =
            (rng_() % 2 || o.qty <= 100) ? o.qty : 100 * std::uint32_t(1 + rng_() % (o.qty / 100 - 1));
        const ExchangeEvent e{type, o.order_id, o.instrument, o.side, o.price, qty};
        o.qty -= qty;
        if (o.qty == 0) {
            resting_[at] = resting_.back();
            resting_.pop_back();
        }
        return e;
    }

    std::mt19937_64 rng_{20261203};  // the engine's sequence is the same everywhere
    std::uint64_t next_id_ = 1000001;
    std::vector<Resting> resting_;
};

// ---- Feed gateway: the exchange's events as fixed-size messages ----------------

// One period's messages as they travel: a run of fixed batches
// (xbuffer_fixed_message.hpp), each an 8-byte header and the records, with
// the consecutive messages of one type in one batch. Each batch is preceded by
// its size and starts 8-byte aligned, as its records need.
class Packet {
public:
    template <class T>
    void append(const std::vector<T>& records) {
        if (records.empty()) return;
        const std::size_t bytes = fixed_batch_bytes<T>(std::uint32_t(records.size()));
        const std::size_t at = words_.size();
        words_.resize(at + 1 + (bytes + 7) / 8);
        words_[at] = bytes;
        auto* out = reinterpret_cast<std::byte*>(words_.data() + at + 1);
        (void)write_fixed_batch<T>(std::span<std::byte>(out, bytes), std::span<const T>(records));
    }
    // f(batch) for each batch, in order.
    template <class F>
    void for_each_batch(F&& f) const {
        for (std::size_t at = 0; at < words_.size();) {
            const std::size_t bytes = std::size_t(words_[at]);
            const std::size_t words = (bytes + 7) / 8;
            if (words > words_.size() - at - 1) return;  // cut short
            f(std::span<const std::byte>(reinterpret_cast<const std::byte*>(words_.data() + at + 1), bytes));
            at += 1 + words;
        }
    }
    std::size_t bytes() const { return words_.size() * sizeof(std::uint64_t); }

    std::uint64_t last_seq = 0;
    std::size_t messages = 0;

private:
    std::vector<std::uint64_t> words_;
};

class FeedGateway {
public:
    // The exchange's events as one packet; each message gets the next
    // sequence number. A cancel carries only the order's number and the
    // shares cancelled, as the exchange's does.
    const Packet& packet(const std::vector<ExchangeEvent>& events) {
        Packet p;
        std::vector<OrderUpdate> updates;
        std::vector<Fill> fills;
        for (const ExchangeEvent& e : events) {
            ++seq_;
            if (e.type == 'E') {
                p.append(updates);
                updates.clear();
                fills.push_back(Fill{seq_, e.order_id, e.price, e.qty, 0});
                continue;
            }
            p.append(fills);
            fills.clear();
            OrderUpdate u{};
            u.seq = seq_;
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
        p.append(updates);
        p.append(fills);
        p.last_seq = seq_;
        p.messages = events.size();
        recent_.push_back(std::move(p));
        if (recent_.size() > 16) recent_.pop_front();
        return recent_.back();
    }

    // The recent packets that hold messages after `seq`: the gap of a state
    // that missed them.
    std::vector<const Packet*> since(std::uint64_t seq) const {
        std::vector<const Packet*> out;
        for (const Packet& p : recent_)
            if (p.last_seq > seq) out.push_back(&p);
        return out;
    }

private:
    std::uint64_t seq_ = 0;
    std::deque<Packet> recent_;
};

// ---- The shard's state: sized before the open --------------------------------------

// The sizes of the worst day: every level array, every pool and the
// order-id index, so the session never grows them (a growth is a stall, and
// the index would place every id again). Given at the open; and given back
// to a state reloaded from a compact snapshot, which holds the live objects
// only.
void reserve_for_the_day(ShardState& s) {
    for (Book& book : s.books) {
        book.bids.reserve(kLevelsPerSide);
        book.asks.reserve(kLevelsPerSide);
        book.pool.reserve(kSlotsPerBook);
    }
    s.orders.reserve(kIndexIds, key_of(s));
}

// Before the open: the shard's buffer, sized for the worst day. The primary
// and the replica each open their own.
XBuffer<ShardState> open_state(std::uint32_t shard) {
    auto buf = XBuffer<ShardState>::create(std::size_t(2) << 20, state_capacity());
    const bool ok = buf.edit([&](ShardState& s) {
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
        reserve_for_the_day(s);
    });
    if (!ok) std::printf("the open failed: %s\n", to_string(buf.error()));
    // Then every page of the buffer is made resident, so the session takes
    // no page fault on it (a fresh page faults on its first write:
    // microseconds on a VM). On Linux a long-running service also builds
    // with XBUFFER_RETIRE_DISCARD_BYTES=0, so that a retired block keeps its
    // pages (USER_GUIDE section 9, storage tuning).
    buf.prefault();
    return buf;
}

// ---- Applying the feed: the same code on the primary and the replica --------------

// Whether the code touches what it changes. The primary does not: nothing
// reads deltas of its buffer, so its hot path is the update itself. The
// replica does, for the touched_only deltas of its readers.
enum class Touches : bool { off, on };

class Shard {
public:
    Shard(XBuffer<ShardState> state, Touches touches) : buf_(std::move(state)), touches_(touches) {}

    // One packet, in one pin scope: plain references, and the buffer does
    // not move while it runs. A message the state already holds (seq at or
    // below the state's: a packet replayed to fill a gap) is skipped. False
    // when the buffer recorded a failure (out of room: the reservation was
    // short).
    bool apply(const Packet& p) {
        return buf_.edit([&](ShardState& s) {
            p.for_each_batch([&](std::span<const std::byte> batch) {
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
        });
    }

    XBuffer<ShardState>& state() { return buf_; }
    std::uint64_t seq() { return buf_.read([](const ShardState& s) { return s.seq; }); }
    std::size_t unknown_orders() const { return unknown_; }
    std::size_t refused() const { return refused_; }  // batches or messages not understood
    std::size_t index_growths() const { return index_growths_; }

private:
    // buf.touch(...) when touches are on. XIdIndex touches its own writes
    // when the buffer keeps a touch log, which only a buffer that sends
    // deltas has.
    template <class... A>
    void touch(const A&... a) {
        if (touches_ == Touches::on) buf_.touch(a...);
    }

    void on_update(ShardState& s, const OrderUpdate& u) {
        if (u.seq <= s.seq) return;
        if (u.action == 'A') add(s, u.order, u.seq);
        else if (u.action == 'X') reduce(s, u.order.order_id, u.order.qty, u.seq, nullptr);
        else ++refused_;
        s.seq = u.seq;
        touch(s.seq);
    }
    void on_fill(ShardState& s, const Fill& f) {
        if (f.seq <= s.seq) return;
        reduce(s, f.order_id, f.qty, f.seq, &f);
        s.seq = f.seq;
        touch(s.seq);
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
            touch(lv);  // the levels after it moved
        }
        // A slot: the first free one, or the next one of the pool.
        std::int32_t sl = book.free_head;
        if (sl >= 0) {
            book.free_head = book.pool[std::size_t(sl)].next;
        } else {
            sl = std::int32_t(book.pool.size());
            const Slot* before = book.pool.data();
            book.pool.emplace_back();
            if (book.pool.data() != before) touch(book.pool);  // past the reservation: it moved
            else touch(&book.pool, sizeof book.pool);          // its size
        }
        touch(book.free_head);
        Level& L = lv[std::size_t(li)];
        Slot& slot = book.pool[std::size_t(sl)];
        slot.order = o;
        slot.next = -1;
        slot.prev = L.tail;
        touch(slot);
        if (L.tail >= 0) {
            Slot& last = book.pool[std::size_t(L.tail)];
            last.next = sl;
            touch(last.next);
        } else {
            L.head = sl;
        }
        L.tail = sl;
        L.qty += o.qty;
        ++L.count;
        touch(L);
        // The index touches what it writes (in a buffer that keeps a touch
        // log: the replica's). try_insert never grows: the reservation
        // holds the day; a growth would be a stall, counted.
        if (!s.orders.try_insert(o.order_id, pack(b, sl), key_of(s))) {
            ++index_growths_;
            s.orders.insert(o.order_id, pack(b, sl), key_of(s));
        }
        ++s.quotes[b].orders;
        update_quote(s, b, seq);
    }

    // A cancel or an execution of qty shares of the order `id`, which the
    // message names by its number only: the index finds it. The order leaves
    // its book when no share rests.
    void reduce(ShardState& s, std::uint64_t id, std::uint32_t qty, std::uint64_t seq, const Fill* fill) {
        const std::uint32_t pos = s.orders.find(id, key_of(s));
        if (pos == XIdIndex::npos) {
            ++unknown_;
            return;
        }
        const std::uint32_t b = pos >> 24;
        const auto sl = std::int32_t(pos & 0xFFFFFFu);
        Book& book = s.books[b];
        Slot& slot = book.pool[std::size_t(sl)];
        const bool bid = slot.order.side == kBuy;
        XVector<Level>& lv = bid ? book.bids : book.asks;
        const long li = find_level(lv, slot.order.price, bid);  // >= 0: the order is in its level
        Level& L = lv[std::size_t(li)];
        qty = (std::min)(qty, slot.order.qty);
        L.qty -= qty;
        Quote& q = s.quotes[b];
        if (fill) {
            q.last_price = fill->price;
            q.volume += qty;
        }
        if (qty < slot.order.qty) {
            slot.order.qty -= qty;
            touch(slot.order.qty);
            touch(L);
            update_quote(s, b, seq);
            return;
        }
        // Out of its level's queue, out of the index (while the slot still
        // holds the id: holds() compares the position, no pool read), and
        // the slot back to the free list.
        if (slot.prev >= 0) {
            Slot& prev = book.pool[std::size_t(slot.prev)];
            prev.next = slot.next;
            touch(prev.next);
        } else {
            L.head = slot.next;
        }
        if (slot.next >= 0) {
            Slot& next = book.pool[std::size_t(slot.next)];
            next.prev = slot.prev;
            touch(next.prev);
        } else {
            L.tail = slot.prev;
        }
        (void)s.orders.erase(id, key_of(s), [pos](std::uint32_t p, std::uint64_t) { return p == pos; });
        slot.order = Order{};
        slot.next = book.free_head;
        slot.prev = -1;
        touch(slot);
        book.free_head = sl;
        touch(book.free_head);
        --q.orders;
        if (--L.count == 0) {
            lv.erase(lv.begin() + li);
            touch(lv);  // the levels after it moved
        } else {
            touch(L);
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
        touch(q);
    }

    XBuffer<ShardState> buf_;
    Touches touches_;
    std::size_t unknown_ = 0;
    std::size_t refused_ = 0;
    std::size_t index_growths_ = 0;
};

// ---- Replica: replays the feed, and serves everyone else --------------------------

class Replica {
public:
    // At the open: its own state, opened as the primary's.
    static Replica open(std::uint32_t shard) { return Replica(open_state(shard)); }

    // A replica that starts during the session: a compact snapshot of
    // another replica's state, reloaded, given the day's reserved room back
    // and prefaulted; then it replays the gateway's packets after the
    // snapshot's sequence number. Nothing if the snapshot is refused.
    static std::optional<Replica> join(const std::string& snapshot) {
        XReceiver<XLink::server_peer> rx(state_capacity());
        XBuffer<ShardState> buf;
        if (!rx.reload(buf, snapshot) || !buf.edit([](ShardState& s) { reserve_for_the_day(s); }))
            return std::nullopt;
        buf.prefault();
        return Replica(std::move(buf));
    }

    // A packet from the gateway, replayed with the primary's code.
    bool apply(const Packet& p) { return shard_.apply(p); }

    // The period's delta for a reader that runs no order book logic: only
    // the 64-byte blocks the replay touched since that reader's last delta
    // are compared, so its cost follows the period's changes, not the size
    // of the state. `digest`: the delta also carries the digest of the whole
    // state, which the reader checks (one hash pass on each side: now and
    // then, not every period).
    XDeltaStats delta_into(std::string& out, XDeltaBaseline& base, bool digest) {
        XDeltaOptions o;
        o.touched_only = true;
        o.digest = digest;
        return shard_.state().save_delta_into(out, base, o);
    }

    // A snapshot for a late joiner: the compact wire, with the live objects
    // only (the pools' reserved room is not sent).
    void snapshot_into(std::string& out) { shard_.state().save_compact_into(out); }

    // The takeover: a writable copy of the state, the index included, in
    // the standby buffer (nothing if the copy failed).
    std::optional<XBuffer<ShardState>> promote() {
        if (!shard_.state().try_clone_into(standby_)) return std::nullopt;
        return std::move(standby_);
    }

    XBuffer<ShardState>& state() { return shard_.state(); }
    Shard& shard() { return shard_; }

private:
    // With it, a standby buffer with the state's size and limit, its pages
    // made resident. The takeover copies the state into it (clone_into)
    // instead of into a new buffer (clone()), whose pages would fault one by
    // one during the copy.
    explicit Replica(XBuffer<ShardState> state)
        : shard_(std::move(state), Touches::on),
          standby_(XBuffer<ShardState>::create(shard_.state().get_size(), state_capacity())) {
        standby_.prefault();
    }

    Shard shard_;
    XBuffer<ShardState> standby_;
};

// ---- Dashboard: a reader that runs no order book logic ----------------------------

// It follows the replica by its deltas, on a trusted server link: the
// receiver checks the delta's framing (admit). A delta that does not follow
// its state is refused (it then asks for a key delta).
class Dashboard {
public:
    XStatus apply(const std::string& delta) { return rx_.apply_delta(state_, delta, cursor_); }
    XBuffer<ShardState>& state() { return state_; }

private:
    XReceiver<XLink::server_peer> rx_{state_capacity()};
    XBuffer<ShardState> state_;  // empty until the first (key) delta
    XDeltaCursor cursor_;
};

std::uint64_t digest_of(XBuffer<ShardState>& buf) {
    return buf.read([](const ShardState& s) { return digest(s); });
}

// The state against the exchange's own book: every resting order found
// through the index, as the exchange has it; no other order; the same best
// prices.
bool matches_exchange(XBuffer<ShardState>& buf, const SyntheticExchange& exchange) {
    return buf.read([&](const ShardState& s) {
        for (const auto& r : exchange.resting()) {
            const Order* o = find_order(s, r.order_id);
            if (!o || o->instrument != r.instrument || o->side != r.side || o->price != r.price || o->qty != r.qty)
                return false;
        }
        if (s.orders.size() != exchange.resting().size()) return false;
        for (std::uint32_t b = 0; b < kBooks; ++b)
            if (s.quotes[b].bid_price != exchange.best(b, kBuy) || s.quotes[b].ask_price != exchange.best(b, kSell))
                return false;
        return true;
    });
}

// ---- Deployment check: the handshake of a link ---------------------------------------

// The client of a link lists the root types it sends or receives; the server
// answers same, or rejects a type whose fingerprint differs from its own
// build's. Here both ends are this program, built from one header.
template <class... Roots>
bool handshake(const char* client, const char* server) {
    std::string ack;
    const XSchemaHelloResult peer =
        accept_schema_hello<Roots...>(make_schema_hello<Roots...>(client, XSchemaRole::server), ack, server);
    const bool ok = peer.accepted() && bool(read_schema_ack<Roots...>(ack));
    std::printf("  %s -> %s: %s\n", client, server, ok ? "same schema" : "REFUSED");
    return ok;
}

}  // namespace

// ---- A build the deployment missed -----------------------------------------------------

// A risk process built from last week's header, before Quote had `volume`:
// the same root type, another layout. The handshake and the shared memory
// region refuse it before it reads a byte.
namespace stale {
using namespace xbuffer;

struct Quote {
    char symbol[8];
    std::uint64_t seq;
    std::int64_t bid_price;
    std::uint64_t bid_qty;
    std::int64_t ask_price;
    std::uint64_t ask_qty;
    std::int64_t last_price;
    std::uint32_t orders;
    std::uint32_t instrument;
};

struct ShardState {
    std::uint64_t seq;
    XVector<Quote> quotes;
    XVector<trading::Book> books;
    XIdIndex orders;
    std::uint32_t shard;
};

}  // namespace stale

XBUFFER_RECORD(stale::Quote, symbol, seq, bid_price, bid_qty, ask_price, ask_qty, last_price, orders, instrument)
XBUFFER_RECORD(stale::ShardState, seq, quotes, books, orders, shard)
XBUFFER_REGISTER_SCHEMA_NAME(stale::ShardState, "trading.ShardState")

int main() {
    int failures = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("CHECK FAILED: %s\n", what);
            ++failures;
        }
    };

    std::printf("== deployment check: the handshake of each link ==\n");
    expect(handshake<OrderUpdate, Fill>("feed-gateway", "state-primary"), "gateway link to the primary");
    expect(handshake<OrderUpdate, Fill>("feed-gateway", "replica"), "gateway link to the replica");
    expect(handshake<ShardState>("dashboard", "replica"), "dashboard link");
    expect(handshake<ShardState>("risk", "replica"), "late joiner link");
    {
        std::string ack;
        const XSchemaHelloResult peer = accept_schema_hello<ShardState>(
            make_schema_hello<stale::ShardState>("risk (last week's build)", XSchemaRole::server), ack, "replica");
        expect(peer.valid && !peer.accepted(), "a stale build is refused");
        std::printf("  risk (last week's build) -> replica: %s\n",
                    peer.accepted() || peer.entries.empty() ? "ACCEPTED" : to_string(peer.entries.front().verdict));
    }

    std::printf("\n== the open: one buffer for the shard, sized for the worst day ==\n");
    SyntheticExchange exchange;
    FeedGateway gateway;
    // The primary and the replica open their own buffers the same way, and
    // the gateway sends each packet to both.
    Shard primary(open_state(0), Touches::off);
    Replica replica = Replica::open(0);
    {
        const Packet& p = gateway.packet(exchange.events(kOpenOrders, true));
        expect(primary.apply(p), "the primary applies the opening book");
        expect(replica.apply(p), "the replica replays the opening book");
        const auto index = primary.state().read([](const ShardState& s) {
            return std::pair<std::uint32_t, std::uint32_t>(s.orders.size(), s.orders.capacity());
        });
        std::printf("  opening book: %zu orders, %zu bytes of fixed messages, to the primary and the replica\n",
                    p.messages, p.bytes());
        std::printf("  order-id index: %u ids in a table of %u entries\n", index.first, index.second);
    }
    Dashboard dashboard;
    XDeltaBaseline dashboard_base;  // what the dashboard holds: nothing yet
    std::string delta;
    {
        const XDeltaStats st = replica.delta_into(delta, dashboard_base, false);
        expect(st.key && bool(dashboard.apply(delta)), "key delta to the dashboard");
        std::printf("  key delta from the replica to the dashboard: %zu bytes (the whole state)\n", delta.size());
    }

#if XBUFFER_SHM_PUBLISH
    // The replica process creates the region; the strategy process opens it.
    const std::string region = "/xbt-" + std::to_string(::getpid());
    (void)XShmPublisher<ShardState>::remove(region);
    std::optional<XShmPublisher<ShardState>> publisher;
    if (auto created = XShmPublisher<ShardState>::create(region, XShmOptions{3, 8, kSlotCapacity}))
        publisher.emplace(std::move(*created));
    expect(publisher.has_value(), "shared memory region created");
    std::optional<XShmReader<ShardState>> strategy;
    if (publisher) {
        expect(bool(publisher->publish(replica.state())), "first publication");
        auto opened = XShmReader<ShardState>::open(region);
        expect(bool(opened), "strategy opens the region");
        if (opened) strategy.emplace(std::move(*opened));
        auto old = XShmReader<stale::ShardState>::open(region);
        expect(!old && old.error().code == XErrc::schema_mismatch, "a stale build cannot open the region");
        std::printf("  shared memory %s: %zu-byte slots; a stale build's open: %s\n", region.c_str(),
                    std::size_t(publisher->slot_capacity()), old ? "ACCEPTED" : old.error().message.c_str());
    }
    // A lease read: the publication stays as it is until the function
    // returns, read where it is (a strategy reads what it needs and returns:
    // while it holds the lease, the writer has one slot less). Here it reads
    // a quote and the order `id`, found through the index in the
    // publication; the digest is this example's check that the publication
    // is the replica's state.
    auto strategy_read = [&](std::uint64_t want, std::uint64_t id, bool show) {
        bool ok = false;
        const XStatus r = strategy->read([&](const XView<ShardState>& v) {
            const ShardState& s = *v;
            const Order* o = find_order(s, id);
            ok = o != nullptr && digest(s) == want;
            if (!show || !o) return;
            const Quote& q = s.quotes[o->instrument];
            std::printf("  strategy (lease read, generation %llu): %.4s bid %lld x %llu, ask %lld x %llu, last %lld; "
                        "its order %llu rests at %lld x %u\n",
                        ull(strategy->generation()), q.symbol, static_cast<long long>(q.bid_price), ull(q.bid_qty),
                        static_cast<long long>(q.ask_price), ull(q.ask_qty), static_cast<long long>(q.last_price),
                        ull(id), static_cast<long long>(o->price), o->qty);
        });
        return bool(r) && ok;
    };
#else
    std::printf("  shared memory publication: not on this platform (Linux and Apple systems only)\n");
#endif

    std::printf("\n== trading: each 1 ms period applied by the primary and replayed by the replica ==\n");
    std::size_t deltas = 0, delta_bytes = 0, max_delta = 0, hot_bytes = 0, messages = 0;
    int drift_checks = 0;
    // The drift check: the primary and the replica compare digests at the
    // same sequence number (in a deployment the primary sends its digest
    // with the sequence number, and the replica compares when it gets there).
    auto agree = [&](Shard& a, Shard& b) {
        return a.seq() == b.seq() && digest_of(a.state()) == digest_of(b.state());
    };
    // The replica's delta of the period to the dashboard.
    auto follow = [&](Replica& from, int period) {
        const XDeltaStats st = from.delta_into(delta, dashboard_base, period % kDigestEvery == 0);
        if (!st.empty) {
            const XStatus applied = dashboard.apply(delta);
            expect(bool(applied), "the dashboard applies the delta");
            if (!applied) std::printf("  period %d: %s\n", period, applied.error().message.c_str());
            ++deltas;
            delta_bytes += delta.size();
            max_delta = (std::max)(max_delta, delta.size());
        }
        return st;
    };
#if XBUFFER_SHM_PUBLISH
    std::size_t publications = 0;
#endif
    std::string snapshot;
    for (int period = 1; period <= kFailAt; ++period) {
        const Packet& p = gateway.packet(exchange.events(kMessagesPerPeriod));
        expect(primary.apply(p), "primary applies the period");
        hot_bytes += p.bytes();
        messages += p.messages;
        if (period == kFailAt) break;  // the primary fails before the replica replays this period

        expect(replica.apply(p), "replica replays the period");
        const XDeltaStats st = follow(replica, period);
        if (period <= 3)
            std::printf("  period %d: %zu messages (%zu bytes on the hot path) to both; the replica's delta to the "
                        "dashboard %zu bytes (%zu blocks compared)\n",
                        period, p.messages, p.bytes(), delta.size(), std::size_t(st.compared_bytes / 64));
        if (period % kDigestEvery == 0) {
            ++drift_checks;
            expect(agree(primary, replica.shard()), "the primary and the replica agree at the same sequence");
        }

#if XBUFFER_SHM_PUBLISH
        if (period % kPublishEvery == 0 && publisher && strategy) {
            const auto pub = publisher->publish(replica.state());
            expect(pub && pub->published, "publication");
            ++publications;
            const std::uint64_t id = exchange.resting().front().order_id;
            expect(strategy_read(digest_of(replica.state()), id, period == kPublishEvery),
                   "strategy reads the replica's state");
        }
#endif

        if (period == kLateJoinAt) {
            // Risk starts mid-session: after its handshake (above), a snapshot
            // of the replica, reloaded into its own buffer. The books and the
            // index come with it.
            replica.snapshot_into(snapshot);
            XReceiver<XLink::server_peer> rx(state_capacity());
            XBuffer<ShardState> risk;
            expect(bool(rx.reload(risk, snapshot)), "late joiner reloads the snapshot");
            const std::uint64_t id = exchange.resting().back().order_id;
            const bool same = risk.read([&](const ShardState& s) {
                return digest(s) == digest_of(primary.state()) && find_order(s, id) != nullptr;
            });
            expect(same, "late joiner holds the primary's state");
            std::printf("  period %d: risk joins: compact snapshot of %zu bytes, reloaded; order %llu found "
                        "through the index that came with it\n",
                        period, snapshot.size(), ull(id));
        }
    }
    std::printf("  %zu messages (%zu bytes on the hot path), each applied by the primary and replayed by the "
                "replica; %d digest comparisons\n",
                messages, hot_bytes, drift_checks);
    std::printf("  %zu deltas to the dashboard, %zu bytes on average, %zu at most\n", deltas,
                deltas ? delta_bytes / deltas : 0, max_delta);
    expect(matches_exchange(primary.state(), exchange), "primary matches the exchange's book");
    expect(digest_of(dashboard.state()) == digest_of(replica.state()), "the dashboard holds the replica's state");

    std::printf("\n== the primary fails: the replica takes over ==\n");
    const std::uint64_t lost = digest_of(primary.state());  // what the failed primary held (to compare only)
    const std::uint64_t held = replica.shard().seq();
    auto promoted = replica.promote();
    expect(bool(promoted), "the replica's state copied into its standby");
    if (!promoted) return 1;
    Shard next(std::move(*promoted), Touches::off);
    std::size_t refilled = 0;
    for (const Packet* p : gateway.since(held)) {
        expect(next.apply(*p), "new primary applies the gap");
        refilled += p->messages;
    }
    expect(digest_of(next.state()) == lost, "the new primary caught up with the failed one");
    std::printf("  replica promoted at seq %llu (copied into its prefaulted standby: the index came with it), "
                "%zu messages replayed from the gateway\n",
                ull(held), refilled);
    // A new replica: a snapshot of the old replica's state, which stays at
    // the takeover's sequence number and which nothing writes any more (a
    // thread of its own writes it: the new primary does not wait), then the
    // gateway's packets after it, replayed.
    replica.snapshot_into(snapshot);
    std::optional<Replica> joined = Replica::join(snapshot);
    expect(joined.has_value(), "a new replica reloads the snapshot");
    if (!joined) return 1;
    Replica& replica2 = *joined;
    refilled = 0;
    for (const Packet* p : gateway.since(replica2.shard().seq())) {
        expect(replica2.apply(*p), "new replica replays the gap");
        refilled += p->messages;
    }
    expect(agree(next, replica2.shard()), "the new replica caught up with the new primary");
    std::printf("  new replica: compact snapshot of %zu bytes at seq %llu, then %zu messages replayed from the "
                "gateway\n",
                snapshot.size(), ull(held), refilled);
    // The dashboard follows the new replica: another stream, so a key delta first.
    dashboard_base = XDeltaBaseline{};
#if XBUFFER_SHM_PUBLISH
    // The new replica process takes the region over (the old writer has let
    // it go); the strategy keeps reading from it.
    publisher.reset();
    if (auto taken = XShmPublisher<ShardState>::open(region)) publisher.emplace(std::move(*taken));
    expect(publisher.has_value(), "the new replica takes the region over");
#endif

    for (int period = kFailAt + 1; period <= kPeriods; ++period) {
        const Packet& p = gateway.packet(exchange.events(kMessagesPerPeriod));
        expect(next.apply(p), "new primary applies the period");
        expect(replica2.apply(p), "new replica replays the period");
        const XDeltaStats st = follow(replica2, period);
        if (period == kFailAt + 1)
            std::printf("  period %d: key delta of %zu bytes from the new replica to the dashboard\n", period,
                        delta.size());
        expect(period > kFailAt + 1 || st.key, "the dashboard's first delta from the new replica is a key delta");
        if (period % kDigestEvery == 0) {
            ++drift_checks;
            expect(agree(next, replica2.shard()), "the new primary and the new replica agree at the same sequence");
        }
#if XBUFFER_SHM_PUBLISH
        if (period % kPublishEvery == 0 && publisher && strategy) {
            const auto pub = publisher->publish(replica2.state());
            expect(pub && pub->published, "publication after the takeover");
            ++publications;
            const std::uint64_t id = exchange.resting().front().order_id;
            expect(strategy_read(digest_of(replica2.state()), id, period == kPeriods),
                   "strategy reads the new replica's state");
        }
#endif
    }

    std::printf("\n== checks ==\n");
    expect(agree(next, replica2.shard()), "replica equals the primary");
    expect(digest_of(dashboard.state()) == digest_of(replica2.state()), "the dashboard holds the replica's state");
    expect(matches_exchange(next.state(), exchange), "primary matches the exchange's book");
    bool found = true, understood = true, no_growth = true;
    for (Shard* s : {&primary, &replica.shard(), &next, &replica2.shard()}) {
        found = found && s->unknown_orders() == 0;
        understood = understood && s->refused() == 0;
        no_growth = no_growth && s->index_growths() == 0;
    }
    expect(found, "every cancel and fill found its order");
    expect(understood, "every message understood");
    expect(no_growth, "the index never grew in the session");
    std::printf("  %zu orders resting; the primary, its replica and the dashboard the same; %d digest comparisons\n",
                exchange.resting().size(), drift_checks);
#if XBUFFER_SHM_PUBLISH
    std::printf("  %zu publications, each read in place by the strategy\n", publications);
    strategy.reset();
    publisher.reset();
    (void)XShmPublisher<ShardState>::remove(region);
#endif
    std::printf("\n%s\n", failures == 0 ? "OK" : "FAILED");
    return failures == 0 ? 0 : 1;
}

// The schema of the trading state example (examples/trading/trading_state.cpp).
//
// In a real project this header lives in its own small library that every
// process of the trading system includes: the feed gateway, the state
// primary and its replica, and the readers (strategy, risk, monitoring). It
// holds only data types, no behavior.
//
// Two kinds of types:
//
//   - Fixed-size messages (xbuffer_fixed_message.hpp): only scalars, arrays
//     and records of them, no implicit padding. The hot path carries them as
//     their own bytes, with no buffer, root or wire header: OrderUpdate and
//     Fill from the feed gateway to the state primary and its replica.
//   - The shard state: one XBuffer per shard holds all of its order books,
//     the order-id index and the top-of-book quotes. Each book is a slot pool
//     of resting orders, price levels in sorted arrays and, per level, a
//     queue linked by slot numbers (not pointers, so the bytes mean the same
//     thing in every process). The order-id index (XIdIndex) is in the buffer
//     too: a late joiner, a reader of deltas and a promoted replica have it
//     as they arrive, without a rebuild.
#ifndef XBUFFER_EXAMPLES_TRADING_SCHEMA_HPP
#define XBUFFER_EXAMPLES_TRADING_SCHEMA_HPP

#include "../../xbuffer.hpp"

#include <cstdint>

namespace trading {
using namespace xbuffer;

inline constexpr std::uint8_t kBuy = 'B';
inline constexpr std::uint8_t kSell = 'S';

// ---- Fixed-size records: the hot path ----------------------------------------

// A resting order: in the add message, and in a slot of its book's pool.
struct Order {
    std::uint64_t order_id;    // the exchange's order number; 0 in a free slot
    std::int64_t price;        // in ticks
    std::uint32_t qty;         // shares still resting
    std::uint32_t instrument;  // the book (one shard holds books 0..n-1)
    std::uint8_t side;         // kBuy or kSell
    std::uint8_t reserved[7];
};

// Feed: a new order ('A'), or a cancel ('X') of order.qty shares of the order
// order.order_id (all that rests: the order leaves the book). A cancel names
// the order by its number only, as exchanges do: the state finds it through
// its order-id index.
struct OrderUpdate {
    std::uint64_t seq;  // the feed's sequence number
    std::uint8_t action;
    std::uint8_t reserved[7];
    Order order;
};

// Feed: an execution of qty shares of a resting order, at price.
struct Fill {
    std::uint64_t seq;
    std::uint64_t order_id;
    std::int64_t price;
    std::uint32_t qty;
    std::uint32_t reserved;
};

// Top of book and the last trade of one book: what a strategy reads.
struct Quote {
    char symbol[8];
    std::uint64_t seq;  // the last message that changed this book
    std::int64_t bid_price;
    std::uint64_t bid_qty;
    std::int64_t ask_price;
    std::uint64_t ask_qty;
    std::int64_t last_price;
    std::uint64_t volume;
    std::uint32_t orders;  // resting orders
    std::uint32_t instrument;
    // Bytes kept for fields of later versions (docs/SCHEMA_EVOLUTION.md): a
    // later version of the state takes new per-book fields from them and
    // stays in this version's family, so the processes of both versions
    // exchange images, deltas and publications during a rolling upgrade
    // (demo/trading's version 2 takes a trade count from them).
    XSpare<16> spare;
};

// ---- The shard state: one XBuffer per shard ----------------------------------

// One price level: its resting quantity and the queue of its orders (slot
// numbers in the book's pool, oldest first).
struct Level {
    std::int64_t price;
    std::uint64_t qty;
    std::uint32_t count;
    std::int32_t head;  // first slot, -1: none
    std::int32_t tail;  // last slot, -1: none
    std::uint32_t reserved;
};

// A pool entry: an order and its links in its level's queue. A free slot
// links the next free one through `next`.
struct Slot {
    Order order;
    std::int32_t next;
    std::int32_t prev;
};

struct Book {
    std::uint32_t instrument;
    std::int32_t free_head;  // first free slot of `pool`, -1: none
    XVector<Level> bids;     // best last: ascending prices
    XVector<Level> asks;     // best last: descending prices
    XVector<Slot> pool;      // sized before the open for the worst day
};

struct ShardState {
    std::uint64_t seq;        // the last feed message applied
    XVector<Quote> quotes;    // one per book
    XVector<Book> books;      // one per instrument of the shard
    XIdIndex orders;          // order_id -> book << 24 | slot
    std::uint32_t shard;
};

}  // namespace trading

// ---- Field lists (the C++20 build reads them, the C++26 build checks them) ---

XBUFFER_RECORD(trading::Order, order_id, price, qty, instrument, side, reserved)
XBUFFER_RECORD(trading::OrderUpdate, seq, action, reserved, order)
XBUFFER_RECORD(trading::Fill, seq, order_id, price, qty, reserved)
XBUFFER_RECORD(trading::Quote, symbol, seq, bid_price, bid_qty, ask_price, ask_qty, last_price, volume, orders,
               instrument, spare)
XBUFFER_RECORD(trading::Level, price, qty, count, head, tail, reserved)
XBUFFER_RECORD(trading::Slot, order, next, prev)
XBUFFER_RECORD(trading::Book, instrument, free_head, bids, asks, pool)
XBUFFER_RECORD(trading::ShardState, seq, quotes, books, orders, shard)

XBUFFER_REGISTER_SCHEMA_NAME(trading::OrderUpdate, "trading.OrderUpdate")
XBUFFER_REGISTER_SCHEMA_NAME(trading::Fill, "trading.Fill")
XBUFFER_REGISTER_SCHEMA_NAME(trading::ShardState, "trading.ShardState")

// ---- Layout pins (generated by schema_pin<T>("name"); regenerate when a type
// changes). Every compiler that builds this header checks the layout against
// them, so a build that would lay a type out differently fails to compile
// (docs/SCHEMA_PINS.md).
XBUFFER_PIN_SCHEMA(trading::OrderUpdate, "record[s:48,a:8]{@0:u64,@8:u8char,@9:array[7]<u8char>,@16:record[s:32,a:8]{@0:u64,@8:i64,@16:u32,@20:u32,@24:u8char,@25:array[7]<u8char>}}");
XBUFFER_PIN_SCHEMA(trading::Fill, "record[s:32,a:8]{@0:u64,@8:u64,@16:i64,@24:u32,@28:u32}");
XBUFFER_PIN_SCHEMA(trading::ShardState, "record[s:56,a:8]{@0:u64,@8:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:88,a:8]{@0:array[8]<char>,@8:u64,@16:i64,@24:u64,@32:i64,@40:u64,@48:i64,@56:u64,@64:u32,@68:u32,@72:spare[16]}>,@20:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:44,a:4]{@0:u32,@4:i32,@8:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:32,a:8]{@0:i64,@8:u64,@16:u32,@20:i32,@24:i32,@28:u32}>,@20:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:32,a:8]{@0:i64,@8:u64,@16:u32,@20:i32,@24:i32,@28:u32}>,@32:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:40,a:8]{@0:record[s:32,a:8]{@0:u64,@8:i64,@16:u32,@20:u32,@24:u8char,@25:array[7]<u8char>},@32:i32,@36:i32}>}>,@32:xidindex[h:fib64]record[s:20,a:4]{@0:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<u32>,@12:u32,@16:u32},@52:u32}");

#endif

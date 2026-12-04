// Trading demo: version 2 of the shard state, for the rolling upgrade drill
// (README section 5). td_state_v2 is built with it (TD_SCHEMA_V2=1); every
// other program of the demo is built with version 1, the schema of
// examples/trading/trading_schema.hpp.
//
// Version 2 adds one field and nothing else: Quote::trades, the executions
// on the book, taken from version 1's spare bytes (Quote::spare, 16 bytes;
// 8 stay spare). XBUFFER_SCHEMA_FAMILY checks at compile time that it is an
// add-only successor (same sizes, every version-1 field in place, the new
// field inside version 1's spare bytes) and gives version 2 version 1's
// fingerprint: a version-1 process and a version-2 process accept each
// other in the handshake, apply each other's deltas and read each other's
// shared memory publications and checkpoints. A version-1 process keeps the
// new field's bytes as its spare bytes, unread and unchanged.
//
// Only the root type declares the family (the type whose fingerprint
// travels); Book, Level and Slot are version 1's.
#ifndef TD_SCHEMA_V2_HPP
#define TD_SCHEMA_V2_HPP

#include "trading/trading_schema.hpp"

#include <cstdint>

namespace td::v2 {
using namespace xbuffer;

struct Quote {
    char symbol[8];
    std::uint64_t seq;
    std::int64_t bid_price;
    std::uint64_t bid_qty;
    std::int64_t ask_price;
    std::uint64_t ask_qty;
    std::int64_t last_price;
    std::uint64_t volume;
    std::uint32_t orders;
    std::uint32_t instrument;
    std::uint64_t trades;  // new in version 2: executions on the book while a version-2 process wrote it
    XSpare<8> spare;
};

struct ShardState {
    std::uint64_t seq;
    XVector<Quote> quotes;
    XVector<trading::Book> books;
    XIdIndex orders;
    std::uint32_t shard;
};

}  // namespace td::v2

XBUFFER_RECORD(td::v2::Quote, symbol, seq, bid_price, bid_qty, ask_price, ask_qty, last_price, volume, orders,
               instrument, trades, spare)
XBUFFER_RECORD(td::v2::ShardState, seq, quotes, books, orders, shard)
XBUFFER_REGISTER_SCHEMA_NAME(td::v2::ShardState, "trading.ShardState")
XBUFFER_SCHEMA_FAMILY(td::v2::ShardState, trading::ShardState)

// The layout pin (schema_pin<T>, docs/SCHEMA_PINS.md), as for version 1.
XBUFFER_PIN_SCHEMA(td::v2::ShardState, "record[s:56,a:8]{@0:u64,@8:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:88,a:8]{@0:array[8]<char>,@8:u64,@16:i64,@24:u64,@32:i64,@40:u64,@48:i64,@56:u64,@64:u32,@68:u32,@72:u64,@80:spare[8]}>,@20:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:44,a:4]{@0:u32,@4:i32,@8:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:32,a:8]{@0:i64,@8:u64,@16:u32,@20:i32,@24:i32,@28:u32}>,@20:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:32,a:8]{@0:i64,@8:u64,@16:u32,@20:i32,@24:i32,@28:u32}>,@32:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:40,a:8]{@0:record[s:32,a:8]{@0:u64,@8:i64,@16:u32,@20:u32,@24:u8char,@25:array[7]<u8char>},@32:i32,@36:i32}>}>,@32:xidindex[h:fib64]record[s:20,a:4]{@0:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<u32>,@12:u32,@16:u32},@52:u32}");

static_assert(sizeof(td::v2::Quote) == sizeof(trading::Quote));
static_assert(xbuffer::wire_schema_hash_v<td::v2::ShardState>() == xbuffer::wire_schema_hash_v<trading::ShardState>(),
              "version 2 carries version 1's fingerprint");

#endif

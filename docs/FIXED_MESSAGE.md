# Fixed-size messages: sent as their own bytes, without a buffer

An add-on (experimental: it may change or go in any 2.x release; [USER_GUIDE.md](USER_GUIDE.md)
section 9). Header: `xbuffer_fixed_message.hpp`.

A type that contains only scalars, enums, arrays and records made of them, with no arena container
inside (`XString`, `XVector`, `XSet`, `XMap`, `XBlob`) and no implicit padding, is a fixed-size
message (`is_fixed_message_v<T>`): small messages such as quote updates, orders and execution
reports. Its bytes contain no offsets, so it needs no arena, root or wire header, and
`xbuffer_fixed_message.hpp` sends and receives it directly as its own bytes:

```cpp
#include "xbuffer_fixed_message.hpp"

struct alignas(8) Quote { std::uint64_t ts; std::int64_t price; std::uint32_t qty, instrument;
                          Side side; std::uint8_t flags; std::uint8_t reserved[6]; };
XBUFFER_RECORD(Quote, ts, price, qty, instrument, side, flags, reserved)
XBUFFER_REGISTER_SCHEMA_NAME(Quote, "mkt.Quote")

// On connect: list it in the handshake like any other root type (xbuffer_handshake.hpp); after that messages carry no header.
std::string hello = make_schema_hello<Quote, Ack>("feed-1");

// Send: one message is sizeof(Quote) bytes; a batch is an 8-byte header {count, type tag} plus the records.
std::size_t n = write_fixed_batch<Quote>(send_buf, quotes);      // or place_fixed_batch to fill in place
// Receive: read directly on the received bytes, no copy.
if (auto v = view_fixed_batch<Quote>(recv_bytes))
    for (const Quote& q : v.records) on_quote(q);
```

- The view checks the length (exactly `sizeof(T)` for one message, consistent with the count for a
  batch), the alignment of `T`, the batch type tag, and that every `bool` byte is 0 or 1 (as the
  full check of a buffer does; enum ranges are not checked). That is all the structural validation a fixed-size
  message has: with no offsets there is nothing to bound-check. For types without `bool` the value
  check disappears at compile time; with `bool` a single message costs about 5 more instructions,
  and a batch about 4 more per record plus about 10 fixed. Use `std::uint8_t` for flags to avoid the
  check. On failure `status` gives the reason (`wrong_size`, `misaligned`, `wrong_tag`,
  `invalid_value`).
- A single message carries no tag; send single messages only on a connection that carries one type.
  When a connection carries several fixed-size types, send batches and dispatch on
  `peek_fixed_batch_tag(bytes)` against `fixed_message_tag_v<T>`.
- The view reads in place; the received bytes must not be changed or freed until you are done. The
  bytes must be written by an operation that implicitly creates objects: `memcpy`, reading a socket
  into a byte buffer, or the write functions here.
- The same type can also be an element in an ordinary root (for example `XVector<Quote>` in a
  snapshot); the record bytes are the same in both.
- No exceptions, no allocation.

Cost: a few instructions more than a hand-written struct, several times fewer than the same record
in an `XBuffer<T>` root (`bench/fixedmsg/README.md`).

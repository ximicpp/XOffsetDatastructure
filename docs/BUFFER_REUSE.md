# Reusing one buffer (2.0.0)

When many KB-sized messages are sent and received one by one, the fixed cost of creating and destroying
a buffer per message (mapping, owner registration) exceeds the serialization itself. Besides reusing
mappings with `XBufferPool` ([USER_GUIDE.md](USER_GUIDE.md) section 9), each side can keep one
long-lived buffer and reuse it per message:

```cpp
// Receiver: one receiver per link, one long-lived buffer
XReceiver<XLink::server_peer> rx(cap);
XBuffer<Msg> in;                             // empty until the first reload
for (const std::string& wire : incoming) {
    if (XStatus s = rx.reload(in, wire); !s) { drop(s.error()); continue; }   // reuses in's mapping and registration
    in.read([](const Msg& m) { handle(m); });
}

// Sender
auto out = XBuffer<Msg>::create(16 * 1024, cap);
std::string frame;
for (...) {
    out.reset();                             // clear, rebuild a default-constructed root
    out.edit([&](Msg& m) { fill(m); });
    out.save_verified_into(frame);           // write into frame, reusing its capacity
    send(frame);
}
```

The receiver's link decides the check (`XReceiver`, USER_GUIDE section 8); `rx.reload<XCheck::full>(in,
wire)` asks for the full check on any link.

## Writing a compact wire into a packet (experimental)

A sender with a writable packet slot can write the compact wire after its transport header.
`save_compact_into(std::span<char>)` and `try_save_compact_into(std::span<char>)` (USER_GUIDE
section 9) return the exact wire length, the XBuffer header included. A wire longer than the span
leaves every byte of the span as it was and returns the length it needs, so check that it fits
before publishing the slot:

```cpp
auto payload = std::span<char>(packet).subspan(transport_header_bytes);
auto n = player.try_save_compact_into(payload);
if (n && *n <= payload.size())
    send_packet(packet.data(), transport_header_bytes + *n);
```

An empty span asks for the length. A retry writes the source as it is then. Tight and default
slack and the composing assignments (`xassign`, USER_GUIDE section 9) are supported: the bytes are
those `save_compact_into(std::string&, ...)` writes after the same assignments. Bytes of the span
after the wire stay as they were. The span must not meet the draft, an assignment descriptor or a
source the assignments read (the source object or a block read through it); a span that does is
refused with `XErrc::invalid_state` and left as it was, also when it is short.

## Appending to a transport queue (experimental)

`save_compact_at(queue, offset, ...)` and `try_save_compact_at` write the compact wire at a byte
offset of a string, after the bytes already there, and return the wire's length; the string then
ends with the wire. An offset equal to the string's size appends. A typed buffer knows its root
type; an untyped one takes `save_compact_at<Msg>`.

```cpp
const auto start = queue.size();
queue.append(5, '\0');  // four little-endian length bytes and a message type
const auto body = queue.size();
auto n = battle.try_save_compact_at(queue, body, XCompactOptions{.slack_div = 0},
    xassign(battle.plain_root().attacker, player.plain_root().army));
if (!n) {
    queue.resize(start);  // drop this header and keep the queued messages
    return n.error();
}
const auto length = static_cast<std::uint32_t>(*n);
for (unsigned i = 0; i != 4; ++i)
    queue[start + i] = static_cast<char>(length >> (8 * i));
queue[start + 4] = battle_message_type;
```

The draft and every source are read before the string grows, so the wire holds them as they were
when the call began; what an allocation callback changes while the string grows belongs to a later
message. An offset past the end, or a string object or character allocation that meets the draft,
an assignment descriptor or a source, leaves the whole string as it was (`invalid_argument`,
`invalid_state`). Any other failure cuts the string to `offset`, so no partial wire follows the kept
bytes. A queue with room for the wire takes it without an allocation; when it must grow, it keeps
an eighth of the wire as headroom, so the next wire of about this size fits. A transport header may
have any length. On receive, `view` needs the wire on an 8-byte boundary (USER_GUIDE section 8); a
verified load takes an unaligned byte range.

The composing `save_compact_into(std::string&, options, xassign(...)...)` has the same
precondition on its output. Builds with `XBUFFER_SAVE_SELF_CHECK` (part of `XBUFFER_HARDENED`)
check all of it and read the inputs before the string grows, as the offset form always does; other
builds check the output against the draft only.

## Receiving directly into a reused slot (low-level interface)

A reload needs one contiguous wire first, and the library then copies the payload into the buffer. A
transport layer can skip this copy and write received bytes straight into the buffer. This is part of the
low-level interface (USER_GUIDE section 11, reached through `raw()`): it carries no stability promise.

```cpp
XWireHeader h = read_header(conn);           // receive the 40-byte wire header first: used size, extent count
auto t = in.raw().begin_verified_reload<Msg>(h.used_bytes, h.extent_count);
auto image = t.image_bytes();                // the image [0, used_bytes), header first
std::memcpy(image.data(), &h, sizeof h);
if (h.extent_count == 0) {
    recv_exact(conn, image.subspan(sizeof h));   // dense: the rest of the image in one piece
} else {
    recv_exact(conn, t.extent_bytes());          // sparse: the extent table, then each extent at its offset
    for_each_extent(t.extent_bytes(), [&](std::uint32_t o, std::uint32_t n) { recv_exact(conn, image.subspan(o, n)); });
}
t.complete(image.size(), t.extent_bytes().size());
t.finish();                                  // the full check, the same validator as XBuffer<T>::load
in.read([](const Msg& m) { handle(m); });
```

- Acceptance, validation, the rejection set and the result are exactly the same as a full-check reload
  of the same wire.
- `image_bytes()` is the image `[0, used_bytes)`, the wire header included: a dense wire goes there whole.
  Offsets in a sparse wire's extent table are image offsets; the extent at offset `o` goes to `o` of
  `image_bytes()`.
- `complete()` reports the bytes actually written; for a sparse wire the image count includes the gaps,
  that is, the image's length after all extents have landed (`used_bytes`). A message shorter or longer
  than its header declares, not calling `complete()`, mismatched counts, or declared lengths that disagree
  with the header are all rejected.
- Destroying the token before `finish()` (for example when the connection drops midway) equals a failed
  reload: the buffer becomes empty, with no usable root.
- From begin until `finish()` succeeds, the buffer has no usable root; during that time the buffer must
  not be used, moved or destroyed, and a buffer can have only one token at a time.
- begin does not zero: a dense image is overwritten in full by the transport layer; for a sparse wire,
  finish clears only the parts of the gaps dirtied by old content (pages never exposed are zero anyway).
- The extent table goes into scratch kept by the buffer (returned together with the validation bitmaps by
  the low-level `release_reload_scratch()`), so dense wires request no host memory per message.
- A transport layer writing according to the unvalidated extent table must check itself that each extent
  falls inside `image_bytes()`; an out-of-range table is always rejected at finish.

## Semantics

- `XBuffer<Msg> in;` has no storage until the first reload, which gives it storage as
  `rx.load<Msg>(wire)` would, from the receiver's `MaximumCapacity` (a wire above that limit is
  refused with `capacity_exceeded`, and `in` stays without storage). From then on `in` has its own
  limit, `in.maximum_capacity()`, and later reloads are bounded by it.
- A full-check reload accepts and rejects exactly what `XBuffer<T>::load(wire, that buffer's
  maximum capacity)` does (the same validator, the same rejection set). A wire larger than the buffer's
  `maximum_capacity()` is rejected with `capacity_exceeded` before anything is copied.
- `reset()` is equivalent to `create(current size, current maximum capacity)`.
- The output of `save_verified_into(out)` is byte-identical to `save_verified()`; `out` is a copy owned
  by the caller, unaffected by later changes to the buffer.
- After reuse, bytes left by earlier content never show up in the new content: gaps in the wire, the tail
  and bytes grown later all read as zero.

## Invalidation rules

After a reload or `reset()`:

- Plain references (from `plain_root()` or a scope), element pointers or references, `string_view`s from
  `view()` and borrowed spans obtained earlier are all invalid and must not be used again;
- Proxies of the old content are stale (reads give value-initialized results, writes return false and
  record `stale`); take `root()` again (USER_GUIDE section 3.5);
- The buffer's address does not change; the exception is a buffer in a movable slot receiving content
  that does not fit, which first switches storage (see USER_GUIDE section 3.4).

## Failure

When a reload fails, it returns the code and message of the failed check (for a full-check reload, the
same as `XBuffer<T>::try_load` on that wire), and the buffer becomes empty with no usable root: `has_root()` returns false, and `plain_root()` and `save_verified()`
throw `XException`. Afterwards a reload or `reset()` can be called again. The old content is not kept;
when "keep the old content on failure" is needed, build a new buffer with `XReceiver::load` or
`XBuffer<T>::load`.

## In-process copies: `clone()` and `clone_into()`

```cpp
auto copy = buf.clone();      // a new XBuffer<T>
buf.clone_into(scratch);      // reuses scratch (an XBuffer<T> of the same T)
```

- `clone()` creates a new owner with the same size, `maximum_capacity`, growth policy and pool as the
  source, and copies the source's used region over; `clone_into(dst)` copies the same content into dst,
  reusing dst's mapping, address and owner registration; dst's `maximum_capacity` and growth policy do
  not change, and its size becomes the source's size (not above dst's limit).
- The free blocks are carried over as they are (an incomplete free state stays incomplete), so when the copy and
  the source then make the same changes, allocation positions and bytes are identical; the
  `save_verified` output equals the source's. The verified root carries over too.
- It does not go through a wire and does not validate: the source is a buffer in use in this process, and
  its bytes are trusted as they are.
- The copy and the source are independent; changing or destroying either does not affect the other. Bytes
  left by dst's previous content never show up in the copy: the tail beyond the used region and bytes
  grown later all read as zero.

Invalidation rules: after `clone_into(dst)`, plain references, element pointers or references,
`string_view`s from `view()` and borrowed spans into dst's previous content are all invalid; dst's epoch
increments and its proxies taken before are stale (take `root()` again, USER_GUIDE section 3.5); dst's
address does not change. `clone()`
does not change the source, and references into the source stay valid.

Failure:

- The source of `clone_into(dst)` is dst itself: throws `XException`, the buffer is unchanged.
- The source's used region exceeds dst's `maximum_capacity`, or the system allocation fails: throws
  `XBadAlloc`.
- The source has no arena: throws `XException`.
- Except for self-copy, after a failed `clone_into` dst is an empty arena with no root (the same as a
  failed reload); afterwards `clone_into`, a reload or `reset()` can be called again.
- A failed `clone()` only throws; the source is unchanged.
- `try_clone()` and `try_clone_into(dst)` return the same failures as `XResult` / `XStatus`.

Inside a pin scope (`edit`, `read`, `build`) of a build with pin quarantine (`XBUFFER_HARDENED=1`),
`clone` and `clone_into` refuse with `borrowed`. `try_checkpoint()` and `try_checkpoint_into(dst)`
(experimental, USER_GUIDE section 9) copy there: the copy is the source as the scope will leave it,
the blocks the scope freed so far free in the copy's directory (the copy can reuse them at once),
while the source keeps them untouched until its outermost scope closes. A later edit of the source
leaves the copy as it was. They return every failure, without exceptions too. In other builds they
copy as `try_clone()` and `try_clone_into(dst)`. The same holds for a reused output of
`save_verified_into` with `{.scoped_checkpoint = true}`: when its capacity holds the image and the
free directory needs neither to move nor to grow, the dense image is written into it directly, with
no temporary copy.

## Memory

Reuse does not automatically return committed pages: after receiving a large message and then small
ones, the pages the large message used stay committed. To return them, call `reclaim_tail_pages()`
(storage tuning, USER_GUIDE section 9: releases whole pages after the logical end), or destroy the buffer.

Validation uses two bitmaps (one bit per 8 bytes, one for live blocks, one for holes). For payloads up to
32 KiB the bitmaps are on the stack and no host memory is requested. For larger payloads, a full-check
reload uses a block of bitmap memory kept by the buffer itself, which grows to the largest payload
received and is then reused as is, so looping reloads no longer request validation memory from the host
allocator per message. This memory is only temporary host-side memory, not in the payload and not on the
wire; it is freed with the buffer. Wires in canonical layout (no holes, blocks laid end to end in
visiting order, such as the output of `save_compact` with `slack_div = 0`) take the cursor path, which
records only one offset, does not touch the bitmaps, and requests no validation memory at any size. Other
wires take it up to their first gap: the free blocks are checked after the live blocks, each against both
bitmaps.

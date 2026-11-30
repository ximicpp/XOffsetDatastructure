# Reusing one XBuffer (2.0.0-preview.8, experimental API)

When many KB-sized messages are sent and received one by one, the fixed cost of creating and destroying
an `XBuffer` per message (mapping, owner registration) exceeds the serialization itself.
Besides reusing mappings with `XBufferPool`, each side can keep one long-lived buffer and reuse it per
message:

```cpp
// Receiver
XBuffer in = XBuffer::create<Msg>(16 * 1024, cap);
for (const std::string& wire : incoming) {
    in.reload_verified<Msg>(wire);          // full validation, reuses in's mapping and registration
    handle(in.root<Msg>());
}

// Sender
XBuffer out = XBuffer::create<Msg>(16 * 1024, cap);
std::string frame;
for (...) {
    Msg& m = out.reset<Msg>();              // clear, rebuild a default-constructed root
    fill(m);
    out.save_verified_into<Msg>(frame);     // write into frame, reusing its capacity
    send(frame);
}
```

`TypedXBuffer<T>` has `reload_verified(wire)`, `reset()` and `save_verified_into(out)` with the same
names.

For compact and composed messages, the same string can serve a large snapshot and the next small
update. On C++20 the writer starts from the previous message length. For similarly sized frames
it can initialize up to 4 KiB of additional reserved space, so a slightly larger player snapshot
usually takes one traversal. When a frame does not fit, the writer measures its live objects. A tight compact save (`slack_div = 0`) sizes a new output from the live objects, including
when a small inventory still owns a large allocation.

A composed string save reads the draft and every selected source as they stood
when writing began. If growing the output runs a host allocation callback, changes
made by that callback belong to a later message. The string object and its
retained character allocation must be disjoint from the draft, the assignment
descriptors and the source bytes read by those assignments. An overlap leaves
the original string intact. With a separate output, a failed composed save
clears the string. Both the throwing and status-returning APIs follow this rule.

## Writing a compact wire into a packet

A sender with a writable packet slot can encode after its transport header. The return value is
the exact wire length, including the XOffset header. Check that it fits before publishing the slot.

```cpp
auto payload = std::span<char>(packet).subspan(transport_header_bytes);
auto n = player.try_save_compact_into(payload);
if (n && *n <= payload.size())
    send_packet(packet.data(), transport_header_bytes + *n);
```

A short span retains every byte. Passing an empty span queries the required size. A retry encodes
the source's current state. Both tight and default slack, and assignments made with `xassign`,
are supported. The slot must be outside the draft. When an assignment reads from another
buffer, the slot may occupy a separate block in that buffer. An overlap with an assignment
descriptor, source value or block read through that value returns `XErrc::invalid_state`,
including when the slot is short. The check covers the whole supplied slot. Bytes after a
successful wire remain available for the next message.

For a loadout with fixed skill slots, a single save can project a reward into a slot and update
the tick in the outgoing packet. Inline array elements and entire rows are valid assignment targets.
Every source is read from the original state, including a neighboring slot in the same loadout.
To replace a row and adjust one entry in it, adjust the donor row before saving.

## Appending to a transport queue

A sender can write directly after an existing transport header with
`try_save_compact_at`. The offset is a byte position in the current string.
The call keeps every preceding byte, replaces the old suffix with one compact
wire and returns the length of that wire. An offset equal to the string length
appends. A typed buffer infers its root type. An untyped buffer takes
`try_save_compact_at<Msg>`.

```cpp
const auto start = queue.size();
queue.append(5, '\0');  // four little-endian length bytes and a message type
const auto body = queue.size();
auto n = battle.try_save_compact_at(queue, body, XCompactOptions{.slack_div = 0},
    xassign(battle.plain_root().attacker, player.plain_root().army));
if (!n) {
    queue.resize(start);  // discard this header and keep the queued messages
    return n.error();
}
const auto length = static_cast<std::uint32_t>(*n);
for (unsigned i = 0; i != 4; ++i)
    queue[start + i] = static_cast<char>(length >> (8 * i));
queue[start + 4] = battle_message_type;
```

Both the string object and its character allocation must be separate from the
draft, assignment descriptors and all source bytes read by the assignments.
Overlapping storage or an offset past the end leaves the entire string intact.
Other errors truncate it at the supplied offset. Reserving space in a send
queue lets successive messages reuse that allocation. If the wire needs more
room, the writer captures its bytes before growing the queue. On C++20, an append that uses a size
estimate drops the old estimate after a sharp decrease in message size. A transport
header may have any byte length. On receive, an in-place `view` needs a suitably
aligned wire address. A verified load can consume an unaligned byte range.

## Receiving directly into a reused slot

`reload_verified(wire)` needs one contiguous wire first, and the library then copies the payload into the
buffer. The transport layer can skip this copy and write received bytes straight into the buffer:

```cpp
XWireHeader h = read_header(conn);           // receive the 40-byte wire header first: used size, extent count
auto t = in.begin_verified_reload<Msg>(h.used_bytes, h.extent_count);
auto image = t.image_bytes();                // the image [0, used_bytes), header first
std::memcpy(image.data(), &h, sizeof h);
if (h.extent_count == 0) {
    recv_exact(conn, image.subspan(sizeof h));   // dense: the rest of the image in one piece
} else {
    recv_exact(conn, t.extent_bytes());          // sparse: the extent table, then each extent at its offset
    for_each_extent(t.extent_bytes(), [&](std::uint32_t o, std::uint32_t n) { recv_exact(conn, image.subspan(o, n)); });
}
t.complete(image.size(), t.extent_bytes().size());
t.finish();                                  // the same validator as reload_verified
handle(in.root<Msg>());
```

- Acceptance, validation, the rejection set and the result are exactly the same as calling
  `reload_verified<T>()` on the same wire.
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
  `release_reload_scratch()`), so dense wires request no host memory per message.
- A transport layer writing according to the unvalidated extent table must check itself that each extent
  falls inside `image_bytes()`; an out-of-range table is always rejected at finish.

## Semantics

- Acceptance and validation of `reload_verified<T>(wire)` are exactly those of
  `load_verified<T>(wire, that buffer's MaximumCapacity)` (the same validator, the same rejection set). A
  wire larger than the buffer's `maximum_capacity` is rejected with `XBadAlloc`.
- `reset<T>()` is equivalent to `create<T>(current size, current MaximumCapacity)`.
- The output of `save_verified_into<T>(out)` is byte-identical to `save_verified<T>()`; `out` is a copy
  owned by the caller, unaffected by later changes to the buffer.
- After reuse, bytes left by earlier content never show up in the new content: gaps in the wire, the tail
  and bytes grown later all read as zero.

## Invalidation rules

After calling `reload_verified`, `begin_verified_reload` or `reset`:

- Root references, element pointers or references, `string_view`s from `view()` and borrowed spans
  obtained earlier are all invalid and must not be used again;
- `XHandle`s re-resolve against the new content (the same rule as after move assignment);
- The buffer's address (`get_address()`) does not change; the exception is a buffer in a movable slot
  receiving content that does not fit, which first switches storage (see USER_GUIDE section 3.4); the
  address then changes, and `epoch()` still increments.

## Failure

When `reload_verified` fails, it throws the same kinds of exceptions as `load_verified`, and the buffer
becomes empty with no usable root: `root<T>()` and `save_verified<T>()` throw `XException`, and
`has_root<T>()` returns false. Afterwards `reload_verified` or `reset<T>()` can be called again. The old
content is not kept; when "keep the old content on failure" is needed, keep using `load_verified` to build
a new buffer.

## In-process copies: `clone()` and `clone_into()`

```cpp
XBuffer copy = buf.clone();   // new owner
buf.clone_into(scratch);      // reuses scratch
```

`TypedXBuffer<T>` has `clone()` and `clone_into(TypedXBuffer<T>&)` with the same names.

- `clone()` creates a new owner with the same size, `maximum_capacity`, growth policy and pool as the
  source, and copies the source's used region over; `clone_into(dst)` copies the same content into dst,
  reusing dst's mapping, address and owner registration; dst's `maximum_capacity` and growth policy do
  not change, and its size becomes the source's size (not above dst's limit).
- The free blocks are carried over as they are (an incomplete free state stays incomplete), so when the copy and
  the source then make the same changes, allocation positions and bytes are identical; the
  `save_verified` output equals the source's. Typed root access and schema binding carry over too: an
  unvalidated source still only allows `unsafe_root<T>()` after copying.
- A clone taken while an edit holds retired blocks records those blocks in the destination's free
  directory. The destination can reuse them immediately. In the source they remain reserved until
  the outermost pin closes. A later edit of the source leaves the clone at the captured state.
- It does not go through a wire and does not validate: the source is a buffer in use in this process, and
  its bytes are trusted as they are.
- The copy and the source are independent; changing or destroying either does not affect the other. Bytes
  left by dst's previous content never show up in the copy: the tail beyond the used region and bytes
  grown later all read as zero.

Invalidation rules: after `clone_into(dst)`, root references, element pointers or references,
`string_view`s from `view()` and borrowed spans into dst's previous content are all invalid;
`dst.epoch()` increments, `XHandle`s re-resolve against the new content; dst's `get_address()` does not
change. `clone()` does not change the source, and references into the source stay valid.

Failure:

- The source of `clone_into(dst)` is dst itself: throws `XException`, the buffer is unchanged.
- The source's used region exceeds dst's `maximum_capacity`, or the system allocation fails: throws
  `XBadAlloc`.
- The source has no arena: throws `XException`.
- Except for self-copy, after a failed `clone_into` dst is an empty arena with no root (the same as a
  failed `reload_verified`); afterwards `clone_into`, `reload_verified` or `reset<T>()` can be called
  again.
- A failed `clone()` only throws; the source is unchanged.

## Memory

Reuse does not automatically return committed pages: after receiving a large message and then small
ones, the pages the large message used stay committed. To return them, call `reclaim_tail_pages()`
(releases whole pages after the logical end), or destroy the buffer.

Validation uses two bitmaps (one bit per 8 bytes, one for live blocks, one for holes). For payloads up to
32 KiB the bitmaps are on the stack and no host memory is requested. For larger payloads,
`reload_verified(wire)` (without the `upstream` argument) uses a block of bitmap memory kept by the
buffer itself, which grows to the largest payload received and is then reused as is, so looping reloads
no longer request validation memory from the host allocator per message. This memory is only temporary
host-side memory, not in the payload and not on the wire; it is freed with the buffer, and can be
returned early with `release_reload_scratch()`. `load_verified` and `reload_verified` with an
`upstream` memory resource request a block from it instead. Wires in canonical
layout (no holes, blocks laid end to end in visiting order, such as the output of
`XCompactor::compact`) take the cursor path, which records only one offset, does not touch the bitmaps,
and requests no validation memory at any size. Other wires take it up to their first gap: the free
blocks are checked after the live blocks, each against both bitmaps.

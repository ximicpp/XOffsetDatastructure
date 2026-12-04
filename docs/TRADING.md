# Trading systems with XBuffer: the state layer

This guide describes how to build the state layer of a C++ trading system on XBuffer: the order
books, the resting orders and their order-id index, quotes, positions and risk usage that a feed
handler, a strategy, a risk process and a monitor all need, and how that state reaches a replica,
a late joiner, a checkpoint file and the other processes of the same machine. The library's side of
every pattern runs in [`examples/trading/trading_state.cpp`](../examples/trading/trading_state.cpp),
a single program that models the processes as objects and passes everything between them as the
bytes a socket or a shared memory region would carry. It runs under CTest (`example_trading_state`,
label `examples`). Its replica replays the gateway's stream with the primary's code (the default of
section 6) and sends deltas to a dashboard that runs no order book logic (where section 6 keeps
deltas).

Read [GETTING_STARTED.md](GETTING_STARTED.md) first (server-to-server and server-to-client use) and
[GAME_SERVER_ARCHITECTURE.md](GAME_SERVER_ARCHITECTURE.md) for the same ideas in a game back end.
Three parts used here are experimental add-ons that may change in any 2.x release
([USER_GUIDE.md](USER_GUIDE.md) section 9): the order-id index `XIdIndex`, shared memory
publication (`xbuffer_shm_publish.hpp`) and `XBuffer<T>::prefault()`. Fixed-size messages
([FIXED_MESSAGE.md](FIXED_MESSAGE.md)) are an add-on as well.

## 1. Where it fits, and where it does not

| Part of the system | Use XBuffer? | How |
| --- | --- | --- |
| State: books, resting orders, order-id index, quotes, positions, risk usage | Yes: this is the home | One buffer per shard, changed in place (sections 3 and 4) |
| Replicas, snapshots, late joins, checkpoints, readers on the same machine | Yes | A replica replays the gateway's stream into its own buffer, whose bytes are the snapshots, checkpoints and shared memory publications; deltas where replay does not fit (sections 6 to 9) |
| Hot path: feed gateway to state, strategy to order gateway | Only the fixed-size messages | Records sent as their own bytes, as fast as a hand-written struct (section 5) |
| Exchange protocols (ITCH, OUCH, FIX, SBE, MDP3) | No | Decode once at the edge into your own records; encode once on the way out |
| Network transport (multicast, reliable UDP, kernel bypass) and message rings | No | Yours; XBuffer gives the bytes to send |
| Processes written in Python or Java, big-endian machines | No | Convert at the boundary; XBuffer is C++ on 64-bit little-endian machines |

The conversion at the exchange edge is the one every format pays. What XBuffer removes is the
conversions inside the system: the state is never turned into a snapshot format and back, because
its bytes already are the snapshot.

## 2. Reference architecture

```
 exchange --> feed gateway --+-- one sequenced stream --> state primary    (one shard: one buffer, one thread;
              decodes once,  |   of fixed messages                          applies the messages, nothing else)
              keeps recent   |
              packets        +-- the same stream -------> replica: applies the same messages in order
                                                            |         |             |               |
                late joiners <------------------------------+         |             |               +--> takeover: clone_into a
                (compact snapshot, reload)                            |             |                    prefaulted standby
                checkpoint files <------------------------------------+             |
                (compact, every N s)                                                |
                strategy, risk, monitor <--- shared memory, or shared deltas <------+  (publish every 10 ms or more)
                (lease read in place, or copy)
```

The rule that holds it together: **the primary only applies the stream.** The feed gateway numbers
its messages and sends the same stream to the primary and to the replica; the replica applies it in
order with the same code and so reaches the same state. The primary touches nothing, encodes nothing
and never stalls for a snapshot: its hot path is the update itself. Every snapshot, late join,
checkpoint and same-machine read is served by the replica, whose state's bytes already are the
snapshot. Deltas are for the state that replay does not fit (section 6). A small deployment without
a replica copies the state once with `clone()` (a pause of one memory copy) and saves or sends the
copy on another thread: the copy is another buffer, so the one-thread rule (section 11) holds.

## 3. Cutting the state into buffers

**One buffer per shard.** Shard by instrument or product, and keep all the books of a shard, its
order-id index and its quotes in one `XBuffer`, updated by one thread. Do not give each book a
buffer of its own: the roots of separate buffers sit at the same offset within their mappings and
compete for the same cache sets; one buffer per book took 1.7 to 2.2 times the time of a
hand-written pool ([DEPLOYMENT.md](DEPLOYMENT.md) section 5). A buffer holds at most 2 GiB; a market
larger than that is more shards. Reference data (instrument definitions, limits) that changes
rarely is a shard of its own: a joiner takes it whole, and its changes reach the replica like any
other shard's.

**Inside the shard: pools linked by numbers, not nested queues.**
[`trading_schema.hpp`](../examples/trading/trading_schema.hpp) lays a book out as a hand-written
order book would be:

- a slot pool of resting orders (`XVector<Slot>`, sized for the worst day) with a free list;
- the price levels of each side in a sorted array (`XVector<Level>`, best last), each level holding
  the head and tail of its queue;
- each queue linked through slot numbers in the slots (`next`, `prev`), not pointers, so the bytes
  mean the same thing in every process;
- one order-id index for the shard (`XIdIndex`, positions `book << 24 | slot`).

The exchange's cancels, executions and deletes name an order by its number only, so a state that
applies them needs an index from order number to order. Keeping the index **in the buffer** is what
makes it travel with the state: a replica, a late joiner and a promoted replica have it as they
arrive. Kept outside, every joiner rebuilds it (in the trading bench, 4.4 ms warm and 15 ms cold on
a cloud VM for 283,000 orders; the joiner with the index in the buffer was ready in 1.3 ms warm
against 6.4 ms) and so does a promoted replica (18 to 29 ms against 0.01 ms)
([bench/hft/README.md](../bench/hft/README.md), "Order index in the buffer (V1b)").

A nested layout (each level an `XVector<Order>`) is smaller on the wire, but it needs the price and
side of an order to find it, which the exchange does not send with a cancel. Use it for state that
is not looked up by order number.

## 4. Sizing before the open

A trading day must not stall on a growth: a vector that outgrows its block is copied, and an index
past its load limit places every id again. Size everything for the worst day before the open, then
make the pages resident:

1. Create the buffer with a limit (`maximum_capacity(bytes).with_growth(XGrowPolicy::Automatic)`)
   and reserve every pool, every level array and the index: `pool.reserve(n)`,
   `levels.reserve(n)`, `index.reserve(ids, key_of)`. `reserve` sizes the index for a load of at
   most 0.6 (283,000 ids take 2^19 entries, 2 MiB).
2. Call `buf.prefault()`. Each page of the buffer's storage is written once, so the session takes
   no page fault on it: on a cloud VM the ten-minute trading bench took 5,825 faults without it,
   429 with it. The call takes milliseconds, so it belongs before the open, not on a hot path.
3. On Linux, build a long-running state service with `XBUFFER_RETIRE_DISCARD_BYTES=0`. By default
   the pages of a retired block of 16 KiB or more go back to the OS and fault again when the block
   is reused (the 429 above); with the switch at 0 the bench took 0. The switch is part of the
   configuration check, so the whole program uses one value.
4. During the session, insert with `try_insert`, which never grows and returns false when the
   index is full (handle it as an exhausted reservation, as `examples/trading` does). `insert`
   doubles the table past 7/8 load, which is a stall of milliseconds on a large table.

What prefaulting saves depends on what a fault costs: about 2 microseconds on a cloud VM, much less
on an Apple M4 (USER_GUIDE section 9, "Prefault before a latency-critical period"). The longest
stall left is a pool that outgrows its reservation; only a larger reservation removes it.

## 5. The hot path: fixed-size messages

Market data and orders on the hot path are fixed-size messages: records of scalars, enums, arrays
and records of those, with no container and no implicit padding. They are sent as their own bytes,
one record or a batch with an 8-byte header (count and type tag), and read where they landed, with
no copy ([FIXED_MESSAGE.md](FIXED_MESSAGE.md)). The reader checks the length, the alignment and the
type tag; there is nothing else to check, because the bytes hold no offsets.

- One record type serves the whole chain: `trading::Order` is the payload of the gateway's
  `OrderUpdate` and the order inside a pool slot, so no code converts between a message type and a
  state type.
- The ring or socket that carries them is the application's (a single-writer ring in shared
  memory, a kernel-bypass socket); the library has no message queue.
- The general XBuffer path (a buffer per message, `save_verified_into`, `reload`) costs several
  times a raw struct per message; it is not for the hot path.
- The handshake (section 10) runs once per connection, before the first message, and is what
  refuses a peer built from another version of the records.

## 6. Replication: replay, and deltas where replay does not fit

**Replay is the default.** The gateway gives every message a sequence number and sends the same
stream to the primary and to the replica (two readers of one ring, or two subscribers of one
multicast group). The replica applies each message with the primary's code, in order, so after a
sequence number it holds the state the primary held after it. Its cost is the update itself, the
same as on the primary, and the primary pays nothing for it. In the example both run one class,
`Shard`, with its touches off on the primary.

- **Gaps.** A replica that finds a sequence number missing asks the gateway for it (the gateway
  keeps its recent packets for this and for a takeover, section 10); one that fell too far behind
  reloads a snapshot from another replica and goes on from that snapshot's sequence number
  (section 7).
- **Drift checks.** Replay relies on the update being deterministic: the same messages on the same
  state give the same state. Check it now and then: the primary and the replica compare a digest of
  their values at the same sequence number, or two replicas compare with each other, which keeps
  the pass off the primary. A digest is a pass over the state, so not every period (section 8:
  compare values, not bytes).
- **Why replay and not deltas.** A delta costs the primary its touches and an encode, and the
  replica an apply, on top of the update that replay costs. An order book's updates are cheap and
  deterministic, so replay is the cheaper path, and no tuning of the delta brings it level: in the
  trading scorecard the touches alone took an update from 323 to 823 instructions, and touches,
  encode and apply came to 7.5 times the replay ([PERFORMANCE.md](PERFORMANCE.md) section 5).

**Deltas where replay does not fit.** Send what changed instead when:

- the readers do not run the order book's logic (a risk view, a dashboard): the replica touches
  what its replay changes and sends them deltas (the example's `Dashboard` applies `touched_only`
  deltas; a reader that keeps records of its own takes shared deltas,
  [SHARED_DELTA.md](SHARED_DELTA.md)), so the cost is on the replica, not on the primary;
- an update is not deterministic (timers, floating point, external input) or costs much more than
  its result;
- the two ends run different versions of the logic, as during a rolling upgrade (section 10).

The side that changes the state applies a period's messages (1 to 10 ms of feed time) in one
`edit()`, touches what it changed, and writes one delta:

```cpp
XDeltaOptions o;
o.touched_only = true;                // compare only the 64-byte blocks touched since the last delta
buf.save_delta_into(delta, base, o);  // the first delta of a baseline is a key delta: the whole state
```

- **Touch what you change**: `buf.touch(slot)`, `buf.touch(level)`, `buf.touch(book.free_head)`, as
  `Shard::add` and `Shard::reduce` do on the example's replica. `XIdIndex` touches its own writes
  (an insert, the run an erase moves back, the whole table on a growth). A container that moved
  past its reservation needs `buf.touch(container)`. Each touch costs instructions on the update
  path.
- **Encode cost**: with `touched_only` the delta compares only what was touched
  ([DELTA_SYNC.md](DELTA_SYNC.md) section 1, "Touched changes only"), so its cost follows the
  period's changes. In the trading bench a 1 ms delta encoded in 1.8 to 1.9 microseconds at the
  median on a cloud VM and about 0.94 on an Apple M4; the 99th percentile, a busy millisecond, took
  40 to 45 microseconds on the cloud VM and 14 on the M4 (`bench/delta/README.md`, "The trading
  replica").
- **The receiver** applies it with `XReceiver<XLink::server_peer>::apply_delta(state, delta, cursor)`.
  A delta that does not follow the receiver's state (a lost delta) is refused with
  `delta_base_mismatch`; the receiver asks for a key delta (`base.reset()` on the sender).
- **Digests are a full pass.** `XDeltaOptions::digest` makes the delta carry a hash of the whole
  payload, which the receiver compares with its own: one pass over the state on each side, 8 to
  10 ms for the bench's 18 MB on a cloud VM. Send it about once a minute, or compare two receivers
  with each other instead.
- **Bytes.** Deltas were half the bytes of the event stream at 1 ms periods before compression, but
  the event stream compresses better (after zstd the deltas were 0.97 to 1.21 times its size). A
  receiver of deltas equals its sender byte for byte and runs none of its logic.

## 7. Late joiners and snapshots

A process that starts during the session (risk, a monitor, a new replica) does the handshake, asks
the replica for a snapshot and its sequence number, reloads it, and applies the stream from the
next sequence number on (asking again when it finds a gap):

```cpp
replica.save_compact_into(snapshot);                   // on the replica
XReceiver<XLink::server_peer> rx(state_capacity());    // on the joiner: a trusted server link
if (!rx.reload(joiner, snapshot)) ask_again();         // into a buffer allocated before
```

- **Snapshots of trading state use `save_compact_into`.** It writes the live objects only. The
  default emission of `save_verified_into` decides by the buffer's free blocks and does not count
  the spare capacity of nested containers, so it can send the whole image (20.9 MB against
  13.5 MB for the nested order books of the bench; USER_GUIDE section 4).
- **A joiner that changes the state** (a new replica) reserves the day's sizes again after the
  reload and prefaults the buffer, as the example's `Replica::join` does: the snapshot holds the
  live objects only, so its pools and level arrays would otherwise grow during the session.
- **Check tier.** Between servers that trust each other the receiver's default is `admit`: it
  checks the framing of the wire bytes (header, sizes, the root's placement), not every object in
  them. The receiver of a link that is not trusted uses the full check, and then rebuilds the
  order-id index locally (`index.rebuild(pool_size, key_of, live)`): the index never reads or
  writes outside its table on any bytes, but a table built by someone else can be arranged so that
  lookups slow down, and its hash is fixed and public.
- **A joiner that keeps its memory** (a buffer reloaded again, not destroyed) reloads into pages it
  already has; prefault it at start-up like the primary.

## 8. Checkpoints and replay

The replica writes a compact save every N seconds (`save_compact_into` to a file); jumping to a
moment loads the latest checkpoint at or before it and replays the stream from there. With the
bench's nested order books, a checkpoint every 10 seconds took 773 MB for ten minutes (147 MB
after zstd) and a jump took 3.1 ms at the median on an Apple M4 and 8.2 ms on a cloud VM; compact
checkpoints beat whole images on both disk and load time
([bench/hft/README.md](../bench/hft/README.md), "Replay checkpoints (V3)"). A file is not a trusted
peer: load it with the full check.

**Compare states by a digest of their values, not by their bytes.** Two buffers that reached the
same state by different edits (a replay from a checkpoint and the live primary, two separately built
states) can hold different bytes: blocks are placed in the order they were allocated, containers
keep the spare capacity their history gave them, and padding bytes are copied as they are. Only a
replica kept by deltas is guaranteed to equal its primary byte for byte. The example's
`digest(const ShardState&)` hashes what the state says (sequence, quotes, every level and order).

## 9. Readers on the same machine: shared memory publication

Strategy, risk and monitoring processes on the replica's machine read its state through
`xbuffer_shm_publish.hpp` (Linux and Apple systems): the replica's `XShmPublisher<T>` saves the
compact wire into one of K slots of a shared memory region every period (10 ms or more: each
publication is a whole compact save, about 2.6 ms for a 17 MB book on a cloud VM and 1.4 ms on an
Apple M4), and readers read the latest complete publication.

- **Lease read**: `reader.read(f)` calls `f` with an `XView<T>` of the latest publication, in place
  and with no copy, while the reader holds a lease on the slot; the writer never writes a leased
  slot. A lease read reached its first field in 34 ns at the median and 276 ns at the 99th
  percentile on a cloud VM ([bench/shm/README.md](../bench/shm/README.md)). Read what you need and return: with K slots,
  K - 1 leases on older publications make the writer skip a publication.
- **Copy read**: `reader.copy_into(mine)` copies the latest publication into a buffer of the
  reader's own, for a reader that keeps a state for long.
- **Checks**: opening the region compares its type and schema hash with the reader's, as the
  handshake does, so a process from another build is refused. Reads check the framing only
  (`admit`): the readers trust the writer on their own machine.
- **Rules**: one writer per region; an `XShmReader` is used by one thread of the process that
  opened it; writer and readers run in one PID namespace; the writer calls `reap()` on a timer to
  free the entries of readers that died.

## 10. Failover, versions and deployment checks

**Promoting the replica.** At the open the replica creates a standby buffer with the primary's
size and limit and prefaults it. When the primary fails, `replica.try_clone_into(standby)` makes
the standby the new primary, with its index ready; the new primary applies the messages after its
sequence number from the gateway's recent packets (the gap) and goes on with the stream, while the
replica goes on replaying it. A copy into a prefaulted standby took 7.2 ms against 24.9 ms for
`clone()` on a cloud VM (1.4 against 2.6 ms on an Apple M4). Under replay the replica's own state
is already current: the copy is there to leave a state that stops at the takeover's sequence number
and that nothing writes any more, from which a new replica gets its snapshot while the new primary
goes on without a pause. A deployment that builds a new replica from the latest checkpoint and the
gateway's kept packets instead (the gateway then keeps at least one checkpoint interval of packets)
hands the replica's buffer itself to the new primary and saves that copy; the new primary then calls
`stop_delta_tracking()` (experimental) on it, so that the touch log the replica kept for its delta
readers costs its updates nothing. The example checks that the new primary's digest equals the
failed primary's last; its new replica reloads a compact snapshot of the stopped state, replays the
gateway's packets after it, takes the shared memory region over (`XShmPublisher<T>::open`) and
sends the dashboard a key delta.

**Handshake on every link.** Every connection, the hot path's included, starts with the schema
handshake (`make_schema_hello`, `accept_schema_hello`, [SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md)
section 2): a process built from another layout of a record, with other field names, or from another
order-id hash (the wire signature names it: `xidindex[h:fib64]`) is refused before it reads a byte.
This is the deployment check: a stale build that a rollout missed cannot connect, and cannot open
the shared memory region either (the example's `stale` namespace shows both).

**Change the meaning, change the name.** The handshake compares layouts and field names; it cannot
see that a field kept its name and changed its meaning, as when a deployment reuses a flag for a new
purpose and the servers that missed the rollout act on the old one. So a field that changes meaning
gets a new name (or a new field is added and the old one is left unused): the old build is then
refused by name.

**Spare bytes by record kind.**

- Records that live long and exist a few times per shard (the root, `Quote`, a position or limit
  record) end with `XSpare<N>`. A later version takes its fields from the spare bytes and declares
  the family (`XBUFFER_SCHEMA_FAMILY`), and the old and new versions exchange deltas during a rolling
  upgrade: upgrade the replica, promote it, then upgrade the old primary. (The example runs one
  version and has no spare bytes.)
- Records multiplied by the number of orders or levels (`Order`, `Slot`, `Level`) keep no spare bytes:
  they would cost cache in every slot. Changing one of them is a new generation: both ends upgrade
  together ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md) sections 1 and 6).

`XBUFFER_PIN_SCHEMA` lines in the schema header ([SCHEMA_PINS.md](SCHEMA_PINS.md)) make every
compiler that builds it check the layout, so a toolchain that would lay a record out differently
fails to compile.

## 11. Threads

- One buffer, one thread: the primary's thread owns the shard's buffer and its index, and the
  replica's thread owns the replica's buffer, its index and the baselines of the replica's delta
  readers ([USER_GUIDE.md](USER_GUIDE.md) section 3.6). Other threads and processes read the
  replica's state (a publication, a delta, a snapshot) or a copy (`clone()`), never the primary's
  buffer.
- A snapshot for another thread is a `clone()` taken on the owning thread, then saved or sent by
  the other thread.
- An `XShmReader` belongs to one thread at a time.

## 12. Limits and pitfalls

- **2 GiB per buffer**: shard the market.
- **The order-id hash is fixed and public**: an untrusted sender can choose ids that collide and
  slow lookups down. Use received indexes only from trusted links; rebuild the others.
- **Digests cost a pass over the state** (section 6); bytes are not a digest (section 8).
- **Growth during the session is a stall**: reserve for the worst day (section 4); `try_insert`
  never grows the index.
- **Shared memory publication** is for Linux and Apple systems, one writer per region, a whole
  compact save per publication (10 ms periods or longer); a slot holds the whole state.
- **Experimental parts** (`XIdIndex`, shared memory publication, `prefault()`, fixed-size messages)
  may change in any 2.x release.

## 13. Numbers

The numbers above come from [`bench/hft`](../bench/hft/README.md) (ten minutes of the Nasdaq
TotalView-ITCH feed of 2019-01-30, the 64 busiest books in one shard) and
[`bench/shm`](../bench/shm/README.md). Instruction counts are taken on a cloud x86_64 VM; times on
that VM vary between runs, and wall-clock figures are quoted for an Apple M4 and are a record only.
The trading scorecard ([PERFORMANCE.md](PERFORMANCE.md) section 5) puts the layout of this guide
against a hand-written pool and four serialization libraries, cell by cell, with its lines.

## 14. Map to the code

| Concept | Code (`examples/trading/`) |
| --- | --- |
| Fixed-size messages, shard state, pool layout, `XIdIndex`, pins | `trading_schema.hpp` |
| `key_of` for the index (an answer for any position) | `order_id_at`, `key_of` |
| Feed gateway: one packet of fixed messages per period, recent packets kept for gaps | `FeedGateway` |
| Sizing and prefault before the open | `open_state`, `reserve_for_the_day` |
| Applying messages, one code on the primary and the replica (touches on the replica only); `try_insert` | `Shard::apply`, `add`, `reduce`, `update_quote`; `Touches` |
| Replica: replay, compact snapshots, prefaulted standby, promotion, a new replica from a snapshot | `Replica` (`open`, `join`, `promote`) |
| Deltas to a reader that runs no order book logic: `touched_only` per period, occasional digest, `apply_delta` | `Replica::delta_into`, `Dashboard` |
| Drift check: the primary and the replica compare digests at the same sequence number | `main`, `agree`, `kDigestEvery` |
| Shared memory publication and lease reads | `XShmPublisher` / `XShmReader` in `main` |
| Late joiner | `main`, period `kLateJoinAt` |
| Handshake and a stale build refused | `handshake`, namespace `stale` |
| Failover and gap fill | `main`, "the primary fails" |

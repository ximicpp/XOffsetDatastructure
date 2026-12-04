# Trading demo

The state layer of a trading system as separate processes on one machine: a feed gateway, a state
primary and its replica, a strategy that reads the state from shared memory, and a risk process that
joins mid-session. The primary fails three ways during a run (it crashes, it hands over, it stalls),
and each time its replica takes over with the state it already has. It is the multi-process form of
[`examples/trading`](../../examples/trading/trading_state.cpp), which runs the same roles as objects in
one program, and uses its schema ([`trading_schema.hpp`](../../examples/trading/trading_schema.hpp)).
The trading guide ([`docs/TRADING.md`](../../docs/TRADING.md)) gives the layout it follows.

What one run shows (`tools/run_demo.sh`, about 80 seconds; CTest runs a shorter one):

- **The primary only applies the feed.** By default its replica replays the feed: the gateway sends
  the same packets to both, so the primary touches nothing and encodes nothing; once a second they
  compare their digests at the same sequence number. A replica can follow by deltas instead
  (`--replicate delta`): then the primary touches what it changes and writes one `touched_only` delta
  per 1 ms period. Neither way does the primary write a snapshot, publication or checkpoint.
- **The replica serves everyone else.** It publishes the state into shared memory every 10 ms
  (`XShmPublisher`), writes a compact checkpoint every 10 s (`save_compact_into`), and relays one
  shared delta stream to its subscribers.
- **A takeover needs no rebuild and no replay of the day.** A replaying replica is up to date with
  the feed, so its own buffer becomes the primary's as it is (no copy; it stops touching and ends
  the buffer's delta tracking, `stop_delta_tracking()`). A delta
  replica made a standby buffer of the same size and limit at its first state and made its pages
  resident (`prefault()`); it copies its state into it (`clone_into`), order-id index included. Either
  way it asks the gateway for the packets after its sequence number, and the new primary's state is
  checked against the exchange's.
- **A replica that starts again needs nothing from the primary.** A replaying replica loads the
  newest checkpoint and gets the packets after it from the gateway, which keeps more than a
  checkpoint interval of them; only a replica with no checkpoint asks the primary for a snapshot.
- **A stalled primary cannot come back as a second primary.** The gateway feeds the primary of the
  highest epoch; a replica that takes over connects with the next one, and the old primary is fenced:
  it gets nothing more to apply and its replica link is gone, so it stops.
- **Readers keep reading through a takeover.** The strategy holds its lease entry while the writer of
  the region changes; risk subscribes to the next replica and gets a key delta of its stream.
- **Any point of the session can be rebuilt** from a checkpoint and the gateway's recording of the
  feed (`td_replay`), and every checkpoint is checked against the next one that way.
- **A rolling upgrade to the next version of the schema stops no reader.** Version 2 of the state
  takes a new field from bytes version 1 reserved (`XSpare`, `XBUFFER_SCHEMA_FAMILY`); the replica is
  upgraded first, then the primary hands over to it, while the strategy and risk stay version 1
  (section 5).

Linux and macOS (POSIX sockets, `poll()`, POSIX shared memory). Build option
`XBUFFER_BUILD_TRADING_DEMO` (OFF by default).

## 1. Processes

```
                      feed packets (fixed-size messages, 1 ms)
  td_gateway  ------------------------------------------------>  td_state (primary)
  synthetic exchange,    \                                          |  replay: digest checks (a snapshot
  epoch fencing,          \  the same packets (replay)              |  if no checkpoint); delta: deltas;
  gap fills, marks,        \                                        |  heartbeats, handover, end
  feed recording            \                                       v
                             `---------------------------------> td_state (replica) --- checkpoints/ (every 10 s)
                                                                   |            \
                              shared memory, every 10 ms (XShmPublisher)          \  shared deltas
                                                                   v               v
                                                             td_strategy        td_risk
                                                             (lease reads)      (late joiner)

  td_replay: checkpoints/ + the feed recording -> the state at any sequence number
```

Every process is one thread with one `poll()` loop; a state buffer is used by that thread only.

**`td_gateway`** decodes the exchange's protocol once (here a synthetic exchange, deterministic for a
seed) into fixed-size messages (`OrderUpdate`, `Fill`): one packet per 1 ms period, a run of fixed
batches read in place by the primary, and by every replica that replays the feed (the same bytes on
each link, in the same order). The session opens when the first primary connects (the state service
is up before the open); from then on the periods run on the gateway's clock. It keeps the last 16,384
packets (about 16 s, more than the 10 s between checkpoints) and sends a new primary or replica those
after the sequence number its state holds, and it writes every packet to the feed recording. Each packet also carries a check value: a
hash of the exchange's set of resting orders after the packet's last message (`td::order_set`), which
no real feed has. The demo uses it to compare any state built from the feed with the exchange.

**`td_state --role primary`** opens the shard's buffer before the open: every pool, level array and
the order-id index (`XIdIndex`) reserved for the worst day, then `prefault()`. Per packet it applies
the messages in one pin scope (plain references); every 1,000th period it compares its state with the
packet's order-set hash. What it sends its replica depends on how the replica follows (it asks in its
hello):

- **replay** (the default): a snapshot when the replica attaches with no state (a key delta of the
  whole state; a replica that started from a checkpoint needs none), then, every 1,000th period, its
  digest at that period's sequence number, and a heartbeat every 20 ms. It touches nothing: the
  replica gets the feed from the gateway.
- **delta**: the writer touches every change, and the primary writes one delta per period
  (`touched_only`), every 1,000th with the library's digest of the image. For readers that do not run
  the book logic, updates that are not deterministic, or a replica of another version.

On SIGTERM it hands over (section 3); on `fenced` it stops with exit status 3. Built on Linux with
`XBUFFER_RETIRE_DISCARD_BYTES=0`, as the user guide advises for a long-running service whose pages
were made resident.

**`td_state --role replica`** connects to its primary (`--peer`) and follows it by `--replicate replay`
or `--replicate delta`. Replay: it starts from the newest checkpoint in `--checkpoints` (the compact
wire loaded by `XReceiver::reload`, the worst day's room reserved again, the pages made resident), or
from the primary's snapshot when there is none; then the gateway sends the packets after that sequence
number and the live feed, which it applies with the primary's own code, and each digest the primary
sends is compared with its own at the same sequence number. Delta: `XReceiver<XLink::server_peer>`
applies the deltas (the trusted server tier checks their framing); at its first state it makes the
standby. Then:

- every 10 ms: a publication into the shared memory region (`--shm`), which it creates, or takes over
  from a writer that is gone;
- every `--checkpoint-ms` (10,000): `checkpoints/ckpt-<seq>.xb`, the compact wire, and a line in
  `checkpoints/manifest.tsv` with the state's digest;
- per period: one shared delta for all its subscribers (`touched_only` on its own buffer: a replaying
  replica touches what it applies, and a buffer that applies deltas records the blocks they wrote); a
  subscriber that joins gets a key delta of the same stream (`XDeltaBaseline::key_delta_into`) and then
  the deltas everyone gets;
- the takeover, when the primary's link closes or nothing came from it for `--failover-ms` (250), or
  at once after a handover (section 3).

The drift check is a full pass over the state on both sides; the demo runs it once a second, a
deployment once a minute or between two replicas.

**`td_strategy`** opens the region (`XShmReader`) and every 1 ms reads the latest publication in
place under a lease: top of book, and the oldest order of each best bid found through the index in
the publication. Each read checks the state it holds (`td::consistent`: the quotes' order counts add up
to the index's, each quote's best prices are its book's last levels, the index finds the order at its
slot); a torn read would break it. It reads the last publication while no writer runs.

**`td_risk`** joins a second after the strategy, mid-session: it subscribes to a replica (a primary
refuses it: the primary serves only its replica), applies the key delta and then the shared deltas to
its own buffer, and reads its copy in place: the resting notional of each book side against a limit.
When its replica takes over, it subscribes to the next one.

**`td_state_v2`** is `td_state` built with version 2 of the state's schema
(`include/td/schema_v2.hpp`), for the rolling upgrade (section 5).

**`td_replay`** loads the nearest checkpoint at or before a sequence number (`XReceiver::reload`) and
applies the recorded feed from there with the primary's own code (`td::StateWriter`), stopping at that
message. `--verify` does that from every checkpoint to the next one and compares the digests.
`--promotion --as fresh|handed|handed-stopped|cloned` measures what a takeover costs the new
primary: the same packets applied to the state as a primary holds it, as a replaying replica hands
it over (with and without `stop_delta_tracking()`) and as a clone (`--warm`, `--periods`; the applies
run in `td_measured_apply`, for callgrind's `--toggle-collect`).

## 2. Links and frames

Frames on every TCP link: `u32 length | u8 type | u8 pad | u16 0 | body | pad`, a multiple of 8 bytes,
kept in 8-byte words by the receiver, so a body starts 8-byte aligned and fixed-size batches and wire
headers are read where they arrived (`include/td/net.hpp`). The frames are in
`include/td/protocol.hpp`:

| Link | First frames | Then |
| --- | --- | --- |
| primary -> gateway | `hello` (role primary, epoch, the state's sequence number; schema hello of `OrderUpdate`, `Fill`) -> `ack` | `feed` (one per period; `replay` marks a gap fill), `mark`, `end`, `fenced`; `handover` from the primary asks for a mark |
| replica -> gateway (replay) | `hello` (role replica, the state's sequence number) -> `ack` | `feed`, `mark`, `end` |
| replica -> primary | `hello` (role replica, `replay` or `delta`, the state's sequence number; schema hello of `ShardState`) -> `ack` (the primary's epoch) | replay: the snapshot (a key `delta`) when the replica has no state, `check`; delta: `delta` per period (the first is a key delta), `resync` back when one does not apply; both: `heartbeat`, `handover`, `end` |
| risk -> replica | `hello` (role subscriber; schema hello of `ShardState`) -> `ack` | a key delta, then the shared deltas, `end` |

Every link starts with the schema handshake (`make_schema_hello` / `accept_schema_hello`): a process
built from another schema header is refused before a byte of state passes, and the shared memory region
refuses a reader of another schema at open. `refuse` says why a server closes a link.

## 3. Takeover

The replica decides on its own: when its primary's link closes (a crash closes it at once) or after
`--failover-ms` without a frame (the primary sends a delta, a heartbeat or a check at least every
20 ms). Then, in this order:

1. It gives up the shared memory region (the next replica takes it over) and refuses its subscribers
   (they go to the next replica).
2. Its state becomes the primary's. Replay: its own buffer, as it is (it is up to date with the feed),
   which takes a few microseconds. Touching stops, and `stop_delta_tracking()` drops the touch log
   the buffer kept for the replica's subscribers: without it the log would go on recording every
   write of the primary, the index's and the allocator's included, with no delta to end a period
   (`td_replay --promotion` measures it). Delta: a copy into the standby
   (`try_clone_into`; the pages were made resident when the standby was made, so the copy takes no
   page fault; the order-id index is in the state). E1 (`examples/trading`) shows the copy too.
3. It connects to the gateway as the primary of the next epoch, with its state's sequence number. The
   gateway fences the primary of the older epoch, if it is still connected, and sends the packets after
   that sequence number again; the new primary applies them (messages it already holds are skipped)
   and then the live feed. A replaying replica had the feed until then, so its gap is a few packets; a
   delta replica's is every period since the last delta it got.
4. At the first live packet it compares its state with the packet's order-set hash and reports the
   takeover: time to decide (from the last frame it heard from the primary), promote, catch up, and
   the gap in packets and messages.

A **handover** (SIGTERM to the primary: an upgrade, a host move) compares the two states at one
sequence number before the replica takes over. Replay: the primary asks the gateway for a mark, which
the gateway sends right after its next packet to the primary and the replica, so both see it at the
same sequence number; the primary sends its digest there and stops, and the replica compares it with
its own there. Delta: the primary stops its feed and sends its last delta and its digest.
Either way the replica then takes over at once.

**Fencing** is the gateway's: it accepts a primary only with an epoch at least the current one and
fences the one it replaces, so a primary that was only stalled gets `fenced` when it wakes up and
stops (exit status 3). A deployment puts this decision in a lease or consensus service (and fences at
the order gateway too); the demo's replica promotes itself and relies on the gateway.

## 4. Build and run

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DXBUFFER_BUILD_TRADING_DEMO=ON
cmake --build build --target td_gateway td_state td_state_v2 td_strategy td_risk td_replay
demo/trading/tools/run_demo.sh build/bin/Release trading-out
```

`run_demo.sh` starts the gateway, node A as primary and node B as its replica, replaying the feed
(ports 7400, 7401 and 7402 from `PORT_BASE`), the strategy, and risk a second later. Then, `PHASE_S`
(12) seconds apart:

1. **crash**: `kill -9` the primary (A), after SIGUSR1 (`td_state` writes its statistics on it,
   so the first primary's are kept). B takes over; A is started again as B's replica (replay, from
   the newest checkpoint).
2. **handover**: SIGTERM the primary (B). The gateway marks the feed, A compares the digest at the
   mark and takes over; B is started again as A's replica, following by deltas.
3. **stall**: SIGSTOP the primary (A) past `FAILOVER_MS` (250). B (the delta replica) takes over and
   the gateway fences A; after SIGCONT, A stops with status 3 and is started again as B's replica
   (replay, from the newest checkpoint).
4. **upgrade** (section 5): the replica (A) is replaced by a version-2 replica (`td_state_v2`,
   following by deltas), and a second version-1 strategy starts; then SIGTERM the version-1 primary
   (B), and A takes over; B runs 3 seconds as a version-1 replica of A (deltas) and is then replaced by
   a version-2 replica (deltas too: section 5).
5. **end**: SIGTERM the gateway. The end travels gateway -> primary (its state against the exchange's
   order set) and replica (its state against the exchange's, its digest against the primary's) ->
   risk (against the replica's); the strategy reads once more. Then `td_replay --verify` over the
   checkpoints.

It prints each takeover (detect, promote and catch-up times: the replaying replicas hand their buffer
over, the delta replica clones) and the measures each process kept (apply time per period of each
primary side by side: the first one, the ones that took over by replay, with the replica's buffer,
and by delta, with a clone, and the one whose replica follows by deltas, with its delta-encode time;
how each replaying replica started; replay time per period on the replica; feed-to-replica and feed-to-risk
latency; publication, lease read and checkpoint times; jump times), then the checks, and exits with
status 0 when all of them pass:

| Check | Where |
| --- | --- |
| After each takeover the new primary's state equals the exchange's order set | the takeover line of B.1, A.2, B.2, A.4 |
| The handover's digest equals the replica's state (at the gateway's mark, or after the last delta) | A.2 and the gateway, A.4 |
| Every drift check of a replaying replica was equal | B.1, A.2, A.3 |
| A replaying replica started again from the newest checkpoint and the gateway's packets | A.2, A.3 |
| The delta replica applied every delta, and the library's digests of the image were equal | B.2 |
| The stalled primary was fenced and stopped with status 3 | A.2, the gateway |
| The upgrade: a version-1 replica of the version-2 primary applied every delta, the library's digests of the image were equal, and it holds version 2's field in its spare bytes | B.3 |
| The upgrade: version 2's trade count equals the gateway's executions since the version-2 primary took the feed, and its replica's equals the primary's | A.4, B.4, the gateway |
| The upgrade: the version-1 readers kept working: risk joined the version-2 replicas, the strategy read their publications, and a version-1 strategy opened the region while a version-2 replica wrote it | risk, strategy, strategy2, A.4, B.4 |
| At the end: primary = exchange, replica = exchange and primary, risk = replica, the strategies' last reads = the final state | A.4, B.4, risk, strategy, strategy2 |
| Every lease read was consistent | strategy, strategy2 |
| Every primary's audits against the exchange passed; no unknown order, no refused message, no growth of the index | A.1 (until SIGUSR1), B.1, A.2, B.2, A.4 |
| Risk joined mid-session and again after each change of its replica | risk |
| Every checkpoint is reached from the one before through the recording | td_replay |

Logs and statistics are in the output directory (`<node>.<run>.log`, `.stats`, `checkpoints/`,
`feed.log`). CTest's `trading_demo` (label `demo`) runs it with `PHASE_S=3`, `CHECKPOINT_MS=2000` and
`PORT_BASE=7480`, about 35 seconds; `tools/local_validate.sh` runs it as its `trading` step (daily and
release tiers).

The processes run with their own options too: `td_gateway --port --feed-log --seed --open-orders
--messages --period-us --retain --stats`, `td_state --name --role --replicate --port --peer --gateway
--shm --checkpoints --checkpoint-ms --failover-ms --stats`, `td_strategy --shm --interval-us --stats`,
`td_risk --nodes --limit --stats`, `td_replay --checkpoints --feed (--verify | --to SEQ | --promotion
--as MODE --warm --periods)`; `td_state_v2` takes `td_state`'s.

## 5. Rolling upgrade

Version 1 of the state is the schema of `examples/trading`. Its `Quote` keeps 16 bytes for later
versions (`XSpare<16> spare`), and nothing else changes. Version 2
(`include/td/schema_v2.hpp`) takes one field from them, `Quote::trades`
(the executions on the book; 8 bytes stay spare), and declares itself version 1's successor:

```
XBUFFER_SCHEMA_FAMILY(td::v2::ShardState, trading::ShardState)
```

The declaration checks at compile time that version 2 only adds fields inside version 1's spare bytes,
and gives version 2 version 1's fingerprint. So, with no step at run time:

- the handshake accepts the other version on every link (version 2 knows version 1's field names, and
  its hello names them too);
- deltas, shared deltas and key deltas apply in both directions: a version-1 buffer keeps version 2's
  field as its spare bytes, unread and unchanged, and its image stays byte for byte the sender's (the
  library's digest of the image, in every 1,000th delta, compares them);
- the shared memory region takes a writer and readers of either version (it compares the fingerprint
  at open), and the checkpoints load in either.

While the two versions run side by side, the replica follows by deltas: the versions' logic may
differ (version 2 counts executions, version 1 does not), so a replica that replayed the feed with
other code could reach another state. The order, with each step a process restart:

1. **The replica first.** The version-1 replica stops; a version-2 replica joins the version-1 primary
   by deltas and gets its key delta. Version 2's field is zero in it: version 1 wrote zero into the
   spare bytes. It becomes the region's writer, and a version-1 strategy that starts now opens the
   region.
2. **The switch.** The version-1 primary hands over (its last delta and its digest, section 3); the
   version-2 replica takes over and counts executions from there.
3. **The old primary.** It comes back as a version-1 replica of the version-2 primary for a moment
   (the step a deployment runs when it restarts the old binary before the new one is in place): it
   applies the version-2 deltas, holds version 2's field in its spare bytes, and serves version-1
   subscribers. Then it is replaced by a version-2 replica, by deltas too: a replaying replica starts
   from the newest checkpoint, which can be older than the switch, and would count the executions of
   periods that version 1 applied. Once the newest checkpoint is from after the switch (a checkpoint
   interval later), a version-2 replica can replay the feed again: both sides run the same code.

The strategy and risk stay version 1 throughout. The digest the processes compare (`td::digest`)
reads the fields both versions have; version 2's field is checked on its own, against the gateway's
count of executions since the version-2 primary took the feed. The drill only moves forward (a
rollback is in section 6).

## 6. What it leaves out

- Leader election by a lease or consensus service, and fencing at the order gateway: the replica
  promotes itself and the feed gateway is the only fencing point.
- More than one replica, more than one shard, and the gateway's own failover (A/B feeds, multicast
  with retransmission). One gateway process is a single point of failure here.
- A real exchange protocol (the gateway's input is synthetic), order entry, and positions: risk reads
  the resting book.
- Hot-path messages between processes through a shared memory ring: the feed goes over TCP.
- A rollback after the upgrade: a version-1 primary would take the state over with version 2's field
  as it was and leave it there.

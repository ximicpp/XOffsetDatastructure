# HFT demo, phase 1: one process, a real ITCH window (record only)

A trading state service built on a real Nasdaq feed, once with XBuffer and
once with each format an HFT reader would compare it with. It measures the
four claims of the HFT demo design (Claude doc "HFT data protocol survey, comparison and
demo design"):

| Claim | What is measured here |
| --- | --- |
| A, the gate: the hot path is not slower, and a strategy built from other types is refused | `hot`: publish every packet of the window into a ring, 4 readers read every field. `handshake`: strategies from another build connect |
| B: snapshots and late joins do not encode | `join`: a client joins in the middle of the window and applies the rest |
| C: the state is kept in place in the format it is sent in | `state`: the books and the metrics table apply every update in place |
| D: one set of types through the whole chain | the same `Order` record is the hot-path payload, the book's queue element and the snapshot's content (`include/hft/model.hpp`) |

Not a gate. On a cloud VM the clock varies by tens of percent between runs
and a page fault costs microseconds, so there the instruction counts are the
result and the times are indicative; wall-clock percentiles are taken on a
physical machine with the same program (`--time --lat`).

## Data

Nasdaq TotalView-ITCH 5.0, 2019-01-30, 09:30:00 to 09:40:00
(`https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/01302019.NASDAQ_ITCH50.gz`, not
committed). `tools/itch_extract` cuts the window out of the day file, with
one add per order resting when the window opens:

    curl -sSL <day file> | gunzip -c | itch_extract --from 09:30:00 --to 09:40:00 --out L_0930_0940.itch

A feed handler (`include/hft/itch.hpp`) normalizes it once at start-up, which
no case measures (the exchange's big-endian protocol is the one conversion
every format pays alike): 383,789 resting orders, then 15,947,338 updates
(add, fill, cancel, delete, trade; a replace is a delete and an add) of
8,714 instruments in 12,750,021 packets. A packet takes the messages within
1 us of its first one, up to 1,400 bytes of ITCH payload (one MoldUDP64
datagram): 1.25 updates on average, at most 45. The first run caches the
normalized window in a `.feed` file.

The cutter writes the resting orders in arrival order, so every build cuts
the same file: SHA-256
`874ed8ae1a9d9392a45f6b09a92b4978b648fc6477db5dbdd6549276decd744f`
(472,848,801 bytes) with libstdc++ and libc++ alike. Before 2026-12-03 it
wrote them in the iteration order of a `std::unordered_map`, which depends on
the standard library (the libstdc++ file of the 2026-12-03 results has
SHA-256 `4d818b29bac4213c2b02dc72d32a33f1483d2ddb6f2c9932d77abf0373033df3`;
the Apple run took its first 14,941,256 bytes, the header and the resting
orders). The feed handler sorts the resting orders by reference, which
within a stock is their arrival order, so both files normalize to the same
feed, byte for byte: the digests and every result below stand.

## The chain

    ITCH --feed handler--> Update (48 B) --ring--> 4 strategy readers          [hot]
                                    \--> state service: books + metrics table  [state]
                                           \--snapshot--> late-joining client  [join]

- **State** (`include/hft/model.hpp`): the order books of the 64 busiest
  instruments (L3: price levels, each with its queue of `Order` in time
  priority; at the end of the window 57,945 levels, 283,285 orders, the
  longest queue 2,852) and one metrics row per instrument (8,714 rows of 104
  B: best bid and ask, last price, volume, live orders...). Every update
  changes its row and, for a book, its level and queue.
- **Models of the state**, each the natural one for its format:
  - `xo`: `hft::State`, all books and the table in one `XBuffer<State>`,
    updated inside one `edit()` scope (one buffer per book is 1.7-2.2x slower
    from cache-set conflicts between buffers, measured 2026-11-04 and again
    on 2.0.0).
  - `std`: the same shape with `std::vector`, what zpp_bits, FlatBuffers and SBE
    encode from and decode into.
  - `cista`: the same shape with cista offset vectors (v0.16).
  - `pool`: the hand-written fixed-capacity pool HFT code commonly uses for
    resident state: per book a sorted array of price levels, an order pool with
    a free list, each queue an intrusive doubly linked list, and an
    open-addressing order id -> slot hash. Its arrays copy as they are; the
    receiver rebuilds the hash (`include/hft/pool.hpp`).
  - `xo_pool_*` (trading plan V1b): the pool's layout in one XBuffer, the
    order index in the buffer too, so a late joiner gets it with the
    snapshot (`include/hft/xpool.hpp`). Index forms: `kv` (key and slot per
    entry, 12 B) or `s` (the slot alone, 4 B; a probe compares the key in
    the pool record), with 2^20 or 2^19 entries reserved up front and grown
    only past 7/8 full; `x` is the library's `XIdIndex` in the place of the
    hand-written `s` (the same 4 B entries and length; a lookup filters
    other books' entries through `key_of` and `holds`); `xo_pool_ext` keeps
    the index outside the buffer and rebuilds it after a join, as the
    hand-written pool does.
  The nested models share one apply routine (`include/hft/apply.hpp`), the
  pools theirs; every model reaches the same digest.

## Files

| File | |
| --- | --- |
| `hft_bench.cpp` | the program: `--case prepare / state / hot / join / replica / ckpt / ring / handshake` |
| `include/hft/model.hpp` | the shared records (`Order`, `Update`, `Row`) and the XBuffer and std state |
| `include/hft/itch.hpp` | the feed handler: ITCH -> `Update`, packets, the `.feed` cache |
| `include/hft/apply.hpp` | applying an update (every model but the pool), digests |
| `include/hft/pool.hpp`, `xpool.hpp`, `cista_model.hpp` | the pool, the pool in one XBuffer, the cista model |
| `include/hft/case_*.hpp` | the cases |
| `schema/hft.fbs`, `schema/hft-sbe.xml` | FlatBuffers and SBE schemas (code generated at build time) |
| `include/hft/measure.hpp` | measured regions (clock or callgrind) and the per-operation latency histogram |
| `include/hft/pretouch.hpp` | timing `XBuffer<T>::prefault()` before the open (L6) and the process's usage counters |
| `run.sh` | build everything and run every case (`--time`, `--lat`, `--ir`, `--replica`, `--ckpt`, `--ring`, `--l6`) |
| `tools/itch_extract.cpp`, `tools/summarize.py` | the window cutter; the tables and the digest check |
| `scorecard.sh`, `tools/scorecard.py` | the trading scorecard: the cases its cells read, then the card ([docs/PERFORMANCE.md](../../docs/PERFORMANCE.md) section 5) |

## Run

    bench/hft/run.sh --feed L_0930_0940.itch --out build/hft --time --lat --ir --reps 3 --repeat 21

`--time` runs every case REPS times; a join process takes the snapshot and
gets ready REPEAT times, the first into fresh memory (cold), the others into
the same objects (warm: a client that pre-faults its memory at start-up).
`--lat` times every update of the state case on its own. `--ir` counts
instructions with callgrind (the join's second repetition, and the first
as `*_cold`). The trading plan's cases are opt-in:

- `--replica` (V2, `case_replica.hpp`): a primary state service sends a
  delta of what its updates touched every 1 or 10 ms of feed time
  (`XDeltaOptions::touched_only`) to a replica, against sending the
  period's updates for the replica to apply; at the middle of the window the
  replica takes over (`clone()` into a writable buffer, a key delta to a new
  replica). Pool forms `kv20`, `s19`, `ext`, and `s19` with a baseline
  that keeps no copy (`--record touches`: the delta carries every touched
  byte).
- `--ckpt` (V3, `case_ckpt.hpp`): a checkpoint every second of feed time
  (compact or the whole image), and jumps to random moments: read the
  latest checkpoint at or before it every N seconds, reload, replay.
- `--ring` (V5, `case_ring.hpp`): one publisher and two reader processes on
  a ring in shared memory, a packet every 2 us; each packet is timed from
  the publisher's counter before encoding to the reader's after its last
  field.
- `--l6` (L6, `pretouch.hpp`): every page of the state's buffer made
  resident before the open (`XBuffer<T>::prefault()` since the library has
  it; the first runs below did it in the bench), against not doing it. The state case for `s19`
  and `kv20` with and without (`--pretouch 1`), every update timed, REPS
  runs, then one traced run each (`--faults 1`: the page faults and the
  state's capacities read around every update, which says what each slow
  update was); the takeover of the replica case into a new buffer
  (`clone()`), a standby buffer made at the open (`--standby 1`,
  `clone_into()`) and a pre-touched standby, REPS runs. On Linux also a
  build with `XBUFFER_RETIRE_DISCARD_BYTES=0` (retired blocks keep their
  pages). `--l6` alone needs no codecs; with `--ir` it counts only its two
  state rows.

The trading scorecard runs the cases its cells read on the recommended
layout (`xo_pool_x19`: one buffer per shard, the library's `XIdIndex`
reserved before the open) and writes `OUT/scorecard.md`:

    bench/hft/scorecard.sh --feed L_0930_0940.itch --out build/hft-scorecard --ir

It adds to the cases above: the join's rivals rebuild their order-id index
to be ready (`--order-index 1`) and `xo_pool_x19_verified` loads with the
full check (the checkpoint cell); the hot case's raw structs carry a type
tag and a byte count that the reader checks, and packets of exactly 1 and
48 updates (`--batch N`); the replica case counts the primary's updates
with their touches, its encode, the replica's apply and the event replica
apart (`--ir primary|encode|apply|event_apply`); the handshake refuses a
build that renamed a field for a new meaning; and `bench/shm` runs the
writer alone, with four lease readers and with lease and copy readers.
Without `--ir` (the Apple M4 run) it reports times only.

Byte counts after zstd level 3 (never timed) need zstd (`ZSTD_ROOT`).

Needs the P2996 toolchain, cista v0.16, zpp_bits v4.7.6, FlatBuffers
v25.12.19 (headers and `flatc`) and SBE 1.41.0 (`sbe-all` jar, Java); paths
are environment variables (see `run.sh`). Without `flatc` or Java the codec
code already in `OUT/gen` is used. The tables below are its `summary.md`.

## 2026-12-04, trading scorecard round 3 (cell 6 after the fixed-message fast path), cloud x86_64 (4 vCPU Xeon 2.1 GHz), P2996 d77eff1 -O2 libc++

`scorecard.sh --ir` on main `2fb0f74`, which has the library's fast path for
fixed-size messages (PR #445) and `stop_delta_tracking()` (PR #444), with the
card of this change's `scorecard.py`; pinned to one CPU, valgrind 3.22.
Cell 6 passes: fixed-size messages cost 1.042 times the instructions of raw
structs at one update per packet, 1.030 at the feed's packets and 1.003 at 48
(headroom 0.8%, 2.0% and 4.7% to the 1.05x line), against 1.075, 1.060 and
1.005 in the two rounds below. Every other cell's instruction counts are those
of the two rounds, and the 7 checks pass. The reading is in
[docs/PERFORMANCE.md](../../docs/PERFORMANCE.md) section 5.

| Cell | Judged on | XBuffer | Rival | Ratio | Verdict | Time ratio (report) |
|---|---|---:|---:|---:|---|---:|
| 1 State update | Ir/update, no touches | 323 | pool 263 | 1.227x | within the line (line 1.25x, headroom 1.9%, 6.1 Ir/update) | 1.085x |
| 2 Late join | snapshot + ready Ir, warm | 3,347,078 | pool 12,073,963 | 0.277x | win | 0.320x (pool) |
| 3 Replica keeps up | replay Ir/update | 326 | pool 263 | 1.241x | within the line (line 1.25x, headroom 0.7%, 2.3 Ir/update) | 0.967x |
| 4 Checkpoint | save + checked load Ir, warm | 3,355,961 | zpp 32,945,550 | 0.102x | win | 0.253x (zpp) |
| 5 Shared memory | (report only) | lease first field p50 38.0 ns | - | - | report | - |
| 6 Hot path | encode + read Ir/update, 48 per packet | 41.7 | raw 41.6 | 1.003x | within the line (line 1.05x; tightest 1 update per packet 1.042x, headroom 0.8%, 1.0 Ir/update) | 1.017x |
| 7 Correctness | checks | 7/7 | - | - | pass | - |

#### 6. Hot path messages

Ir per update for one sender and one receiver (the bench's 4 readers counted once). raw writes the structs with a type tag and a byte count, and its reader checks both; fixed is the library's fixed messages; sbe is SBE. The line is 1.05x of raw.

| Packets | raw Ir | fixed Ir | sbe Ir | fixed/raw | sbe/raw | fixed/raw time | Verdict |
|---|---:|---:|---:|---:|---:|---:|---|
| feed packets | 107 | 110 | 174 | 1.030x | 1.620x | 1.297x | within the line, headroom 2.0%, 2.2 Ir/update |
| 1 update per packet | 120 | 125 | 194 | 1.042x | 1.616x | 1.021x | within the line, headroom 0.8%, 1.0 Ir/update |
| 48 updates per packet | 41.6 | 41.7 | 86.3 | 1.003x | 2.073x | 1.017x | within the line, headroom 4.7%, 2.0 Ir/update |

Through a shared-memory ring (report only):

| Format | Round trip p50 | Round trip p99 | Read p50 | Runs |
|---|---:|---:|---:|---:|
| raw | 906 ns | 254,537 ns | 184 ns | 3 |
| fixed | 901 ns | 46,811 ns | 180 ns | 3 |
| sbe | 831 ns | 37,546 ns | 164 ns | 3 |

Round trip p99, fixed over raw: 0.184x.

#### 7. Correctness

| Check | Result | Detail |
|---|---|---|
| final state digests equal (state, join, replica, primary, events, checkpoint) | ok | 116 digests, 1 distinct |
| hot path: every format reads the same updates | ok | raw, fixed and sbe agree per packet size |
| ring: every reader of every format reads the same updates | ok | 9 runs, 1 distinct digests, 0 readers off |
| checkpoint: each jump lands on the replayed state | ok | 1 runs |
| takeover: the new primary equals the old one | ok | 1 takeovers |
| handshake: swapped fields and renamed meaning refused by name, a stale build as unknown | ok | same -> same, swapped -> reject_names, renamed -> reject_names, widened -> reject_unknown |
| shared memory: no torn or stale read | ok | 4,893,000 reads in 3 runs: 0 torn, 0 stale, 0 errors |

## 2026-12-04, trading scorecard (two report-only rounds), cloud x86_64 (4 vCPU Xeon 2.1 GHz) and Apple M4 (16 GB, macOS 27.2.1), P2996 d77eff1 -O2 libc++

`scorecard.sh` on the window above, twice on each host. The cells, their lines
and the reading of both rounds are in
[docs/PERFORMANCE.md](../../docs/PERFORMANCE.md) section 5; the tables below
are the cards. Round 2 ran the bench code of `d2033a6` on both hosts: on the
cloud VM with `--ir` (valgrind 3.22), pinned to one CPU; on the M4 times only,
after 3 quiet minutes (load 1.75, display asleep). Round 1 ran the same cases
from the bench code before `--replay-only`: on the cloud VM its replay rows
were run afterwards with that option, on the same VM; the M4's round 1 timed
the replay only inside the replica case, beside the primary, so its cell 3
time (1.836x) is not the replay's and is not read. Instruction counts agree
between the rounds; times on the cloud VM drift between runs (the paired pool
took 51.2 ns per update in round 1 and 43.7 in round 2).

### Summaries

Cloud x86_64, round 1:

| Cell | Judged on | XBuffer | Rival | Ratio | Verdict | Time ratio (report) |
|---|---|---:|---:|---:|---|---:|
| 1 State update | Ir/update, no touches | 323 | pool 263 | 1.227x | within the line (line 1.25x, headroom 1.9%, 6.1 Ir/update) | 1.126x |
| 2 Late join | snapshot + ready Ir, warm | 3,347,078 | pool 12,073,963 | 0.277x | win | 0.360x (pool) |
| 3 Replica keeps up | replay Ir/update | 326 | pool 263 | 1.241x | within the line (line 1.25x, headroom 0.7%, 2.3 Ir/update) | 1.081x |
| 4 Checkpoint | save + checked load Ir, warm | 3,355,961 | zpp 32,945,550 | 0.102x | win | 0.305x (zpp) |
| 5 Shared memory | (report only) | lease first field p50 40.0 ns | - | - | report | - |
| 6 Hot path | encode + read Ir/update, 48 per packet | 41.8 | raw 41.6 | 1.005x | over the line at feed packets, 1 update per packet (line 1.05x; tightest 1 update per packet 1.075x, 2.3% over, 3.0 Ir/update) | 0.895x |
| 7 Correctness | checks | 7/7 | - | - | pass | - |

Cloud x86_64, round 2:

| Cell | Judged on | XBuffer | Rival | Ratio | Verdict | Time ratio (report) |
|---|---|---:|---:|---:|---|---:|
| 1 State update | Ir/update, no touches | 323 | pool 263 | 1.227x | within the line (line 1.25x, headroom 1.9%, 6.1 Ir/update) | 1.125x |
| 2 Late join | snapshot + ready Ir, warm | 3,347,078 | pool 12,073,963 | 0.277x | win | 0.368x (pool) |
| 3 Replica keeps up | replay Ir/update | 327 | pool 263 | 1.242x | within the line (line 1.25x, headroom 0.6%, 2.1 Ir/update) | 1.256x |
| 4 Checkpoint | save + checked load Ir, warm | 3,355,961 | zpp 32,945,550 | 0.102x | win | 0.263x (zpp) |
| 5 Shared memory | (report only) | lease first field p50 38.0 ns | - | - | report | - |
| 6 Hot path | encode + read Ir/update, 48 per packet | 41.8 | raw 41.6 | 1.005x | over the line at feed packets, 1 update per packet (line 1.05x; tightest 1 update per packet 1.075x, 2.3% over, 3.0 Ir/update) | 0.980x |
| 7 Correctness | checks | 7/7 | - | - | pass | - |

Apple M4, round 1 (times only):

| Cell | Judged on | XBuffer | Rival | Ratio | Verdict | Time ratio (report) |
|---|---|---:|---:|---:|---|---:|
| 1 State update | Ir/update, no touches | - | pool - | - | n/a (line 1.25x) | 1.079x |
| 2 Late join | snapshot + ready Ir, warm | - | - - | - | n/a | 0.334x (pool) |
| 3 Replica keeps up | replay Ir/update | - | pool - | - | n/a (line 1.25x) | 1.836x |
| 4 Checkpoint | save + checked load Ir, warm | - | - - | - | n/a | 0.216x (zpp) |
| 5 Shared memory | (report only) | lease first field p50 0.0 ns | - | - | report | - |
| 6 Hot path | encode + read Ir/update, 48 per packet | - | raw - | - | n/a (line 1.05x) | 1.010x |
| 7 Correctness | checks | 7/7 | - | - | pass | - |

Apple M4, round 2 (times only):

| Cell | Judged on | XBuffer | Rival | Ratio | Verdict | Time ratio (report) |
|---|---|---:|---:|---:|---|---:|
| 1 State update | Ir/update, no touches | - | pool - | - | n/a (line 1.25x) | 1.071x |
| 2 Late join | snapshot + ready Ir, warm | - | - - | - | n/a | 0.332x (pool) |
| 3 Replica keeps up | replay Ir/update | - | pool - | - | n/a (line 1.25x) | 1.157x |
| 4 Checkpoint | save + checked load Ir, warm | - | - - | - | n/a | 0.217x (zpp) |
| 5 Shared memory | (report only) | lease first field p50 0.0 ns | - | - | report | - |
| 6 Hot path | encode + read Ir/update, 48 per packet | - | raw - | - | n/a (line 1.05x) | 1.008x |
| 7 Correctness | checks | 7/7 | - | - | pass | - |

### Cloud x86_64, round 2: the card

#### 1. State update

Every update of the window applied to the state of one shard. The hand-written pool is the floor, not a rival: the line is 1.25x.

| Form | Ir/update | ns/update | p50 | p99 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|
| xo_pool_x19 | 323 | 57.1 | 39.0 ns | 641 ns | 19,992 ns | 2,903,623 ns |
| pool | 263 | 50.7 | 38.1 ns | 626 ns | 21,455 ns | 8,432,439 ns |
| xo_pool_x19 with touches (report) | 823 | 191.6 | - | - | - | - |

Ratio 1.227x in Ir (within the line; headroom 1.9%, 6.1 Ir/update), 1.125x in time (report only). The judged rows are the primary's updates, which touch nothing (replay is the default replication). The row with touches is the delta path's primary (the replica case: one edit per 1 ms period, each change touched): 2.550x of the row without. The latencies time each update on its own (`--lat`).

#### 2. Late join

A joiner receives a snapshot and is ready when it can find an order by its id and read the book: the rivals decode and rebuild the order-id index (`--order-index 1`); xo_pool_x19 reloads with `admit` and uses the index in the buffer. Ir and times are snapshot (on the sender) plus ready (on the joiner).

| Form | Bytes | Warm Ir | Cold Ir | Warm p50 | Warm p99 | Cold | Rebuild p50 |
|---|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_x19 | 18.38 MB | 3,347,078 | 3,362,339 | 3.05 ms | 5.49 ms | 19.91 ms | 0.1 µs |
| pool | 14.24 MB | 12,073,963 | 30,524,314 | 8.28 ms | 10.94 ms | 37.83 ms | 5513.6 µs |
| zpp | 11.51 MB | 32,945,550 | 69,318,543 | 11.14 ms | 16.76 ms | 49.01 ms | 6542.5 µs |
| sbe | 10.44 MB | 44,686,826 | 79,449,285 | 13.51 ms | 23.69 ms | 55.89 ms | 7538.2 µs |
| fb | 12.43 MB | 69,736,297 | 98,668,028 | 20.55 ms | 31.46 ms | 53.26 ms | 8056.1 µs |
| cista | 12.66 MB | 101,429,099 | 117,548,438 | 25.36 ms | 39.65 ms | 58.23 ms | 9367.5 µs |
| xo_compact (reference) | 13.46 MB | 27,763,761 | 45,191,878 | 11.54 ms | 15.44 ms | 43.21 ms | 7027.8 µs |
| xo_verified (reference) | 13.46 MB | 30,417,818 | 47,846,837 | 11.77 ms | 16.85 ms | 43.10 ms | 7031.7 µs |

Warm: 0.277x against pool (win). Cold: 0.110x against pool, warm p50 time 0.368x against pool (report only).

#### 3. Replica keeps up

The replica replays the gateway's stream: it applies each 1 ms period's messages in one edit. Judged: its Ir per update against the hand-written pool applying the same updates, the floor (line 1.25x, as cell 1).

| Replay | Ir/update | ns/update |
|---|---:|---:|
| xo_pool_x19 replica | 327 | 54.8 |
| pool | 263 | 43.7 |

Ratio 1.242x (within the line; headroom 0.6%, 2.1 Ir/update); in time 1.256x (report only; the replica replaying alone, `--replay-only`, 3 runs, period p50 0.5 µs, p99 14.9 µs, prefaulted; the pool's runs alternate with them).

The delta path, for state that replay does not fit (report only). Per 1 ms period: the primary touches what it changes and encodes a touched-only delta, the replica applies it. The touches are the primary's updates with them less the same updates without (the replaying replica's).

| Per period | Ir | p50 | p99 |
|---|---:|---:|---:|
| Replica replays the period | 8,728 | 0.5 µs | 14.9 µs |
| Primary updates with touches | 21,985 | 2.5 µs | 47.6 µs |
| Of which touches | 13,257 | - | - |
| Primary delta encode | 38,110 | 2.3 µs | 48.7 µs |
| Replica delta apply | 13,760 | 1.0 µs | 14.7 µs |

596,738 periods. Touches + encode + apply over replay: 7.461x in Ir, 3.502x in time from the means of the replica case (where the replay shares the core); on the primary alone, touches + encode are 5.885x of the updates.

Bytes per second: deltas 0.65 MB (0.54 MB zstd), events 1.28 MB (0.44 MB zstd): 0.512x raw, 1.210x zstd. Takeover into a prefaulted standby: clone 6.59 ms, index 7.7 µs.

#### 4. Checkpoint

Save one checkpoint and load it with a check, to ready (as cell 2). xo_pool_x19_verified loads with the full check; the rivals decode with their verifiers and rebuild the order-id index. sbe and pool check nothing on load and are listed for reference.

| Form | Bytes | Warm Ir | Cold Ir | Warm p50 | Warm p99 | Cold | Rebuild p50 |
|---|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_x19_verified | 18.38 MB | 3,355,961 | 3,372,124 | 2.93 ms | 5.26 ms | 21.04 ms | 0.1 µs |
| zpp | 11.51 MB | 32,945,550 | 69,318,543 | 11.14 ms | 16.76 ms | 49.01 ms | 6542.5 µs |
| fb_verified | 12.43 MB | 80,136,439 | 109,068,170 | 21.16 ms | 42.64 ms | 61.58 ms | 8068.8 µs |
| cista_checked | 12.66 MB | 401,567,617 | 417,686,956 | 43.44 ms | 66.99 ms | 63.64 ms | 11349.4 µs |
| sbe (reference) | 10.44 MB | 44,686,826 | 79,449,285 | 13.51 ms | 23.69 ms | 55.89 ms | 7538.2 µs |
| pool (reference) | 14.24 MB | 12,073,963 | 30,524,314 | 8.28 ms | 10.94 ms | 37.83 ms | 5513.6 µs |

Warm: 0.102x against zpp (win). Warm p50 time: 0.263x against zpp (report only).

| Every | Checkpoints | Disk | zstd | Jump p50 | Jump max |
|---:|---:|---:|---:|---:|---:|
| 10 s | 60 | 1060.62 MB | 283.33 MB | 14.17 ms | 31.96 ms |

#### 5. Shared-memory publication (report only)

One writer publishes the state every 10 ms; lease readers read the first field in place, copy readers copy the whole state. No rival library; the line is set after two rounds.

| Run | Publish p50 | Publish p99 | Publish max | vs alone | Lease first p50 | Lease first p99 | Copy first p50 |
|---|---:|---:|---:|---:|---:|---:|---:|
| alone | 2.47 ms | 4.43 ms | 15.31 ms | - | - | - | - |
| lease4 | 2.42 ms | 7.62 ms | 46.29 ms | 0.979x | 38.0 ns | 231 ns | - |
| stress | 2.39 ms | 7.85 ms | 23.34 ms | 0.965x | 39.0 ns | 270 ns | 1391.2 µs |

#### 6. Hot path messages

Ir per update for one sender and one receiver (the bench's 4 readers counted once). raw writes the structs with a type tag and a byte count, and its reader checks both; fixed is the library's fixed messages; sbe is SBE. The line is 1.05x of raw.

| Packets | raw Ir | fixed Ir | sbe Ir | fixed/raw | sbe/raw | fixed/raw time | Verdict |
|---|---:|---:|---:|---:|---:|---:|---|
| feed packets | 107 | 114 | 174 | 1.060x | 1.620x | 1.041x | over the line, 0.9% over, 1.0 Ir/update |
| 1 update per packet | 120 | 129 | 194 | 1.075x | 1.616x | 1.094x | over the line, 2.3% over, 3.0 Ir/update |
| 48 updates per packet | 41.6 | 41.8 | 86.3 | 1.005x | 2.073x | 0.980x | within the line, headroom 4.5%, 1.9 Ir/update |

Through a shared-memory ring (report only):

| Format | Round trip p50 | Round trip p99 | Read p50 | Runs |
|---|---:|---:|---:|---:|
| raw | 1,026 ns | 23,527 ns | 189 ns | 3 |
| fixed | 980 ns | 18,346 ns | 185 ns | 3 |
| sbe | 810 ns | 18,224 ns | 169 ns | 3 |

Round trip p99, fixed over raw: 0.780x.

#### 7. Correctness

| Check | Result | Detail |
|---|---|---|
| final state digests equal (state, join, replica, primary, events, checkpoint) | ok | 116 digests, 1 distinct |
| hot path: every format reads the same updates | ok | raw, fixed and sbe agree per packet size |
| ring: every reader of every format reads the same updates | ok | 9 runs, 1 distinct digests, 0 readers off |
| checkpoint: each jump lands on the replayed state | ok | 1 runs |
| takeover: the new primary equals the old one | ok | 1 takeovers |
| handshake: swapped fields and renamed meaning refused by name, a stale build as unknown | ok | same -> same, swapped -> reject_names, renamed -> reject_names, widened -> reject_unknown |
| shared memory: no torn or stale read | ok | 4,611,593 reads in 3 runs: 0 torn, 0 stale, 0 errors |

### Apple M4, round 2: the card (times only)

#### 1. State update

Every update of the window applied to the state of one shard. The hand-written pool is the floor, not a rival: the line is 1.25x.

| Form | Ir/update | ns/update | p50 | p99 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|
| xo_pool_x19 | - | 19.6 | 0.0 ns | 250 ns | 1,709 ns | 100,095 ns |
| pool | - | 18.3 | 0.0 ns | 250 ns | 1,750 ns | 2,323,878 ns |
| xo_pool_x19 with touches (report) | - | 53.2 | - | - | - | - |

Ratio - in Ir (n/a), 1.071x in time (report only). The judged rows are the primary's updates, which touch nothing (replay is the default replication). The row with touches is the delta path's primary (the replica case: one edit per 1 ms period, each change touched): - of the row without. The latencies time each update on its own (`--lat`).

#### 2. Late join

A joiner receives a snapshot and is ready when it can find an order by its id and read the book: the rivals decode and rebuild the order-id index (`--order-index 1`); xo_pool_x19 reloads with `admit` and uses the index in the buffer. Ir and times are snapshot (on the sender) plus ready (on the joiner).

| Form | Bytes | Warm Ir | Cold Ir | Warm p50 | Warm p99 | Cold | Rebuild p50 |
|---|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_x19 | 18.38 MB | - | - | 0.73 ms | 0.85 ms | 2.57 ms | 0.0 µs |
| pool | 14.24 MB | - | - | 2.19 ms | 2.67 ms | 7.74 ms | 1533.5 µs |
| zpp | 11.51 MB | - | - | 3.28 ms | 4.30 ms | 10.40 ms | 1769.2 µs |
| sbe | 10.44 MB | - | - | 3.89 ms | 5.35 ms | 10.63 ms | 1758.3 µs |
| fb | 12.43 MB | - | - | 5.05 ms | 6.23 ms | 11.94 ms | 1867.1 µs |
| cista | 12.66 MB | - | - | 6.22 ms | 7.44 ms | 12.24 ms | 1717.4 µs |
| xo_compact (reference) | 13.46 MB | - | - | 3.12 ms | 3.66 ms | 8.74 ms | 1638.1 µs |
| xo_verified (reference) | 13.46 MB | - | - | 3.26 ms | 3.77 ms | 8.86 ms | 1680.6 µs |

Warm: - against - (n/a). Cold: - against -, warm p50 time 0.332x against pool (report only).

#### 3. Replica keeps up

The replica replays the gateway's stream: it applies each 1 ms period's messages in one edit. Judged: its Ir per update against the hand-written pool applying the same updates, the floor (line 1.25x, as cell 1).

| Replay | Ir/update | ns/update |
|---|---:|---:|
| xo_pool_x19 replica | - | 21.2 |
| pool | - | 18.3 |

Ratio - (n/a); in time 1.157x (report only; the replica replaying alone, `--replay-only`, 5 runs, period p50 0.2 µs, p99 5.4 µs, prefaulted; the pool's runs alternate with them).

The delta path, for state that replay does not fit (report only). Per 1 ms period: the primary touches what it changes and encodes a touched-only delta, the replica applies it. The touches are the primary's updates with them less the same updates without (the replaying replica's).

| Per period | Ir | p50 | p99 |
|---|---:|---:|---:|
| Replica replays the period | - | 0.2 µs | 5.4 µs |
| Primary updates with touches | - | 0.8 µs | 12.4 µs |
| Of which touches | - | - | - |
| Primary delta encode | - | 0.8 µs | 12.8 µs |
| Replica delta apply | - | 0.5 µs | 5.8 µs |

596,738 periods. Touches + encode + apply over replay: - in Ir, 3.719x in time from the means of the replica case (where the replay shares the core); on the primary alone, touches + encode are - of the updates.

Bytes per second: deltas 0.65 MB (0.54 MB zstd), events 1.28 MB (0.44 MB zstd): 0.512x raw, 1.210x zstd. Takeover into a prefaulted standby: clone 1.64 ms, index 2.8 µs.

#### 4. Checkpoint

Save one checkpoint and load it with a check, to ready (as cell 2). xo_pool_x19_verified loads with the full check; the rivals decode with their verifiers and rebuild the order-id index. sbe and pool check nothing on load and are listed for reference.

| Form | Bytes | Warm Ir | Cold Ir | Warm p50 | Warm p99 | Cold | Rebuild p50 |
|---|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_x19_verified | 18.38 MB | - | - | 0.71 ms | 0.88 ms | 2.60 ms | 0.0 µs |
| zpp | 11.51 MB | - | - | 3.28 ms | 4.30 ms | 10.40 ms | 1769.2 µs |
| fb_verified | 12.43 MB | - | - | 5.36 ms | 6.23 ms | 12.03 ms | 1891.4 µs |
| cista_checked | 12.66 MB | - | - | 16.08 ms | 17.52 ms | 21.67 ms | 1829.0 µs |
| sbe (reference) | 10.44 MB | - | - | 3.89 ms | 5.35 ms | 10.63 ms | 1758.3 µs |
| pool (reference) | 14.24 MB | - | - | 2.19 ms | 2.67 ms | 7.74 ms | 1533.5 µs |

Warm: - against - (n/a). Warm p50 time: 0.217x against zpp (report only).

| Every | Checkpoints | Disk | zstd | Jump p50 | Jump max |
|---:|---:|---:|---:|---:|---:|
| 10 s | 60 | 1060.62 MB | 283.01 MB | 3.72 ms | 12.02 ms |

#### 5. Shared-memory publication (report only)

One writer publishes the state every 10 ms; lease readers read the first field in place, copy readers copy the whole state. No rival library; the line is set after two rounds. On macOS the bench's clock counts whole microseconds (0 is under 1 µs).

| Run | Publish p50 | Publish p99 | Publish max | vs alone | Lease first p50 | Lease first p99 | Copy first p50 |
|---|---:|---:|---:|---:|---:|---:|---:|
| alone | 1.82 ms | 2.35 ms | 3.47 ms | - | - | - | - |
| lease4 | 0.63 ms | 1.14 ms | 2.07 ms | 0.345x | 0.0 ns | 1,000 ns | - |
| stress | 1.43 ms | 1.90 ms | 3.55 ms | 0.781x | 0.0 ns | 1,000 ns | 577.5 µs |

#### 6. Hot path messages

Ir per update for one sender and one receiver (the bench's 4 readers counted once). raw writes the structs with a type tag and a byte count, and its reader checks both; fixed is the library's fixed messages; sbe is SBE. The line is 1.05x of raw.

| Packets | raw Ir | fixed Ir | sbe Ir | fixed/raw | sbe/raw | fixed/raw time | Verdict |
|---|---:|---:|---:|---:|---:|---:|---|
| feed packets | - | - | - | - | - | 1.028x | n/a |
| 1 update per packet | - | - | - | - | - | 0.994x | n/a |
| 48 updates per packet | - | - | - | - | - | 1.008x | n/a |

Through a shared-memory ring (report only):

| Format | Round trip p50 | Round trip p99 | Read p50 | Runs |
|---|---:|---:|---:|---:|
| raw | 208 ns | 417 ns | 0.0 ns | 5 |
| fixed | 208 ns | 417 ns | 0.0 ns | 5 |
| sbe | 208 ns | 416 ns | 0.0 ns | 5 |

Round trip p99, fixed over raw: 1.000x.

#### 7. Correctness

| Check | Result | Detail |
|---|---|---|
| final state digests equal (state, join, replica, primary, events, checkpoint) | ok | 89 digests, 1 distinct |
| hot path: every format reads the same updates | ok | raw, fixed and sbe agree per packet size |
| ring: every reader of every format reads the same updates | ok | 15 runs, 1 distinct digests, 0 readers off (30 readers with one-way samples below zero: clock offset, not counted) |
| checkpoint: each jump lands on the replayed state | ok | 1 runs |
| takeover: the new primary equals the old one | ok | 1 takeovers |
| handshake: swapped fields and renamed meaning refused by name, a stale build as unknown | ok | same -> same, swapped -> reject_names, renamed -> reject_names, widened -> reject_unknown |
| shared memory: no torn or stale read | ok | 11,046,582 reads in 3 runs: 0 torn, 0 stale, 0 errors |

## 2026-12-03, trading plan L6 with the library's `prefault()`, cloud x86_64 (4 vCPU Xeon 2.1 GHz) and Apple M4, P2996 d77eff1 -O2 libc++

The L6 runs of the two sections below (PR #434), again, with `pretouch(buf)` calling the library's
`XBuffer<T>::prefault()` (one `madvise(MADV_POPULATE_WRITE)` on Linux, an
atomic "or 0" per page on macOS) instead of doing it in the bench. Branch
commit `06902ef` (the library at `d8c8926`). Cloud: Linux 6.18, 4 KiB pages,
transparent huge pages `madvise`, `run.sh --l6 --ir --reps 5` pinned to one
CPU. Apple M4: the same tree from a source archive, `run.sh --l6 --reps 5`,
16 KiB pages, quiet for 3 minutes, load 1.3; `tests/test_prefault.cpp` passed
there with P2996 Clang (with and without exceptions) and Apple Clang (C++20).
Every state digest equals the earlier runs, every takeover ends equal. Record
only.

### Cloud x86_64: prefault before the open (L6, library)

The state is sized (index and pools reserved), then, with pre-touch (`prefault()`), every page of the buffer (64 MiB, 4096 B pages) is made resident before the seed; then the window. Page faults: minor faults of the process during the window (getrusage); preemptions: involuntary context switches.

Each update timed on its own (--lat); percentiles in ns, the median over 5 runs; max in µs, the median and every run.

| form | pre-touch | pre-touch ms | window faults | preemptions | p50 | p99 | p99.9 | p99.99 | max µs (median) | max µs (each run) | peak RSS MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|
| xo_pool_s19 | no |  | 5,825 | 7 | 35 | 604 | 2000 | 17586 | 830.2 | 606.8, 763.0, 830.2, 1138.2, 2039.9 | 835 |
| xo_pool_s19 | yes | 18.85 | 429 | 5 | 35 | 599 | 1922 | 17808 | 2187.3 | 273.3, 1205.3, 2187.3, 2850.2, 3012.1 | 874 |
| xo_pool_kv20 | no |  | 5,824 | 6 | 35 | 617 | 1992 | 16473 | 774.6 | 560.7, 695.8, 774.6, 1373.9, 7238.6 | 856 |
| xo_pool_kv20 | yes | 16.33 | 429 | 5 | 36 | 676 | 2086 | 20034 | 541.1 | 327.6, 335.9, 541.1, 628.9, 4086.9 | 885 |

Traced runs (--faults 1, one each): the fault count read around every update, and whether the update changed a capacity of the state (a book's pool or level array, or the index, grew or moved). Discard: the library gives the pages of a retired block of that many bytes or more back to the OS (Linux; 0 = off, a build with `XBUFFER_RETIRE_DISCARD_BYTES=0`). The extra reads slow every update down; read the split, not the absolute percentiles. Latency in µs.

| form | pre-touch | discard | window faults | updates with a fault | p50 | p99 | max | total ms | updates that grew | their faults | p50 | max | slowest without a fault |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_s19 | no | 16384 | 5,825 | 3,040 | 2.3 | 44.5 | 1841.5 | 18.54 | 127 | 2,910 | 13.4 | 718.8 | 2898.3 |
| xo_pool_s19 | yes | 16384 | 429 | 155 | 8.9 | 63.2 | 81.1 | 2.20 | 127 | 313 | 15.1 | 376.7 | 1906.7 |
| xo_pool_kv20 | no | 16384 | 5,824 | 3,039 | 2.3 | 36.5 | 591.7 | 16.23 | 127 | 2,910 | 13.0 | 591.7 | 2882.8 |
| xo_pool_kv20 | yes | 16384 | 429 | 155 | 4.1 | 43.2 | 61.6 | 1.24 | 127 | 313 | 8.5 | 268.9 | 2724.2 |
| xo_pool_s19 | no | off | 5,394 | 2,885 | 2.4 | 21.1 | 762.7 | 13.90 | 127 | 2,595 | 7.3 | 762.7 | 5621.6 |
| xo_pool_s19 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 4.6 | 299.6 | 385.3 |
| xo_pool_kv20 | no | off | 5,393 | 2,884 | 2.4 | 19.4 | 849.8 | 14.45 | 127 | 2,595 | 7.7 | 849.8 | 1781.6 |
| xo_pool_kv20 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 3.5 | 335.7 | 3582.4 |

The five slowest updates of each traced run: µs (faults, grew a capacity, action).

| form | pre-touch | discard | slowest updates |
|---|---|---:|---|
| xo_pool_s19 | no | 16384 | 2898.3 (0, -, A), 1919.6 (0, -, A), 1841.5 (1, -, A), 718.8 (321, grew, A), 640.7 (321, grew, A) |
| xo_pool_s19 | yes | 16384 | 1906.7 (0, -, A), 533.7 (0, -, D), 376.7 (0, grew, A), 348.6 (0, grew, A), 286.5 (0, -, D) |
| xo_pool_kv20 | no | 16384 | 2882.8 (0, -, D), 1913.4 (0, -, D), 1848.9 (0, -, D), 1665.7 (0, -, D), 1289.3 (0, -, D) |
| xo_pool_kv20 | yes | 16384 | 2724.2 (0, -, D), 1409.4 (0, -, D), 543.5 (0, -, A), 527.2 (0, -, D), 268.9 (0, grew, A) |
| xo_pool_s19 | no | off | 5621.6 (0, -, D), 3483.2 (0, -, D), 1720.5 (0, -, A), 1658.3 (0, -, D), 960.7 (0, -, D) |
| xo_pool_s19 | yes | off | 385.3 (0, -, A), 310.7 (0, -, D), 299.6 (0, grew, A), 285.5 (0, grew, A), 283.8 (0, -, D) |
| xo_pool_kv20 | no | off | 1781.6 (0, -, A), 849.8 (321, grew, A), 647.0 (321, grew, A), 420.1 (161, grew, A), 405.9 (0, -, A) |
| xo_pool_kv20 | yes | off | 3582.4 (0, -, A), 1920.2 (0, -, A), 1887.3 (0, -, A), 1797.9 (0, -, D), 1535.6 (0, -, A) |

Instructions of the window (callgrind, user space only: a page fault is the kernel's).

| form | pre-touch | Ir/update |
|---|---|---:|
| xo_pool_s19 | no | 309.11 |
| xo_pool_s19 | yes | 309.11 |

Takeover (case replica, xo_pool_s19, 1 ms periods): at the middle of the window the replica is copied into a writable buffer, the new primary. clone(): a new buffer; standby: `clone_into()` a buffer made at the open with the primary's size and limit; pre-touched: the same with the standby (and the primary) pre-touched. Copy ms over the runs; faults: of the copy, and of the primary's own updates before and after the takeover (median); period: the primary's apply time per 1 ms period, µs, median over the runs.

| target | runs | copy ms p50 | max | copy faults | copied MiB | pre-touch ms | primary faults before | after | period p99 before | p99.9 | max | p99 after | p99.9 | max | digests equal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| clone() | 5 | 24.86 | 30.05 | 11,139 | 44 |  | 7,394 | 41 | 51.0 | 155.4 | 2148.3 | 35.0 | 86.9 | 793.2 | yes |
| standby | 5 | 25.24 | 30.79 | 11,139 | 44 |  | 7,394 | 41 | 49.0 | 154.7 | 1984.7 | 36.5 | 92.1 | 1842.7 | yes |
| standby, pre-touched | 5 | 7.18 | 8.33 | 1 | 44 | 17.84 | 2,029 | 41 | 51.6 | 158.6 | 2441.2 | 36.5 | 94.3 | 2928.4 | yes |

### Apple M4: prefault before the open (L6, library)

The state is sized (index and pools reserved), then, with pre-touch (`prefault()`), every page of the buffer (64 MiB, 16384 B pages) is made resident before the seed; then the window. Page faults: minor faults of the process during the window (getrusage); preemptions: involuntary context switches.

Each update timed on its own (--lat); percentiles in ns, the median over 5 runs; max in µs, the median and every run.

| form | pre-touch | pre-touch ms | window faults | preemptions | p50 | p99 | p99.9 | p99.99 | max µs (median) | max µs (each run) | peak RSS MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|
| xo_pool_s19 | no |  | 1,339 | 14 | 0 | 250 | 958 | 1708 | 104.6 | 85.4, 94.1, 104.6, 113.1, 140.0 | 844 |
| xo_pool_s19 | yes | 2.61 | 0 | 14 | 0 | 250 | 958 | 1667 | 52.4 | 37.8, 38.0, 52.4, 73.6, 90.8 | 882 |
| xo_pool_kv20 | no |  | 1,339 | 10 | 0 | 250 | 959 | 1709 | 96.0 | 93.1, 95.9, 96.0, 99.7, 118.4 | 865 |
| xo_pool_kv20 | yes | 2.12 | 0 | 11 | 0 | 250 | 958 | 1667 | 45.6 | 41.6, 43.6, 45.6, 53.9, 116.7 | 893 |

Traced runs (--faults 1, one each): the fault count read around every update, and whether the update changed a capacity of the state (a book's pool or level array, or the index, grew or moved). Discard: the library gives the pages of a retired block of that many bytes or more back to the OS (Linux; 0 = off, a build with `XBUFFER_RETIRE_DISCARD_BYTES=0`). The extra reads slow every update down; read the split, not the absolute percentiles. Latency in µs.

| form | pre-touch | discard | window faults | updates with a fault | p50 | p99 | max | total ms | updates that grew | their faults | p50 | max | slowest without a fault |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_s19 | no | off | 1,339 | 737 | 1.3 | 37.9 | 104.8 | 1.91 | 127 | 690 | 1.7 | 104.8 | 14.6 |
| xo_pool_s19 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 1.0 | 85.6 | 85.6 |
| xo_pool_kv20 | no | off | 1,339 | 737 | 1.2 | 34.3 | 92.6 | 1.87 | 127 | 690 | 1.6 | 92.6 | 15.7 |
| xo_pool_kv20 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 1.0 | 50.9 | 50.9 |

The five slowest updates of each traced run: µs (faults, grew a capacity, action).

| form | pre-touch | discard | slowest updates |
|---|---|---:|---|
| xo_pool_s19 | no | off | 104.8 (81, grew, A), 94.8 (81, grew, A), 51.2 (41, grew, A), 49.1 (41, grew, A), 47.8 (41, grew, A) |
| xo_pool_s19 | yes | off | 85.6 (0, grew, A), 53.4 (0, grew, A), 35.8 (0, grew, A), 29.5 (0, -, A), 28.0 (0, grew, A) |
| xo_pool_kv20 | no | off | 92.6 (81, grew, A), 85.0 (81, grew, A), 56.8 (41, grew, A), 48.4 (41, grew, A), 48.2 (41, grew, A) |
| xo_pool_kv20 | yes | off | 50.9 (0, grew, A), 49.9 (0, grew, A), 44.5 (0, grew, A), 39.7 (0, grew, A), 29.1 (0, grew, A) |

Takeover (case replica, xo_pool_s19, 1 ms periods): at the middle of the window the replica is copied into a writable buffer, the new primary. clone(): a new buffer; standby: `clone_into()` a buffer made at the open with the primary's size and limit; pre-touched: the same with the standby (and the primary) pre-touched. Copy ms over the runs; faults: of the copy, and of the primary's own updates before and after the takeover (median); period: the primary's apply time per 1 ms period, µs, median over the runs.

| target | runs | copy ms p50 | max | copy faults | copied MiB | pre-touch ms | primary faults before | after | period p99 before | p99.9 | max | p99 after | p99.9 | max | digests equal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| clone() | 5 | 2.63 | 2.80 | 2,787 | 44 |  | 1,019 | 171 | 17.2 | 68.6 | 292.2 | 9.0 | 24.0 | 214.1 | yes |
| standby | 5 | 2.64 | 2.95 | 2,785 | 44 |  | 1,019 | 171 | 17.2 | 68.5 | 282.7 | 9.0 | 23.8 | 206.6 | yes |
| standby, pre-touched | 5 | 1.37 | 1.42 | 1 | 44 | 2.67 | 368 | 171 | 17.1 | 68.1 | 276.8 | 9.0 | 23.9 | 203.8 | yes |

### Reading the library runs

1. **The library does what the bench did.** On the cloud the window keeps
   429 faults with `prefault()` against 431 with the bench's own
   `madvise` (0 against 0 with retired blocks keeping their pages), and the
   call itself takes 2 more (15,653 against 15,651 for s19): the same total.
   The two that moved are code pages, not the buffer's: `prefault()` is cold
   code and shares a 4 KiB text page with cold paths of the library
   (`note_spare`, `note_shrunk_cold`), and the updates that grow a pool take
   2 faults fewer in the traced runs (313 against 315). The same on the M4: 3,913 and 0 against 3,912
   and 1. Instructions are the same to the unit (309.11 per update), so the
   hot path is untouched; the takeover copy into a prefaulted standby takes
   1 fault, as before (cloud 7.18 ms against 24.86 for `clone()`).
2. **On the M4 the library's call came out faster than the bench's
   touches**, with the same fault counts: the takeover copy into a
   prefaulted standby 1.37 ms (1.13 to 1.42) against 2.47 ms (1.51 to 2.64)
   in the earlier run, the slowest update of the window (median of five)
   52 against 97 us for s19 and 46 against 87 us for kv20. The only
   difference in the code is how each page is first written (an atomic "or
   0" against a read and a write of the byte); the cause was not looked
   into, and M4 times are a record only. The longest stall left on the M4
   is still a pool's copy when it outgrows its reserve (traced: 86 us for
   s19, 51 us for kv20, no fault).

## 2026-12-03, trading plan L6 (pre-touch before the open), cloud x86_64 (4 vCPU Xeon 2.1 GHz), P2996 d77eff1 -O2 libc++

Library at main 59f9799 (L7, L1 and L3 merged). Linux 6.18, 4 KiB pages,
transparent huge pages `madvise` (so none here). `run.sh --l6 --ir --reps 5`,
pinned to one CPU. Every state digest equals the earlier runs, every takeover
ends equal. Record only: on this VM the clock is indicative and the page
fault counts and instruction counts are the result; wall-clock lines are
judged on the Apple M4.

### Pre-touching the buffer before the open (L6)

The state is sized (index and pools reserved), then, with pre-touch, every page of the buffer (64 MiB, 4096 B pages) is made resident before the seed; then the window. Page faults: minor faults of the process during the window (getrusage); preemptions: involuntary context switches.

Each update timed on its own (--lat); percentiles in ns, the median over 5 runs; max in µs, the median and every run.

| form | pre-touch | pre-touch ms | window faults | preemptions | p50 | p99 | p99.9 | p99.99 | max µs (median) | max µs (each run) | peak RSS MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|
| xo_pool_s19 | no |  | 5,825 | 6 | 45 | 678 | 2660 | 16822 | 2559.1 | 1689.3, 2159.5, 2559.1, 2679.9, 2944.0 | 835 |
| xo_pool_s19 | yes | 20.15 | 431 | 5 | 45 | 646 | 2540 | 15847 | 2155.5 | 799.9, 966.1, 2155.5, 2162.3, 2341.3 | 874 |
| xo_pool_kv20 | no |  | 5,824 | 6 | 46 | 668 | 3289 | 17554 | 2887.3 | 2191.1, 2642.8, 2887.3, 3006.2, 4957.1 | 856 |
| xo_pool_kv20 | yes | 14.41 | 431 | 5 | 46 | 646 | 2531 | 15360 | 2924.2 | 884.2, 1012.5, 2924.2, 4738.2, 5736.2 | 885 |

Traced runs (--faults 1, one each): the fault count read around every update, and whether the update changed a capacity of the state (a book's pool or level array, or the index, grew or moved). Discard: the library gives the pages of a retired block of that many bytes or more back to the OS (Linux; 0 = off, a build with `XBUFFER_RETIRE_DISCARD_BYTES=0`). The extra reads slow every update down; read the split, not the absolute percentiles. Latency in µs.

| form | pre-touch | discard | window faults | updates with a fault | p50 | p99 | max | total ms | updates that grew | their faults | p50 | max | slowest without a fault |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_s19 | no | 16384 | 5,825 | 3,040 | 2.1 | 25.1 | 829.4 | 14.95 | 127 | 2,910 | 11.7 | 829.4 | 3081.2 |
| xo_pool_s19 | yes | 16384 | 431 | 156 | 6.9 | 62.4 | 75.7 | 2.01 | 127 | 315 | 9.8 | 496.2 | 4277.7 |
| xo_pool_kv20 | no | 16384 | 5,824 | 3,039 | 2.3 | 28.0 | 632.2 | 14.53 | 127 | 2,910 | 12.1 | 632.2 | 4525.6 |
| xo_pool_kv20 | yes | 16384 | 431 | 156 | 6.9 | 67.3 | 71.8 | 1.93 | 127 | 315 | 12.6 | 347.7 | 3011.6 |
| xo_pool_s19 | no | off | 5,394 | 2,885 | 2.6 | 18.0 | 657.3 | 14.26 | 127 | 2,595 | 8.7 | 657.3 | 2685.9 |
| xo_pool_s19 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 4.6 | 349.3 | 1226.7 |
| xo_pool_kv20 | no | off | 5,393 | 2,884 | 2.3 | 16.3 | 670.3 | 12.68 | 127 | 2,595 | 7.3 | 670.3 | 2273.0 |
| xo_pool_kv20 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 3.9 | 318.5 | 318.5 |

The five slowest updates of each traced run: µs (faults, grew a capacity, action).

| form | pre-touch | discard | slowest updates |
|---|---|---:|---|
| xo_pool_s19 | no | 16384 | 3081.2 (0, -, D), 1402.8 (0, -, A), 1303.6 (0, -, D), 1256.6 (0, -, D), 1228.1 (0, -, A) |
| xo_pool_s19 | yes | 16384 | 4277.7 (0, -, A), 3925.7 (0, -, A), 1165.3 (0, -, D), 850.1 (0, -, F), 675.0 (0, -, D) |
| xo_pool_kv20 | no | 16384 | 4525.6 (0, -, D), 632.2 (321, grew, A), 618.7 (321, grew, A), 422.2 (0, -, D), 352.8 (161, grew, A) |
| xo_pool_kv20 | yes | 16384 | 3011.6 (0, -, A), 2911.4 (0, -, A), 1576.3 (0, -, D), 1567.3 (0, -, A), 1303.3 (0, -, D) |
| xo_pool_s19 | no | off | 2685.9 (0, -, D), 2654.3 (0, -, A), 2412.3 (0, -, A), 1968.8 (0, -, A), 1061.5 (0, -, D) |
| xo_pool_s19 | yes | off | 1226.7 (0, -, A), 908.4 (0, -, A), 755.3 (0, -, A), 362.9 (0, -, F), 349.3 (0, grew, A) |
| xo_pool_kv20 | no | off | 2273.0 (0, -, D), 2117.6 (0, -, D), 2111.4 (0, -, A), 2104.9 (0, -, D), 1514.1 (0, -, F) |
| xo_pool_kv20 | yes | off | 318.5 (0, grew, A), 289.1 (0, grew, A), 288.2 (0, -, A), 202.6 (0, -, C), 186.1 (0, -, A) |

Instructions of the window (callgrind, user space only: a page fault is the kernel's).

| form | pre-touch | Ir/update |
|---|---|---:|
| xo_pool_s19 | no | 309.11 |
| xo_pool_s19 | yes | 309.11 |

Takeover (case replica, xo_pool_s19, 1 ms periods): at the middle of the window the replica is copied into a writable buffer, the new primary. clone(): a new buffer; standby: `clone_into()` a buffer made at the open with the primary's size and limit; pre-touched: the same with the standby (and the primary) pre-touched. Copy ms over the runs; faults: of the copy, and of the primary's own updates before and after the takeover (median); period: the primary's apply time per 1 ms period, µs, median over the runs.

| target | runs | copy ms p50 | max | copy faults | copied MiB | pre-touch ms | primary faults before | after | period p99 before | p99.9 | max | p99 after | p99.9 | max | digests equal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| clone() | 5 | 27.70 | 32.68 | 11,139 | 44 |  | 7,394 | 41 | 47.8 | 205.6 | 3261.7 | 28.9 | 77.8 | 2846.1 | yes |
| standby | 5 | 29.68 | 35.67 | 11,139 | 44 |  | 7,394 | 41 | 46.1 | 176.5 | 3520.5 | 29.5 | 78.4 | 2343.6 | yes |
| standby, pre-touched | 5 | 5.98 | 6.98 | 1 | 44 | 18.57 | 2,029 | 41 | 46.1 | 168.4 | 3461.9 | 29.8 | 79.8 | 2874.2 | yes |

### Reading the L6 results (cloud)

1. **Pre-touch removes the page faults of the session, and only them.**
   The window takes 5,825 minor faults without it (3,040 updates, 14.9 ms
   in all over the 10 minutes, the slowest 829 µs: a pool growing into 321
   fresh pages). With it, 431 are left, in 156 updates (2.0 ms in all, the
   slowest 76 µs). Instructions are the same to the unit (309.11 per
   update): the faults are the kernel's time, not the program's.
2. **The 431 that are left come from the library, not from pages the
   pre-touch missed.** On Linux a retired block of 16 KiB or more gives its
   whole pages back to the OS (`XBUFFER_RETIRE_DISCARD_BYTES`,
   `madvise(MADV_DONTNEED)`: a pool that grew leaves its old block), and
   they fault again when the block is reused. Built with the switch at 0,
   the pre-touched window takes no fault at all (and the unpretouched one
   5,394). Builds for Apple platforms and Windows never discard.
3. **A pool that outgrows its reserve still stalls, faults or not.** 127
   updates grow a book's pool or level array (copy into a block twice the
   size, clear the old one). Pre-touch takes their fault part off (s19 max
   829 -> 496 µs; with the old block kept, 657 -> 349 µs); the copy is left.
   That is the reserve's job (per-book pool sizes for the worst day, as the
   index already is), not the pre-touch's.
4. **The VM's own stalls are larger than all of that.** The slowest updates
   of every run, pre-touched or not, are fault-free and take 1-6 ms with no
   capacity change: the hypervisor, not the program. So the per-update
   maximum cannot show the pre-touch here (median of the five maxima 2.56 ->
   2.16 ms for s19, 2.89 -> 2.92 for kv20); p99.99 moves 16.8 -> 15.8 µs.
   The Apple M4 run decides the wall-clock line.
5. **The takeover copy is 4.6x faster into a pre-touched standby.**
   `clone()` into a new buffer: 27.7 ms (median of 5), 11,139 faults for 44
   MiB. `clone_into()` a standby made at the open but not touched: the same
   faults, 29.7 ms. The same standby pre-touched: 6.0 ms, 1 fault. So the
   P1 inference holds: about 22 ms of the cloud takeover is page faults
   (about 2 µs each on this VM). The pre-touch moves 18.6 ms to before the
   open. No library change is needed for this: `clone_into()` exists.
6. **Cost:** the whole 64 MiB buffer is resident from the open: peak RSS
   +39 MiB (s19) and +29 MiB (kv20) against touching pages as needed.
   Pre-touch time 14-20 ms (`MADV_POPULATE_WRITE`), before the open.
7. **After the middle of the window the primary barely faults** (41 faults
   after the takeover against 7,394 before): the pools fill up during the
   first minutes of the session, which is where pre-touch pays.

## 2026-12-03, trading plan L6 (pre-touch before the open), Apple M4 (16 GB, macOS 27.2.1), P2996 d77eff1 -O2 libc++

The same tree (`run.sh --l6 --reps 5`, source archive of 0e18088), 16 KiB
pages, `SDKROOT` the Command Line Tools' MacOSX26.5.sdk. Quiet for 3
minutes before the run, load 1.6, display asleep. Every state digest equals
the cloud's, every takeover ends equal. Apple builds never discard retired
blocks' pages, so there is no second build. The counter steps every 41.7 ns
(p50 reads 0). Record only.

### Pre-touching the buffer before the open (L6)

The state is sized (index and pools reserved), then, with pre-touch, every page of the buffer (64 MiB, 16384 B pages) is made resident before the seed; then the window. Page faults: minor faults of the process during the window (getrusage); preemptions: involuntary context switches.

Each update timed on its own (--lat); percentiles in ns, the median over 5 runs; max in µs, the median and every run.

| form | pre-touch | pre-touch ms | window faults | preemptions | p50 | p99 | p99.9 | p99.99 | max µs (median) | max µs (each run) | peak RSS MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|
| xo_pool_s19 | no |  | 1,340 | 18 | 0 | 292 | 959 | 1750 | 105.0 | 89.7, 96.6, 105.0, 112.9, 114.1 | 844 |
| xo_pool_s19 | yes | 2.95 | 1 | 8 | 0 | 291 | 958 | 1708 | 96.5 | 51.4, 88.9, 96.5, 101.7, 111.4 | 882 |
| xo_pool_kv20 | no |  | 1,339 | 9 | 0 | 291 | 1041 | 1916 | 116.8 | 95.9, 98.2, 116.8, 130.3, 348.7 | 865 |
| xo_pool_kv20 | yes | 2.54 | 0 | 16 | 0 | 291 | 959 | 1709 | 87.1 | 65.3, 84.4, 87.1, 104.7, 132.5 | 893 |

Traced runs (--faults 1, one each): the fault count read around every update, and whether the update changed a capacity of the state (a book's pool or level array, or the index, grew or moved). Discard: the library gives the pages of a retired block of that many bytes or more back to the OS (Linux; 0 = off, a build with `XBUFFER_RETIRE_DISCARD_BYTES=0`). The extra reads slow every update down; read the split, not the absolute percentiles. Latency in µs.

| form | pre-touch | discard | window faults | updates with a fault | p50 | p99 | max | total ms | updates that grew | their faults | p50 | max | slowest without a fault |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| xo_pool_s19 | no | off | 1,340 | 738 | 1.2 | 34.8 | 92.9 | 1.83 | 127 | 690 | 1.9 | 92.9 | 15.5 |
| xo_pool_s19 | yes | off | 1 | 1 | 1.6 | 1.6 | 1.6 | 0.00 | 127 | 0 | 1.0 | 94.1 | 94.1 |
| xo_pool_kv20 | no | off | 1,339 | 737 | 1.2 | 38.4 | 101.4 | 2.03 | 127 | 690 | 2.0 | 101.4 | 11.8 |
| xo_pool_kv20 | yes | off | 0 | 0 | 0.0 | 0.0 | 0.0 | 0.00 | 127 | 0 | 1.0 | 105.9 | 105.9 |

The five slowest updates of each traced run: µs (faults, grew a capacity, action).

| form | pre-touch | discard | slowest updates |
|---|---|---:|---|
| xo_pool_s19 | no | off | 92.9 (81, grew, A), 91.2 (81, grew, A), 53.5 (41, grew, A), 50.9 (41, grew, A), 47.9 (41, grew, A) |
| xo_pool_s19 | yes | off | 94.1 (0, grew, A), 57.1 (0, grew, A), 36.1 (0, grew, A), 28.3 (0, grew, A), 27.4 (0, grew, A) |
| xo_pool_kv20 | no | off | 101.4 (81, grew, A), 96.7 (81, grew, A), 50.2 (41, grew, A), 48.9 (41, grew, A), 47.9 (41, grew, A) |
| xo_pool_kv20 | yes | off | 105.9 (0, grew, A), 97.8 (0, grew, A), 60.2 (0, grew, A), 59.0 (0, grew, A), 58.5 (0, grew, A) |

Takeover (case replica, xo_pool_s19, 1 ms periods): at the middle of the window the replica is copied into a writable buffer, the new primary. clone(): a new buffer; standby: `clone_into()` a buffer made at the open with the primary's size and limit; pre-touched: the same with the standby (and the primary) pre-touched. Copy ms over the runs; faults: of the copy, and of the primary's own updates before and after the takeover (median); period: the primary's apply time per 1 ms period, µs, median over the runs.

| target | runs | copy ms p50 | max | copy faults | copied MiB | pre-touch ms | primary faults before | after | period p99 before | p99.9 | max | p99 after | p99.9 | max | digests equal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| clone() | 5 | 2.60 | 3.56 | 2,787 | 44 |  | 1,019 | 171 | 17.0 | 68.8 | 283.4 | 9.0 | 24.1 | 245.8 | yes |
| standby | 5 | 2.71 | 3.46 | 2,785 | 44 |  | 1,019 | 171 | 17.0 | 68.2 | 271.6 | 9.0 | 24.0 | 269.1 | yes |
| standby, pre-touched | 5 | 2.47 | 2.64 | 1 | 44 | 2.81 | 368 | 171 | 17.1 | 67.5 | 285.6 | 9.1 | 24.6 | 227.2 | yes |

### Reading the L6 results (Apple M4)

1. **Pre-touch removes every page fault of the window here too** (s19
   1,340 -> 1, kv20 1,339 -> 0; 16 KiB pages, so a quarter of the cloud's
   count), at 2.5-3.0 ms before the open and +38 / +28 MiB peak RSS.
2. **But a fault costs little on this machine, and the largest stall is not
   a fault.** The slowest updates of every run are a book's pool growing
   past its reserve (127 updates; the five slowest of each traced run all
   grew). Pre-touched, they take as long without a fault as they took with
   81: s19 92.9 -> 94.1 us, kv20 101.4 -> 105.9 us. The per-update maximum,
   median of 5 runs, moves within its run-to-run spread: s19 105.0 -> 96.5
   us, kv20 116.8 -> 87.1 us (one kv20 run without pre-touch reached 349
   us, on a cancel). p99.99 1,750 -> 1,708 ns (s19)
   and 1,916 -> 1,709 ns (kv20); the faulted updates added up to 1.8-2.0 ms
   over the ten minutes.
3. **The takeover gains 5% at the median** (2.60 ms `clone()`, 2.71 ms
   untouched standby, 2.47 ms pre-touched standby; the worst of 5 runs 3.56
   -> 2.64 ms): the 2,787 faults of a 44 MiB copy cost about 0.1-0.2 ms here
   against about 22 ms on the cloud VM.
4. So, by platform: on the cloud VM a fault costs about 2 us and pre-touch
   takes 13 ms of faulted updates out of the window and 22 ms out of the
   takeover; on the M4 it takes out about 2 ms and 0.1-0.2 ms, and the
   remaining stall of about 0.1 ms is the pool's copy when it outgrows its
   reserve, which only a larger reserve removes.

## 2026-12-03, trading plan P1 (V1b, V2, V3, V5), cloud x86_64 (4 vCPU Xeon 2.1 GHz), P2996 d77eff1 -O2 libc++

Library at main 8f9eac6 (v2.0.0 and the first ported fixes, none on these
paths). The window cut by the fixed-order extractor; every digest equals the
earlier runs, and every replica, takeover and checkpoint jump ends equal.
Times are medians of 3 runs pinned to one CPU (joins: 21 repetitions per
run); the replica and checkpoint cases run once per form. Record only:
wall-clock lines are judged on bare metal.

### Order index in the buffer (V1b)

Ready = reload (admit) of a `save_compact_into` snapshot, plus the index
rebuild where the index is outside the buffer (`xo_pool_ext`, `pool`);
ratios against `xo_compact`. State: ns per update against the pool (Ir in
the state table of `summary.md`: 300.4, 303.2, 304.6, 309.1 and 299.8, that
is 1.14x to 1.18x the pool's 263.0).

| form | snapshot bytes | ready cold ms | vs | ready warm p50 ms | vs | ready warm p99 ms | vs | of which rebuild warm p50 ms | state ns/update | vs pool |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| xo_compact | 13460960 | 6.42 | 1.00x | 0.98 | 1.00x | 1.90 | 1.00x |  |  |  |
| xo_pool_kv20 | 30177248 | 14.65 | 2.28x | 2.83 | 2.90x | 6.73 | 3.55x | 0.00 | 39.2 | 0.80x |
| xo_pool_kv19 | 23099360 | 10.79 | 1.68x | 1.92 | 1.97x | 3.45 | 1.82x | 0.00 | 38.2 | 0.78x |
| xo_pool_s20 | 20740048 | 10.35 | 1.61x | 1.64 | 1.68x | 3.40 | 1.79x | 0.00 | 37.9 | 0.77x |
| xo_pool_s19 | 18380752 | 8.70 | 1.35x | 1.32 | 1.35x | 2.43 | 1.28x | 0.00 | 46.6 | 0.95x |
| xo_pool_ext | 16021416 | 23.07 | 3.59x | 6.42 | 6.58x | 13.64 | 7.19x | 4.44 | 43.8 | 0.89x |
| pool | 14237328 | 18.92 | 2.95x | 5.01 | 5.13x | 7.73 | 4.07x | 3.90 | 49.1 | 1.00x |

### Replica (V2)

Per period of feed time, µs; bytes per second over the window (peak: the
busiest second); `(touches)`: the baseline keeps no copy
(`XDeltaRecord::touches`) and the delta carries every touched byte.

| form | period ms | deltas | delta B/s | zstd | peak B/s | event B/s | zstd | peak B/s | encode p50 µs | p99 | p99.9 | replica apply p50 µs | p99 | event apply p50 µs | p99 | primary ns/update | digest delta encode p50 µs | digests equal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| xo_pool_kv20 | 1 | 596738 | 674,215 | 555,882 | 27,112,184 | 1,275,787 | 443,718 | 24,569,856 | 31.2 | 102.4 | 216.5 | 0.9 | 12.7 | 1.0 | 23.8 | 150.9 | 10163.2 | yes |
| xo_pool_kv20 | 10 | 60000 | 507,893 | 377,139 | 21,371,904 | 1,275,787 | 369,315 | 24,569,856 | 77.5 | 433.5 | 969.3 | 7.5 | 78.1 | 12.1 | 170.9 | 145.4 | 10388.7 | yes |
| xo_pool_s19 | 1 | 596738 | 652,082 | 536,150 | 26,909,907 | 1,275,787 | 443,718 | 24,569,856 | 26.1 | 94.3 | 225.3 | 0.9 | 12.0 | 1.1 | 26.3 | 157.5 | 8045.9 | yes |
| xo_pool_s19 | 10 | 60000 | 487,139 | 359,984 | 21,104,597 | 1,275,787 | 369,315 | 24,569,856 | 54.5 | 279.8 | 603.0 | 6.1 | 63.0 | 10.4 | 150.1 | 120.8 | 7888.2 | yes |
| xo_pool_ext | 1 | 596738 | 616,565 | 505,930 | 26,665,571 | 1,275,787 | 443,718 | 24,569,856 | 24.1 | 82.2 | 161.6 | 0.8 | 10.2 | 1.0 | 23.3 | 141.0 | 7772.7 | yes |
| xo_pool_ext | 10 | 60000 | 459,099 | 337,956 | 20,811,613 | 1,275,787 | 369,315 | 24,569,856 | 54.2 | 266.0 | 563.4 | 5.9 | 57.7 | 11.9 | 164.3 | 133.9 | 8494.6 | yes |
| xo_pool_s19 (touches) | 1 | 596738 | 28,589,593 | 6,723,887 | 135,995,840 | 1,275,787 | 443,718 | 24,569,856 | 214.8 | 601.8 | 1008.0 | 2.0 | 40.0 | 2.3 | 39.2 | 237.7 | 8341.4 | yes |
| xo_pool_s19 (touches) | 10 | 60000 | 19,976,977 | 4,738,905 | 96,362,594 | 1,275,787 | 369,315 | 24,569,856 | 247.6 | 656.5 | 1079.5 | 15.6 | 114.2 | 17.3 | 181.9 | 160.6 | 7984.3 | yes |

Key delta, then the takeover at the middle of the window, ms:

| form | period ms | key delta bytes | zstd | encode | apply | clone | indexes after clone | new key delta bytes | encode | apply | new primary = old primary |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| xo_pool_kv20 | 1 | 976,466 | 506,206 | 32.96 | 7.46 | 25.40 | 0.01 | 11,528,328 | 53.85 | 22.55 | yes |
| xo_pool_kv20 | 10 | 976,466 | 506,206 | 29.94 | 7.05 | 27.81 | 0.01 | 11,528,347 | 65.55 | 29.41 | yes |
| xo_pool_s19 | 1 | 884,935 | 432,953 | 18.07 | 2.68 | 20.97 | 0.01 | 9,431,150 | 42.00 | 15.16 | yes |
| xo_pool_s19 | 10 | 884,935 | 432,953 | 22.14 | 3.76 | 23.73 | 0.01 | 9,431,157 | 40.45 | 16.08 | yes |
| xo_pool_ext | 1 | 795,248 | 364,736 | 15.61 | 1.71 | 19.49 | 17.96 | 8,350,992 | 36.01 | 13.32 | yes |
| xo_pool_ext | 10 | 795,248 | 364,737 | 14.95 | 1.61 | 25.25 | 28.86 | 8,350,992 | 47.77 | 18.33 | yes |
| xo_pool_s19 (touches) | 1 | 884,935 | 432,953 | 6.85 | 3.81 | 23.11 | 0.01 | 9,431,150 | 24.20 | 16.07 | yes |
| xo_pool_s19 (touches) | 10 | 884,935 | 432,953 | 5.58 | 2.92 | 19.20 | 0.01 | 9,431,157 | 19.40 | 13.09 | yes |

### Replay checkpoints (V3)

A checkpoint every N seconds of the ten minutes; a jump reads the latest
one (page cache), reloads it with the full check, rebuilds the
process-local indexes and replays; 20 random targets.

| form | kind | N s | checkpoints | disk MB | zstd MB | jump p50 ms | jump max ms | read p50 | load p50 | replay p50 | save p50 ms | jump digests equal |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| xo | compact | 1 | 600 | 7,777 | 1,484 | 4.69 | 15.14 | 2.49 | 1.64 | 0.57 | 3.76 | yes |
| xo | compact | 5 | 120 | 1,550 | 296 | 5.67 | 12.14 | 2.42 | 1.60 | 2.07 | 3.76 | yes |
| xo | compact | 10 | 60 | 773 | 147 | 8.18 | 19.33 | 2.40 | 1.70 | 4.05 | 3.76 | yes |
| xo | compact | 30 | 20 | 255 | 48 | 20.30 | 48.17 | 2.81 | 2.34 | 15.09 | 3.76 | yes |
| xo | compact | 60 | 10 | 123 | 23 | 28.24 | 48.69 | 2.92 | 2.71 | 22.80 | 3.76 | yes |
| xo | compact | 600 | 1 | 2 | 0 | 316.82 | 608.13 | 0.51 | 0.31 | 316.00 | 3.76 | yes |
| xo | image | 1 | 600 | 12,046 | 1,741 | 9.29 | 28.10 | 4.60 | 4.06 | 0.60 | 4.63 | yes |
| xo | image | 5 | 120 | 2,401 | 347 | 11.10 | 13.93 | 4.70 | 4.43 | 2.50 | 4.63 | yes |
| xo | image | 10 | 60 | 1,196 | 173 | 14.36 | 35.08 | 4.69 | 4.65 | 4.27 | 4.63 | yes |
| xo | image | 30 | 20 | 394 | 57 | 27.55 | 59.81 | 4.68 | 4.77 | 17.31 | 4.63 | yes |
| xo | image | 60 | 10 | 190 | 27 | 32.95 | 56.83 | 4.66 | 4.72 | 24.02 | 4.63 | yes |
| xo | image | 600 | 1 | 3 | 0 | 314.07 | 632.96 | 0.64 | 0.46 | 312.87 | 4.63 | yes |
| xo_pool_s19 | compact | 1 | 600 | 10,669 | 2,854 | 6.84 | 20.57 | 3.55 | 2.29 | 0.80 | 2.72 | yes |
| xo_pool_s19 | compact | 5 | 120 | 2,128 | 569 | 8.93 | 21.66 | 3.25 | 2.00 | 3.46 | 2.72 | yes |
| xo_pool_s19 | compact | 10 | 60 | 1,061 | 283 | 12.80 | 36.99 | 3.23 | 2.06 | 7.40 | 2.72 | yes |
| xo_pool_s19 | compact | 30 | 20 | 350 | 93 | 29.86 | 52.31 | 4.06 | 3.11 | 22.68 | 2.72 | yes |
| xo_pool_s19 | compact | 60 | 10 | 170 | 45 | 35.33 | 60.80 | 3.46 | 2.72 | 29.63 | 2.72 | yes |
| xo_pool_s19 | compact | 600 | 1 | 5 | 0 | 382.00 | 761.34 | 0.86 | 0.58 | 380.11 | 2.72 | yes |

Mean checkpoint bytes:

| form | mean compact bytes | mean image bytes | mean default-emission bytes | compact zstd | image zstd |
|---|---:|---:|---:|---:|---:|
| xo | 12,961,051 | 20,076,536 | 20,074,990 | 2,474,049 | 2,902,211 |
| xo_pool_s19 | 17,781,477 | 44,588,104 | 18,752,389 | 4,756,402 | 4,788,498 |
| xo_pool_kv20 | 29,577,973 | 55,073,872 | 30,481,164 | 6,663,278 | 6,697,469 |

### Hot path tail (V5)

One publisher, 2 readers, a packet every 2 µs, the first 2,000,000 packets;
ns, each percentile the median over readers of 3 runs (a later run than the
other tables, with the round trip timed on the publisher's counter).

| format | bytes/packet | round trip p50 | p90 | p99 | p99.9 | round trip p99 vs raw | e2e p50 | p99 | e2e p99 vs raw | negative | read p50 | read p99 | read p99 vs raw | publisher waits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| raw | 86.9 | 782 | 1115 | 15415 | 968793 | 1.000x | 494 | 12577 | 1.000x | 0.0% | 166 | 425 | 1.000x | 77,095 |
| fixed | 86.9 | 903 | 1129 | 30720 | 1025780 | 1.993x | 650 | 25934 | 2.062x | 0.0% | 169 | 458 | 1.077x | 283,011 |
| sbe | 84.1 | 832 | 1189 | 63666 | 2692674 | 4.130x | 512 | 62330 | 4.956x | 0.0% | 171 | 501 | 1.178x | 679,197 |
| xo_view | 142.9 | 1012 | 1304 | 19367 | 1894845 | 1.256x | 690 | 17586 | 1.398x | 0.0% | 184 | 416 | 0.979x | 469,836 |

### Reading the P1 results

**V1b.** The pool's layout in one XBuffer costs 300 to 309 instructions per
update, 1.14x to 1.18x the hand-written pool, and is not slower in time (38
to 47 ns against 49): within the plan's line (at most 1.2x the pool) in
every form. The index is reserved up front and never grows in the window,
so the 7.4 ms stall of the pool's (and `xo_pool_ext`'s) index doubling is
gone (largest single update 0.7 to 2.2 ms). No form gets ready within 10%
of `xo_compact`: ready time follows the snapshot's bytes, and the pool
layout is 16.0 MB before any index (order records carry their queue links,
40 bytes against 32) against 13.5 MB for the nested state, which needs no
order index because the normalized feed carries each order's price and
side. The best form, the slot-only index of 2^19 entries, is 18.4 MB and
gets ready in 1.35x the time of `xo_compact` (1.36x the instructions).
Against the index kept outside the buffer, the index inside wins clearly:
every joiner must rebuild an outside index (15 ms cold, 4.4 ms warm), so
`xo_pool_ext` is ready in 23.1 ms cold and 6.4 ms warm against 8.7 and
1.3 ms, and after a takeover the inside index is usable at once (0.01 ms
against 18 to 29 ms). The slot-only form also keeps the late join ahead of
every rival (cold join 16.9 ms against 19.5 ms for SBE; warm p50 2.6 ms
against 3.3 ms for zpp_bits) and costs 6 to 9 instructions per update more
than key and slot (a probe reads the pool record to compare the key) for
an index a third the size.

**V2.** Sending what changed takes half the bytes of the event stream at
1 ms (0.65 MB/s against 1.28 MB/s) and 0.38x at 10 ms, but the event stream
compresses better: after zstd the delta is 1.2x the events at 1 ms and
even at 10 ms. The replica applies a delta for less than it would spend
applying the period's updates itself (p99 12 against 26 µs at 1 ms, 63
against 150 µs at 10 ms). The primary pays 26 µs at p50 and 94 µs at p99
to encode a 1 ms delta (s19), about 2.6% of a core, and the cost grows with
the buffer's size (24, 26 and 31 µs for 16, 18 and 30 MB) though the deltas
are the same size. The buffer's touch log lists up to 25 runs per delta; a
1 ms period of this feed touches more, and the delta then comes from
per-block stamps found by a pass over the whole buffer (from the code). A
probe on the first 3 M updates shows the cliff: with 0.1 ms periods (7
updates each on average) a delta encodes in 0.5 µs at p50, with 1 ms (48)
in 24 µs. The
baseline without a copy suffers more from the same overflow: its deltas
carry whole stamped blocks, 28.6 MB/s at 1 ms (44x), and encode in 215 µs.
A delta that carries the digest costs 8 to 10 ms (a pass over the payload
on each side), a 10 ms pause each second at one digest per 1,000 periods
of 1 ms. Takeover: `clone()` takes 19 to 28 ms, the new primary's digest
equals the old primary's last in every run, and the key delta to a new
replica (8.4 to 11.5 MB) encodes in 36 to 66 ms and applies in 13 to 29 ms.

**V3.** Compact checkpoints beat whole images on both axes: 0.64x the disk
for the nested state and faster jumps at every N (load 1.6 to 2.7 ms
against 4.1 to 4.8 ms). A jump costs about 4 ms to read and load plus the
replay, about 1 ms per second of feed; with the nested state, a checkpoint
every 10 s costs 773 MB for the ten minutes (147 MB after zstd) for jumps of
8.2 ms at p50 and 19 ms at most, every 60 s 123 MB and 28 / 49 ms. The pool
layout's checkpoints are 1.37x the nested state's (s19) and its jumps 1.2x
to 1.6x longer. The default emission writes the whole image for the nested
state (20.07 MB against 12.96 MB compact) but close to the compact size for
the pool layout (18.75 MB against 17.78 MB): only the spare capacity of
nested containers escapes the automatic rule.

**V5.** This VM cannot judge the 5% line: the end-to-end p99 of one format
varies from 1.4 µs to 388 µs between runs (a reader that loses its CPU for
a moment lets up to 1,024 packets queue behind it), and the median p99
puts the fixed message at 2.1x the raw struct here (4.1x in an earlier run)
although both write and read the same bytes the same way. The medians and
the read side, which excludes queueing, are steadier: round trip p50 782 ns
(raw), 903 ns (fixed), 832 ns (SBE), 1,012 ns (the general XBuffer path);
read p99 425, 458, 501 and 416 ns. The line is for bare metal; the Apple
run is reported apart.

## 2026-12-03, trading plan P1, Apple M4 (16 GB, macOS 27.2.1), P2996 d77eff1 -O2 libc++

The same code and window (the window cut here with libc++ has the cloud's
hash); 5 runs per case (joins: 101 repetitions), not pinned; the replica and
ring tables from a second pass (the ring with the round trip). Record only.
The M4 counter steps by 41.7 ns.

### Order index in the buffer (V1b)

| form | snapshot bytes | ready cold ms | vs | ready warm p50 ms | vs | ready warm p99 ms | vs | of which rebuild warm p50 ms | state ns/update | vs pool |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| xo_compact | 13460960 | 0.94 | 1.00x | 0.27 | 1.00x | 0.33 | 1.00x |  |  |  |
| xo_pool_kv20 | 30177248 | 2.15 | 2.28x | 0.63 | 2.36x | 0.74 | 2.23x |  | 17.8 | 0.99x |
| xo_pool_kv19 | 23099360 | 1.59 | 1.68x | 0.47 | 1.77x | 0.68 | 2.03x |  | 19.4 | 1.07x |
| xo_pool_s20 | 20740048 | 1.46 | 1.55x | 0.42 | 1.57x | 0.51 | 1.54x |  | 18.0 | 1.00x |
| xo_pool_s19 | 18380752 | 1.32 | 1.40x | 0.37 | 1.37x | 0.47 | 1.42x |  | 19.6 | 1.09x |
| xo_pool_ext | 16021416 | 6.03 | 6.40x | 1.82 | 6.80x | 2.32 | 6.95x | 1.48 | 18.1 | 1.00x |
| pool | 14237328 | 5.42 | 5.76x | 1.80 | 6.73x | 2.11 | 6.33x | 1.48 | 18.1 | 1.00x |

### Replica (V2)

| form | period ms | deltas | delta B/s | zstd | peak B/s | event B/s | zstd | peak B/s | encode p50 µs | p99 | p99.9 | replica apply p50 µs | p99 | event apply p50 µs | p99 | primary ns/update | digest delta encode p50 µs | digests equal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| xo_pool_kv20 | 1 | 596738 | 674,215 | 555,899 | 27,112,184 | 1,275,787 | 443,752 | 24,569,856 | 19.4 | 38.2 | 63.2 | 0.5 | 5.9 | 0.5 | 7.4 | 47.2 | 2142.6 | yes |
| xo_pool_kv20 | 10 | 60000 | 507,893 | 377,051 | 21,371,904 | 1,275,787 | 369,296 | 24,569,856 | 32.8 | 116.6 | 201.5 | 3.8 | 31.5 | 3.6 | 58.5 | 44.3 | 2333.7 | yes |
| xo_pool_s19 | 1 | 596738 | 652,082 | 536,061 | 26,909,907 | 1,275,787 | 443,752 | 24,569,856 | 16.0 | 30.5 | 51.6 | 0.5 | 5.5 | 0.4 | 7.6 | 44.8 | 1753.5 | yes |
| xo_pool_s19 | 10 | 60000 | 487,139 | 359,896 | 21,104,597 | 1,275,787 | 369,296 | 24,569,856 | 27.2 | 89.2 | 154.8 | 3.7 | 29.2 | 3.6 | 52.8 | 41.7 | 1921.4 | yes |
| xo_pool_ext | 1 | 596738 | 616,565 | 506,072 | 26,665,571 | 1,275,787 | 443,752 | 24,569,856 | 15.1 | 27.0 | 43.4 | 0.5 | 5.2 | 0.4 | 7.0 | 45.8 | 1663.3 | yes |
| xo_pool_ext | 10 | 60000 | 459,099 | 337,849 | 20,811,613 | 1,275,787 | 369,296 | 24,569,856 | 24.7 | 72.8 | 126.6 | 3.4 | 26.4 | 3.5 | 54.2 | 42.0 | 1758.1 | yes |
| xo_pool_s19 (touches) | 1 | 596738 | 28,589,593 | 6,723,587 | 135,995,840 | 1,275,787 | 443,752 | 24,569,856 | 165.5 | 186.0 | 199.0 | 0.5 | 5.5 | 0.5 | 8.2 | 53.6 | 1972.8 | yes |
| xo_pool_s19 (touches) | 10 | 60000 | 19,976,977 | 4,738,329 | 96,362,594 | 1,275,787 | 369,296 | 24,569,856 | 179.2 | 204.3 | 235.6 | 4.0 | 21.6 | 4.2 | 59.6 | 50.2 | 2147.8 | yes |

| form | period ms | key delta bytes | zstd | encode | apply | clone | indexes after clone | new key delta bytes | encode | apply | new primary = old primary |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| xo_pool_kv20 | 1 | 976,466 | 501,698 | 4.83 | 1.36 | 3.12 | 0.00 | 11,528,328 | 9.87 | 5.59 | yes |
| xo_pool_kv20 | 10 | 976,466 | 501,698 | 4.71 | 1.34 | 3.16 | 0.00 | 11,528,347 | 10.03 | 5.47 | yes |
| xo_pool_s19 | 1 | 884,935 | 431,106 | 3.27 | 0.73 | 2.62 | 0.00 | 9,431,150 | 7.07 | 3.41 | yes |
| xo_pool_s19 | 10 | 884,935 | 431,106 | 3.57 | 0.71 | 2.63 | 0.00 | 9,431,157 | 7.56 | 3.54 | yes |
| xo_pool_ext | 1 | 795,248 | 363,304 | 3.08 | 0.51 | 2.44 | 4.84 | 8,350,992 | 6.28 | 2.80 | yes |
| xo_pool_ext | 10 | 795,248 | 363,303 | 3.06 | 0.51 | 2.49 | 4.89 | 8,350,992 | 5.74 | 2.79 | yes |
| xo_pool_s19 (touches) | 1 | 884,935 | 431,106 | 1.90 | 0.71 | 2.60 | 0.00 | 9,431,150 | 4.10 | 3.79 | yes |
| xo_pool_s19 (touches) | 10 | 884,935 | 431,106 | 1.84 | 0.74 | 2.69 | 0.00 | 9,431,157 | 5.56 | 3.52 | yes |

### Replay checkpoints (V3)

| form | kind | N s | checkpoints | disk MB | zstd MB | jump p50 ms | jump max ms | read p50 | load p50 | replay p50 | save p50 ms | jump digests equal |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| xo | compact | 1 | 600 | 7,777 | 1,485 | 1.55 | 6.17 | 0.89 | 0.38 | 0.29 | 1.27 | yes |
| xo | compact | 5 | 120 | 1,550 | 296 | 2.50 | 8.91 | 0.83 | 0.35 | 1.16 | 1.27 | yes |
| xo | compact | 10 | 60 | 773 | 147 | 3.09 | 14.12 | 0.81 | 0.35 | 2.49 | 1.27 | yes |
| xo | compact | 30 | 20 | 255 | 48 | 9.92 | 27.17 | 0.92 | 0.37 | 8.59 | 1.27 | yes |
| xo | compact | 60 | 10 | 123 | 23 | 13.78 | 28.00 | 0.80 | 0.35 | 13.16 | 1.27 | yes |
| xo | compact | 600 | 1 | 2 | 0 | 190.64 | 324.66 | 0.18 | 0.04 | 190.39 | 1.27 | yes |
| xo_pool_s19 | compact | 1 | 600 | 10,669 | 2,851 | 1.65 | 5.11 | 1.07 | 0.34 | 0.32 | 0.44 | yes |
| xo_pool_s19 | compact | 5 | 120 | 2,128 | 568 | 2.59 | 7.40 | 1.08 | 0.33 | 1.29 | 0.44 | yes |
| xo_pool_s19 | compact | 10 | 60 | 1,061 | 283 | 3.42 | 11.33 | 1.08 | 0.33 | 2.14 | 0.44 | yes |
| xo_pool_s19 | compact | 30 | 20 | 350 | 93 | 9.98 | 22.95 | 1.09 | 0.33 | 8.63 | 0.44 | yes |
| xo_pool_s19 | compact | 60 | 10 | 170 | 45 | 13.05 | 22.89 | 1.03 | 0.33 | 12.07 | 0.44 | yes |
| xo_pool_s19 | compact | 600 | 1 | 5 | 0 | 181.03 | 307.21 | 0.31 | 0.07 | 180.62 | 0.44 | yes |

| form | mean compact bytes | mean image bytes | mean default-emission bytes | compact zstd | image zstd |
|---|---:|---:|---:|---:|---:|
| xo | 12,961,051 | 20,076,536 | 20,074,990 | 2,474,616 | 2,902,455 |
| xo_pool_s19 | 17,781,477 | 44,588,104 | 18,752,389 | 4,750,886 | 4,784,960 |
| xo_pool_kv20 | 29,577,973 | 55,073,872 | 30,481,164 | 6,645,217 | 6,681,817 |

### Hot path tail (V5)

Every one-way sample read below zero here (the readers' counter behind the
publisher's), so the round trip on the publisher's counter is the measure.

| format | bytes/packet | round trip p50 | p90 | p99 | p99.9 | round trip p99 vs raw | e2e p50 | p99 | e2e p99 vs raw | negative | read p50 | read p99 | read p99 vs raw | publisher waits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| raw | 86.9 | 208 | 209 | 333 | 750 | 1.000x | 0 | 0 |  | 100.0% | 0 | 83 | 1.000x | 0 |
| fixed | 86.9 | 188 | 226 | 333 | 750 | 1.000x | 0 | 0 |  | 100.0% | 0 | 83 | 1.000x | 0 |
| sbe | 84.1 | 208 | 209 | 334 | 791 | 1.003x | 0 | 0 |  | 100.0% | 0 | 83 | 1.000x | 0 |
| xo_view | 142.9 | 208 | 250 | 333 | 792 | 1.000x | 0 | 0 |  | 100.0% | 42 | 83 | 1.000x | 0 |

### Reading the Apple P1 results

**V1b.** As in the cloud, no form gets ready within 10% of `xo_compact`
(s19: 1.40x cold, 1.37x warm p50, 1.42x warm p99), and the index inside
beats the index outside by 4.6x to 4.9x (`xo_pool_ext` rebuilds it in
4.9 ms cold, 1.5 ms warm). Every form updates the state within 1.09x of the
pool (17.8 to 19.6 ns against 18.1), and with the index reserved the
largest single update drops from 2.3 ms (pool and `xo_pool_ext`: the index
doubles) to about 100 us. Counting the snapshot too, s19 is faster than
`xo_compact` from snapshot to ready (cold 2.62 against 2.69 ms, warm p50
0.70 against 1.13 ms, p99 0.84 against 1.44 ms; the pool layout compacts
without nested containers to squeeze) and than every rival (SBE 4.65 ms
cold, zpp_bits 1.34 ms warm).

**V2.** The primary encodes a 1 ms delta in 16 us at p50 and 31 us at p99
(s19), 1.4% of a core; the replica applies it in 0.5 / 5.5 us against 0.4 /
7.6 us for applying the period's updates. The baseline without a copy
encodes in 166 us (the touch log overflows, as in the cloud). A delta with
the digest takes 1.8 ms. The takeover clones in 2.6 ms and the new
primary's digest equals the old one's.

**V3.** Jumps with the nested state's compact checkpoints: 1.6 ms at p50
every second, 3.1 ms every 10 s, 13.8 ms every 60 s; a compact save takes
1.27 ms (nested) and 0.44 ms (s19).

**V5.** The round trip's p99 is 333 ns for the raw struct, the fixed
message and the general XBuffer path, and 334 ns for SBE: within one step
of the counter of each other, so within the plan's 5% line (record only;
bare metal judges).

## 2026-12-03, 2.0.0, cloud x86_64 (4 vCPU Xeon 2.1 GHz), P2996 d77eff1 -O2 libc++, valgrind 3.22

Library v2.0.0 (46cc35f); the bench uses the public interface: `XBuffer<T>`,
`edit` / `read` scopes, `XReceiver<L>::reload` and `view`. Whole window;
times are medians of 3 runs pinned to one CPU (joins: 21 repetitions per
run). All digests equal the 2026-11-04 run (state and join 0302b7ed8d030a96,
hot a3a5dbca36fbe79c).

### State service (claim C)

| model | Ir/update | Ir vs pool | ns/update | snapshot bytes |
|---|---:|---:|---:|---:|
| pool | 263.0 | 1.00x | 50.5 | 14352112 |
| std | 319.3 | 1.21x | 39.9 |  |
| xo | 353.2 | 1.34x | 39.7 | 21223896 |
| cista | 636.0 | 2.42x | 66.1 | 12756888 |

Latency of one update (`--lat`), ns, median over 3 runs; each sample
includes a fenced pair of TSC reads (22.9 ns when empty):

| model | mean | p50 | p90 | p99 | p99.9 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|---:|
| pool | 91.7 | 38.1 | 222.9 | 590.5 | 1652.4 | 16334.8 | 8599125.1 |
| std | 76.0 | 38.1 | 112.4 | 573.3 | 2832.4 | 18285.3 | 2896750.9 |
| xo | 71.6 | 38.1 | 111.4 | 515.2 | 1901.9 | 13896.7 | 869112.3 |
| cista | 98.2 | 38.1 | 115.2 | 1053.3 | 7374.8 | 21211.0 | 1320595.8 |

### Hot path (claim A)

| format | bytes/packet | encode Ir/packet | read Ir/packet/reader | encode ns/packet | read ns/packet/reader |
|---|---:|---:|---:|---:|---:|
| raw | 68.0 | 48.3 | 74.8 | 18.1 | 11.8 |
| fixed | 68.0 | 58.3 | 80.8 | 18.4 | 12.3 |
| sbe | 68.8 | 141.2 | 73.1 | 25.3 | 11.7 |
| xo | 124.0 | 396.8 | 353.5 | 48.1 | 31.6 |
| xo_view | 124.0 | 396.8 | 119.6 | 43.0 | 15.0 |

### Late join (claim B)

Instructions of the warm repetition (cold in parentheses where the
allocations differ); times: cold = the first repetition of each process,
warm = the other 20, join = snapshot + ready.

| format | bytes | snapshot Ir | ready Ir | cold join ms | warm join p50 ms | warm join p99 ms |
|---|---:|---:|---:|---:|---:|---:|
| xo | 20855768 | 1,800,735 (1,967,454) | 1,805,408 | 37.06 | 4.71 | 7.63 |
| xo_compact | 13460960 | 5,620,869 (6,929,110) | 1,167,397 | 16.41 | 3.37 | 8.12 |
| xo_verified | 13460960 | 5,620,869 (6,929,110) | 3,821,454 | 23.50 | 4.15 | 8.13 |
| pool | 14237328 | 1,399,874 (3,759,551) | 10,673,786 (26,762,431) | 53.32 | 9.85 | 21.33 |
| cista | 12664248 | 78,997,167 | 1,399,171 | 36.30 | 14.48 | 45.59 |
| cista_checked | 12664248 | 78,997,167 | 301,537,689 | 49.75 | 32.47 | 62.03 |
| zpp | 11511388 | 7,269,194 (9,515,850) | 4,470,557 (22,490,046) | 28.12 | 4.15 | 6.93 |
| fb | 12432224 | 41,410,559 | 7,119,675 (19,930,917) | 35.81 | 11.51 | 15.59 |
| fb_verified | 12432224 | 41,410,559 | 17,519,817 (30,331,059) | 33.76 | 14.48 | 18.12 |
| sbe | 10437974 | 13,735,262 (14,319,083) | 9,745,753 (27,818,556) | 19.32 | 6.37 | 9.30 |

The handshake table is unchanged from 2026-11-04.

### Reading the 2.0.0 results

**C.** The XBuffer state costs 353 instructions per update, 1.34x the pool
(356 and 1.36x before), and in time it is the fastest with std (39.7 ns
against the pool's 50.5): the suggested gate (at most 1.5x the pool) holds.
Per update, XBuffer's tail is no worse than the others': p99 515 ns against
590 for the pool and 573 for std, and its largest single update (0.9 ms)
is below the pool's (8.6 ms) and std's (2.9 ms). Medians at this scale sit
at the counter's floor (38 ns including the reads).

**B.** `save_verified_into` with the default emission sends the whole image
here (20.9 MB): the dead bytes of an order book are the spare capacity of its
level queues, which the automatic rule does not count, so a snapshot of such
a state should use `save_compact_into` (13.5 MB). With it, the client is
ready in 1.2 M instructions on the trusted link (`XCheck::admit`) and 3.8 M
with the full check, against 4.5 M (zpp_bits) to 10.7 M (pool) for the
rivals when they decode into a warm state, and 20-28 M when they allocate as
they decode (the 2026-11-04 figures, reproduced to the instruction). In time,
from snapshot to ready: cold, `xo_compact` 16.4 ms against 19.3 ms for SBE,
the fastest rival; warm, 3.4 ms against 4.2 ms for zpp_bits. On this VM the
cold times vary by a third between processes (`xo_verified` takes the same
snapshot as `xo_compact` and measured 13.0 ms against 8.8 ms).

**A.** The general XBuffer path per packet is now 397 instructions to write
(743 before) and 354 to read with the full check (459); a reader that uses
`XReceiver::view` reads in 120, at 15.0 ns against 11.8 ns for the raw struct.
Fixed messages remain the hot-path form (+6 instructions per read, +10 per
write).

## 2026-12-03, 2.0.0, Apple M4 (16 GB, macOS 27.2.1), P2996 d77eff1 -O2 libc++

The same program, window and digests as the cloud run of the same day; times
only (no callgrind on this machine), medians of 5 runs, not pinned (joins:
101 repetitions per run). The counter of arm64 advances in steps of 41.7 ns
here, so per-update medians read 0 and only the tail is resolved.

### State service (claim C)

| model | ns/update | vs pool | mean | p90 | p99 | p99.9 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| pool | 17.8 | 1.00x | 25.5 | 42 | 250 | 959 | 1750 | 2394264 |
| std | 20.6 | 1.16x | 27.0 | 42 | 292 | 1208 | 3209 | 21959 |
| xo | 19.9 | 1.12x | 26.2 | 42 | 292 | 1167 | 3083 | 18000 |
| cista | 42.8 | 2.40x | 49.7 | 42 | 625 | 6375 | 18943 | 39351 |

Latency columns: one update, ns, median over 5 runs of each percentile.

### Hot path (claim A)

| format | encode ns/packet | read ns/packet/reader |
|---|---:|---:|
| raw | 4.7 | 3.3 |
| fixed | 4.9 | 3.5 |
| sbe | 8.4 | 3.1 |
| xo | 16.6 | 13.9 |
| xo_view | 16.3 | 5.0 |

### Late join (claim B)

| format | bytes | cold snapshot ms | cold ready ms | cold join ms | warm join p50 ms | warm join p99 ms |
|---|---:|---:|---:|---:|---:|---:|
| xo | 20855768 | 1.49 | 1.43 | 2.93 | 0.84 | 1.27 |
| xo_compact | 13460960 | 1.83 | 0.94 | 2.78 | 1.12 | 1.49 |
| xo_verified | 13460960 | 1.80 | 1.06 | 2.86 | 1.25 | 1.63 |
| pool | 14237328 | 2.40 | 5.34 | 7.75 | 2.14 | 2.60 |
| cista | 12664248 | 5.85 | 0.82 | 6.67 | 4.22 | 4.73 |
| cista_checked | 12664248 | 5.82 | 10.20 | 16.03 | 13.75 | 14.72 |
| zpp | 11511388 | 3.25 | 1.83 | 5.08 | 1.33 | 1.73 |
| fb | 12432224 | 4.00 | 1.76 | 5.76 | 2.94 | 3.55 |
| fb_verified | 12432224 | 3.97 | 1.99 | 5.96 | 3.23 | 3.49 |
| sbe | 10437974 | 2.35 | 2.26 | 4.61 | 1.96 | 2.44 |

### Reading the Apple results

**C.** 19.9 ns per update, 1.12x the pool (17.8) and ahead of std (20.6).
The tail follows std's: p99 292 ns (pool 250), p99.99 3.1 us (pool 1.8 us);
the largest single update is 18 us against 2.4 ms for the pool (8.6 ms in
the cloud). The pool's order index rehashes once in the window, from 2^19 to
2^20 slots when the live orders pass 262,144 (update 2,666,815), moving every
key at once; that is most likely its largest update.

**B.** From snapshot to ready, cold: `xo_compact` 2.78 ms, 0.60x SBE (4.61
ms), the fastest rival; warm: 1.12 ms at the median against 1.33 ms for
zpp_bits, the fastest rival warm, and 1.49 ms at p99 against 1.73. Memory
bandwidth is high enough here that sending the whole image (`xo`, 20.9 MB)
is as fast as the compact one: 2.93 ms cold, 0.84 ms warm.

**A.** A packet costs 16.6 ns to write as an XBuffer and 13.9 ns to read with
the full check, 5.0 ns with `XReceiver::view`, against 4.7 and 3.3 ns for
the raw struct. Fixed messages remain the hot-path form.

## 2026-11-04, internal 3.x, cloud x86_64 (4 vCPU Xeon 2.8 GHz), P2996 d77eff1 -O2 libc++, valgrind 3.22


Whole window; times are medians of 3 runs pinned to one CPU. Instruction
counts with the glibc setting of `tools/perf_gate`.

### Digests

- hot: equal (a3a5dbca36fbe79c ['fixed', 'raw', 'sbe', 'xo'])
- join: equal (0302b7ed8d030a96 ['cista', 'cista_checked', 'fb', 'fb_verified', 'pool', 'sbe', 'xo', 'xo_verified', 'zpp'])
- state: equal (0302b7ed8d030a96 ['cista', 'pool', 'std', 'xo'])
- join clients end with the state service's digest: yes

### State service (claim C): apply every update of the window in place

Ir per update (callgrind); ns per update (median of 3 timed runs, noisy on a cloud VM).

| model | Ir/update | Ir vs pool | ns/update | snapshot bytes | levels | orders | longest queue |
|---|---:|---:|---:|---:|---:|---:|---:|
| pool | 263.0 | 1.00x | 65.5 | 14352112 | 57945 | 283285 | 2852 |
| std | 319.3 | 1.21x | 44.7 |  | 57945 | 283285 | 2852 |
| xo | 356.3 | 1.36x | 51.0 | 13559928 | 57945 | 283285 | 2852 |
| cista | 636.0 | 2.42x | 80.6 | 12756888 | 57945 | 283285 | 2852 |

### Hot path (claim A): publish each packet into a ring slot, 4 readers read every field

| format | bytes/packet | encode Ir/packet | read Ir/packet/reader | encode ns/packet | read ns/packet/reader |
|---|---:|---:|---:|---:|---:|
| raw | 68.0 | 48.3 | 74.8 | 17.9 | 13.4 |
| fixed | 68.0 | 58.3 | 80.8 | 16.9 | 14.2 |
| sbe | 68.8 | 141.2 | 73.1 | 33.5 | 15.0 |
| xo | 124.0 | 742.7 | 459.4 | 99.9 | 50.9 |

### Late join (claim B): snapshot at the middle of the window, client applies the rest

| format | bytes | snapshot Ir | ready Ir | rest Ir/update | snapshot ms | ready ms | rest ns/update |
|---|---:|---:|---:|---:|---:|---:|---:|
| xo | 20855336 | 1,799,853 | 1,806,844 | 164.4 | 14.01 | 13.52 | 34.6 |
| xo_verified | 13460960 | 7,098,104 | 4,374,091 | 164.6 | 9.63 | 7.76 | 37.9 |
| pool | 14237328 | 3,759,520 | 26,765,866 | 115.5 | 19.42 | 27.02 | 51.4 |
| cista | 12664248 | 79,007,712 | 1,399,804 | 279.9 | 27.96 | 6.90 | 47.0 |
| cista_checked | 12664248 | 79,007,712 | 301,538,322 | 279.9 | 28.75 | 27.93 | 44.5 |
| zpp | 11511388 | 9,514,982 | 22,493,137 | 146.8 | 22.08 | 8.39 | 38.7 |
| fb | 12432224 | 41,424,688 | 19,931,930 | 146.8 | 22.31 | 10.45 | 37.0 |
| fb_verified | 12432224 | 41,424,688 | 30,332,072 | 146.8 | 21.47 | 11.19 | 36.7 |
| sbe | 10437974 | 14,319,145 | 27,819,822 | 146.8 | 10.22 | 8.92 | 32.2 |

### Handshake (claim A): a strategy from another build connects

The feed sends order id 1001.

| strategy | verdict | same batch tag | view_fixed_batch | a raw cast reads order id | hello bytes |
|---|---|---|---|---:|---:|
| same | same | True | ok | 1001 | 120 |
| swapped | reject_names | True | ok | 34200000000123 | 128 |
| widened | reject_unknown | False | wrong_tag | 1001 | 128 |


### Reading the results

**C, the state service.** XBuffer keeps the books and the table in its sending
format at 1.36x the pool's instructions and 1.12x the std model's; in time it is
between them (51.0 ns per update against 44.7 for std and 65.5 for the pool,
whose order-id hash misses the cache). The suggested gate (at most 1.5x the
pool) holds in both. Most of every model's cost is common: finding the price
level by scanning from the best price and the order in its queue. cista pays
2.4x for inserting into its vectors (a rotate of offset-pointer elements).

**B, the late join.** In instructions XBuffer needs no encoding: on the trusted
link 1.8 M to take the snapshot and 1.8 M to be ready, against 9.5 M + 22.5 M
for zpp_bits, 14 M + 28 M for SBE and 41 M + 20 M for FlatBuffers (decode into
a writable state included); verified, 7.1 M + 4.4 M. The pool takes 3.8 M but
needs 26.8 M to rebuild its order index; cista needs 79 M to serialize, and
302 M when it checks what it receives. In time on this VM it is not an order of
magnitude: XBuffer verified, cista, zpp_bits, FlatBuffers and SBE all get ready
in 7-11 ms, because the receiver's first touch of fresh memory (about 2 us per
4 KiB page) costs more than the work, so the bytes touched decide. The trusted
XBuffer path sends the raw segment, 20.9 MB with capacity slack and holes,
against 13.5 MB for the compact verified wire, and takes 13.5 ms to be ready,
almost twice the verified path's 7.8 ms. A trusted load of the compact wire into
memory the client has already touched (as HFT processes pre-fault) would keep
the instruction advantage in time; that needs library work. After joining, the
client applies updates at the same cost as the server (164 Ir per update in the
second half, std 147).

**A, the hot path.** Real packets are small (1.25 updates), so per-packet
constants count: the fixed message reads with 6 more instructions per packet
than a raw struct with a length check (+8%) and writes with 10 more (+21%),
for its tag and size checks; in time +0.8 ns per read here (+1.9 ns in an
earlier run: noise of the same size). SBE without
bounds checks reads like the raw struct and writes at 2.9x. The per-packet
XUntypedBuffer (`xo`, before fixed messages) costs 6-15x. Whether the fixed message
stays within 5% of the raw struct at P99 needs the Mac.

**A, the handshake.** A strategy whose `Order` declares `ts` before `order_id`
has the same layout, so the same wire fingerprint and batch tag: the fixed
batch view accepts its packets and a raw cast reads the timestamp
34200000000123 as the order id. The handshake rejects it before the first
packet (`reject_names`). A changed layout is caught both by the batch tag and
by the handshake (`reject_unknown`). The hello is 120-128 bytes once per
connection.

**D, one set of types.** `model.hpp` declares the records once; the hot path
sends `Update` as it is, the book stores its `Order` as it arrived and the
snapshot is the state's bytes, with no schema file and no conversion code.
The others need: FlatBuffers and SBE a schema file each (52 and 82 lines),
generated code and hand-written conversion both ways (about 80 and 95
lines); cista a parallel model on its own containers; the pool its own
structures, snapshot and restore code (`pool.hpp`, 260 lines) and no check of
what it receives.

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
    only past 7/8 full; `xo_pool_ext` keeps the index outside the buffer and
    rebuilds it after a join, as the hand-written pool does.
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
| `run.sh` | build everything and run every case (`--time`, `--lat`, `--ir`, `--replica`, `--ckpt`, `--ring`) |
| `tools/itch_extract.cpp`, `tools/summarize.py` | the window cutter; the tables and the digest check |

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
  replica). Pool forms `kv20`, `s19`, `ext`.
- `--ckpt` (V3, `case_ckpt.hpp`): a checkpoint every second of feed time
  (compact or the whole image), and jumps to random moments: read the
  latest checkpoint at or before it every N seconds, reload, replay.
- `--ring` (V5, `case_ring.hpp`): one publisher and two reader processes on
  a ring in shared memory, a packet every 2 us; each packet is timed from
  the publisher's counter before encoding to the reader's after its last
  field.

Byte counts after zstd level 3 (never timed) need zstd (`ZSTD_ROOT`).

Needs the P2996 toolchain, cista v0.16, zpp_bits v4.7.6, FlatBuffers
v25.12.19 (headers and `flatc`) and SBE 1.41.0 (`sbe-all` jar, Java); paths
are environment variables (see `run.sh`). Without `flatc` or Java the codec
code already in `OUT/gen` is used. The tables below are its `summary.md`.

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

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

Byte counts after zstd level 3 (never timed) need zstd (`ZSTD_ROOT`).

Needs the P2996 toolchain, cista v0.16, zpp_bits v4.7.6, FlatBuffers
v25.12.19 (headers and `flatc`) and SBE 1.41.0 (`sbe-all` jar, Java); paths
are environment variables (see `run.sh`). Without `flatc` or Java the codec
code already in `OUT/gen` is used. The tables below are its `summary.md`.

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
ns, each percentile the median over readers of 3 runs.

| format | bytes/packet | e2e p50 | p90 | p99 | p99.9 | max | e2e p99 vs raw | read p50 | read p99 | read p99 vs raw | publisher waits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| raw | 86.9 | 507 | 791 | 5426 | 1339215 | 5124442 | 1.000x | 157 | 413 | 1.000x | 309,807 |
| fixed | 86.9 | 515 | 754 | 22149 | 1218116 | 4163252 | 4.082x | 133 | 385 | 0.932x | 243,254 |
| sbe | 84.1 | 469 | 765 | 31165 | 1802242 | 4482259 | 5.744x | 156 | 452 | 1.094x | 529,035 |
| xo_view | 142.9 | 635 | 849 | 6316 | 1894847 | 3385988 | 1.164x | 168 | 423 | 1.022x | 812,206 |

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
puts the fixed message at 4.1x the raw struct although both write and read
the same bytes the same way. The medians and the read side, which excludes
queueing, are stable: end-to-end p50 507 ns (raw), 515 ns (fixed), 469 ns
(SBE), 635 ns (the general XBuffer path); read p99 413, 385, 452 and
423 ns. The line is for bare metal; the Apple run is reported apart.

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

# touched_only delta encode cost against buffer size (record only)

`touch_scan_bench.cpp` measures what a `touched_only` delta
([DELTA_SYNC.md](../../docs/DELTA_SYNC.md), "Touched changes only") costs the
sender as the buffer grows and as the touches per period grow. A buffer holds
a pool of 32-byte records (16, 18 or 30 MiB); every period sets one field of
7, 48 or 480 records picked at random (`touch_set`) and writes one
`touched_only` delta to a copy baseline (or a touches baseline,
`XDeltaRecord::touches`), alone or with a second baseline that takes a delta
every third period. The delta and the period's edit (its sets and touches)
are timed, or counted under callgrind; every delta is applied to a replica
(`--verify`) and every delta's bytes are hashed, so that a change of the
touch log's search can be checked against the frames written before it.

    bench/delta/run.sh [--out DIR] [--periods N] [--ir]

Up to 25 runs per period, the touch log lists the touches and a delta reads
the list (7 touches). Past that it stamps 64-byte blocks, and the delta
finds the blocks stamped since the baseline's last one. Before 2026-12-03 the
search went through one stamp per 1 KiB of the whole buffer, so its cost grew
with the buffer, not with the touches; the trading replica (bench/hft, V2)
paid 24 / 26 / 31 us per 1 ms delta for 16 / 18 / 30 MB buffers on the cloud
VM. Now the log keeps levels above the stamps (per 1 KiB, 64 KiB and 4 MiB:
the latest stamp and which parts carry it) and the delta follows their bits
down to the touched blocks; and the baseline's line of each touch is fetched
into cache past the list too, as it was within it.

## 2026-12-03, cloud x86_64 (Xeon 2.3 GHz VM), P2996 d77eff1, -O2, libc++

Before: main 8f9eac62. Levels: the touch log's levels. + prefetch: also the
fetch of the baseline's line past the list. Every run of every column wrote
the same delta bytes (same hash) and its replica ended equal to the source.

Instructions per period (callgrind, 300 periods after 200 of warm-up):

| baseline | second | MiB | touches | encode before | levels | + prefetch | edit before | levels | + prefetch |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| copy | - | 16 | 7 | 4,009 | 4,009 | 4,009 | 1,500 | 1,500 | 1,500 |
| copy | - | 16 | 48 | 202,985 | 22,502 | 22,502 | 13,225 | 13,859 | 13,974 |
| copy | - | 16 | 480 | 394,274 | 203,517 | 203,517 | 119,497 | 123,228 | 125,503 |
| copy | - | 18 | 7 | 4,008 | 4,008 | 4,008 | 1,500 | 1,500 | 1,500 |
| copy | - | 18 | 48 | 225,546 | 22,557 | 22,557 | 13,225 | 13,864 | 13,979 |
| copy | - | 18 | 480 | 417,036 | 204,231 | 204,231 | 119,497 | 123,421 | 125,696 |
| copy | - | 30 | 7 | 4,022 | 4,022 | 4,022 | 1,500 | 1,500 | 1,500 |
| copy | - | 30 | 48 | 360,772 | 22,746 | 22,746 | 13,225 | 13,875 | 13,990 |
| copy | - | 30 | 480 | 553,044 | 207,137 | 207,137 | 119,497 | 124,228 | 126,503 |
| copy | every 3rd | 16 | 7 | 64,205 | 8,709 | 8,709 | 2,109 | 2,216 | 2,216 |
| copy | every 3rd | 16 | 48 | 202,982 | 41,036 | 41,036 | 15,123 | 15,482 | 15,551 |
| copy | every 3rd | 16 | 480 | 394,272 | 291,699 | 291,699 | 121,395 | 124,851 | 126,216 |
| copy | every 3rd | 18 | 7 | 71,704 | 8,815 | 8,815 | 2,109 | 2,217 | 2,217 |
| copy | every 3rd | 18 | 48 | 225,543 | 41,476 | 41,476 | 15,123 | 15,487 | 15,556 |
| copy | every 3rd | 18 | 480 | 417,033 | 298,573 | 298,573 | 121,395 | 125,044 | 126,409 |
| copy | every 3rd | 30 | 7 | 116,803 | 9,325 | 9,325 | 2,108 | 2,214 | 2,214 |
| copy | every 3rd | 30 | 48 | 360,770 | 43,418 | 43,418 | 15,123 | 15,498 | 15,567 |
| copy | every 3rd | 30 | 480 | 553,042 | 327,652 | 327,652 | 121,395 | 125,851 | 127,216 |
| touches | - | 16 | 7 | 1,205 | 1,205 | 1,205 | 1,302 | 1,302 | 1,302 |
| touches | - | 16 | 48 | 2,105,970 | 12,289 | 12,289 | 12,603 | 13,237 | 13,306 |
| touches | - | 16 | 480 | 2,175,664 | 102,515 | 102,515 | 118,875 | 122,606 | 123,971 |
| touches | - | 18 | 7 | 1,203 | 1,203 | 1,203 | 1,302 | 1,302 | 1,302 |
| touches | - | 18 | 48 | 2,368,178 | 12,337 | 12,337 | 12,603 | 13,242 | 13,311 |
| touches | - | 18 | 480 | 2,438,181 | 103,476 | 103,476 | 118,875 | 122,799 | 124,164 |
| touches | - | 30 | 7 | 1,220 | 1,220 | 1,220 | 1,302 | 1,302 | 1,302 |
| touches | - | 30 | 48 | 3,940,896 | 12,492 | 12,492 | 12,603 | 13,253 | 13,322 |
| touches | - | 30 | 480 | 4,012,515 | 107,382 | 107,382 | 118,875 | 123,606 | 124,971 |
| touches | every 3rd | 16 | 7 | 700,745 | 6,609 | 6,609 | 2,109 | 2,216 | 2,216 |
| touches | every 3rd | 16 | 48 | 2,105,960 | 29,879 | 29,879 | 15,123 | 15,482 | 15,551 |
| touches | every 3rd | 16 | 480 | 2,175,653 | 186,212 | 186,212 | 121,395 | 124,851 | 126,216 |
| touches | every 3rd | 18 | 7 | 787,994 | 6,716 | 6,716 | 2,109 | 2,217 | 2,217 |
| touches | every 3rd | 18 | 48 | 2,368,167 | 30,301 | 30,301 | 15,123 | 15,487 | 15,556 |
| touches | every 3rd | 18 | 480 | 2,438,171 | 192,978 | 192,978 | 121,395 | 125,044 | 126,409 |
| touches | every 3rd | 30 | 7 | 1,312,641 | 7,230 | 7,230 | 2,108 | 2,214 | 2,214 |
| touches | every 3rd | 30 | 48 | 3,940,885 | 32,180 | 32,180 | 15,123 | 15,498 | 15,567 |
| touches | every 3rd | 30 | 480 | 4,012,504 | 221,568 | 221,568 | 121,395 | 125,851 | 127,216 |

Wall clock, us per period (p50 / p99 for the delta, p50 for the edit; 3,000
periods, 1,500 for 480 touches; one process at a time on a shared VM, so
single runs are noisy, and the edit is dominated by the cache misses of the
random records it sets):

| baseline | second | MiB | touches | encode p50 / p99 before | levels | + prefetch | edit p50 before | levels | + prefetch |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| copy | - | 16 | 7 | 0.5 / 0.7 | 0.4 / 1.1 | 0.3 / 0.6 | 1.0 | 1.1 | 0.9 |
| copy | - | 16 | 48 | 17.2 / 38.0 | 4.4 / 8.2 | 1.6 / 2.7 | 6.4 | 6.4 | 8.0 |
| copy | - | 16 | 480 | 100.1 / 237.1 | 53.4 / 113.0 | 15.2 / 52.4 | 56.3 | 54.2 | 57.9 |
| copy | - | 18 | 7 | 0.3 / 0.6 | 0.4 / 0.7 | 0.3 / 0.6 | 1.0 | 1.2 | 0.9 |
| copy | - | 18 | 48 | 16.9 / 42.2 | 5.8 / 15.6 | 1.4 / 2.4 | 6.2 | 8.9 | 6.1 |
| copy | - | 18 | 480 | 106.2 / 200.0 | 56.7 / 114.4 | 15.4 / 60.6 | 57.7 | 56.7 | 58.8 |
| copy | - | 30 | 7 | 0.3 / 0.5 | 0.3 / 0.6 | 0.3 / 0.6 | 0.8 | 0.9 | 0.8 |
| copy | - | 30 | 48 | 22.5 / 63.1 | 5.2 / 10.2 | 2.4 / 3.6 | 5.4 | 7.6 | 7.5 |
| copy | - | 30 | 480 | 124.9 / 212.1 | 63.0 / 128.9 | 23.6 / 72.8 | 56.0 | 68.1 | 85.3 |
| copy | every 3rd | 16 | 7 | 1.3 / 11.7 | 1.3 / 2.7 | 1.3 / 3.3 | 1.0 | 1.1 | 1.4 |
| copy | every 3rd | 16 | 48 | 19.1 / 41.8 | 6.5 / 32.4 | 5.9 / 28.1 | 5.6 | 7.2 | 5.5 |
| copy | every 3rd | 16 | 480 | 118.2 / 204.1 | 59.4 / 116.1 | 67.1 / 153.8 | 53.9 | 55.0 | 63.2 |
| copy | every 3rd | 18 | 7 | 1.7 / 19.0 | 1.2 / 2.7 | 1.5 / 4.7 | 2.0 | 1.0 | 1.7 |
| copy | every 3rd | 18 | 48 | 26.0 / 91.9 | 6.8 / 32.3 | 6.5 / 31.3 | 9.2 | 6.4 | 6.2 |
| copy | every 3rd | 18 | 480 | 113.8 / 222.0 | 66.8 / 201.2 | 76.5 / 184.9 | 54.9 | 60.6 | 62.0 |
| copy | every 3rd | 30 | 7 | 1.2 / 31.0 | 1.3 / 3.1 | 1.3 / 3.1 | 0.9 | 1.1 | 1.1 |
| copy | every 3rd | 30 | 48 | 28.5 / 63.8 | 6.7 / 37.9 | 7.0 / 24.7 | 6.6 | 6.2 | 6.7 |
| copy | every 3rd | 30 | 480 | 130.1 / 254.9 | 71.5 / 234.5 | 59.2 / 127.2 | 58.8 | 62.8 | 56.1 |
| touches | - | 16 | 7 | 0.1 / 0.2 | 0.1 / 0.2 | 0.1 / 0.2 | 0.7 | 0.7 | 0.7 |
| touches | - | 16 | 48 | 68.6 / 137.4 | 0.8 / 1.3 | 0.9 / 1.3 | 5.7 | 4.5 | 5.5 |
| touches | - | 16 | 480 | 81.3 / 254.5 | 9.4 / 27.5 | 9.5 / 29.4 | 50.5 | 61.3 | 59.5 |
| touches | - | 18 | 7 | 0.1 / 0.2 | 0.1 / 0.2 | 0.1 / 0.2 | 0.7 | 0.6 | 0.7 |
| touches | - | 18 | 48 | 146.3 / 311.4 | 0.8 / 1.2 | 0.9 / 1.3 | 9.3 | 4.7 | 5.6 |
| touches | - | 18 | 480 | 99.7 / 220.8 | 12.9 / 47.5 | 12.7 / 41.5 | 59.5 | 65.5 | 77.0 |
| touches | - | 30 | 7 | 0.1 / 0.2 | 0.2 / 0.2 | 0.1 / 0.2 | 0.7 | 0.8 | 0.6 |
| touches | - | 30 | 48 | 147.2 / 333.2 | 1.1 / 1.4 | 0.9 / 2.0 | 6.2 | 7.4 | 5.2 |
| touches | - | 30 | 480 | 156.9 / 324.7 | 12.0 / 33.9 | 8.7 / 29.8 | 52.9 | 62.7 | 63.2 |
| touches | every 3rd | 16 | 7 | 0.3 / 113.8 | 0.3 / 2.7 | 0.3 / 1.9 | 1.1 | 1.6 | 1.2 |
| touches | every 3rd | 16 | 48 | 71.2 / 191.4 | 0.9 / 5.4 | 1.1 / 6.7 | 6.4 | 4.7 | 8.7 |
| touches | every 3rd | 16 | 480 | 83.6 / 144.2 | 9.7 / 57.6 | 10.1 / 73.5 | 45.2 | 53.4 | 59.9 |
| touches | every 3rd | 18 | 7 | 0.3 / 228.5 | 0.3 / 1.6 | 0.3 / 1.6 | 1.7 | 0.9 | 0.9 |
| touches | every 3rd | 18 | 48 | 81.0 / 288.9 | 0.9 / 8.7 | 0.9 / 5.9 | 6.7 | 6.2 | 5.7 |
| touches | every 3rd | 18 | 480 | 131.0 / 244.1 | 10.5 / 103.4 | 9.6 / 65.9 | 53.8 | 60.5 | 60.2 |
| touches | every 3rd | 30 | 7 | 0.3 / 206.2 | 0.3 / 1.9 | 0.3 / 2.4 | 1.0 | 1.1 | 1.5 |
| touches | every 3rd | 30 | 48 | 165.6 / 375.8 | 1.0 / 9.5 | 0.9 / 9.7 | 7.7 | 6.5 | 6.4 |
| touches | every 3rd | 30 | 480 | 183.1 / 267.1 | 11.9 / 103.7 | 12.9 / 109.3 | 59.3 | 62.8 | 64.2 |

Reading:

- Past the list, the delta's cost no longer depends on the buffer's size:
  48 touches cost 22.5K / 22.6K / 22.7K instructions at 16 / 18 / 30 MiB
  (203K / 226K / 361K before). A baseline that took a delta every period
  needs a few compares per touched kilobyte and one per 4 MiB; one that
  skipped periods (the second baseline's case) compares every 1 KiB stamp of
  each 64 KiB region touched since, still well below a pass over the buffer.
- The touches baseline gains most (48 touches: 2.1M to 3.9M instructions
  before, 12K after), since its run frame was built from a scan of every
  block's stamp.
- With the search gone, a copy baseline's delta is bound by the cache misses
  of the baseline's lines it compares; fetching them as they are touched
  takes the 48-touch delta from about 5 us to 1.4 to 2.4 us here and the
  480-touch one from about 55 us to 15 to 24 us.
- The touch pays for it: a stamped touch writes the group, region and span
  levels (only the first touch of a group, region or span in a period goes
  past the group) and fetches the baseline line: the period's edit costs
  4 to 6% more instructions at 48 and 480 touches (13,225 to 13,974;
  119,497 to 125,503); within the list (7 touches) nothing changes.

## The trading replica (bench/hft V2), same day and machine

`hft_bench --case replica` over the ITCH window of the trading plan (P1 bench
code, PR #429; window sha256 874ed8ae), the primary's `touched_only` delta
per period, two rounds, the three builds alternating. ext / s19 / kv20 are
the pool with no index in the buffer (16 MB), with a 2^19 slot index (18 MB)
and with a 2^20 key and slot index (30 MB). Every build wrote the same delta
bytes per second and the same digests (0302b7ed8d030a96).

Encode, us (p50 / p99, the two rounds):

| form | record | period | before | levels | + prefetch |
|---|---|---:|---|---|---|
| ext | copy | 1 ms | 24.3 / 84.7, 23.6 / 68.3 | 2.0 / 45.0, 1.7 / 34.5 | 1.6 / 35.6, 1.8 / 40.4 |
| s19 | copy | 1 ms | 26.3 / 98.1, 25.3 / 79.3 | 2.3 / 50.6, 2.0 / 43.8 | 1.8 / 39.8, 1.9 / 45.0 |
| kv20 | copy | 1 ms | 31.2 / 102.3, 31.3 / 101.8 | 2.2 / 47.7, 2.4 / 55.4 | 1.9 / 42.0, 2.0 / 45.2 |
| s19 | touches | 1 ms | 197.1 / 477.2, 197.3 / 501.2 | 0.9 / 18.2, 0.9 / 17.1 | 1.0 / 20.2, 0.9 / 16.7 |
| s19 | copy | 10 ms | 51.2 / 237.4, 53.3 / 284.6 | 23.2 / 185.1, 23.4 / 200.3 | 22.3 / 195.6, 19.7 / 174.3 |

- At 1 ms the three sizes now differ by what their deltas carry (616,565 /
  652,082 / 674,215 bytes per second: 9% from ext to kv20), 12 to 16% here
  at p50, where they differed by 28% before.
- The p99 is a period of many touches (the burst of a busy millisecond);
  it halves.
- The touches baseline is usable at 1 ms now (its delta is 44x the copy
  baseline's, as the P1 report found: what the replica cannot rebuild from
  a copy it gets byte by byte).

## 2026-12-03, Apple M4 (16 GB, macOS 27.2.1), P2996 d77eff1, -O2, libc++ (record only)

The same three builds on main 8f9eac62 with the P1 bench (`MAC_STEPS_L7.md`
in the project files), alternating per configuration. Every replica run
wrote the same delta bytes and digests (0302b7ed8d030a96) and every
microbenchmark column the same hash, replicas equal.

Trading replica, encode us (p50 / p99, the two rounds):

| form | record | period | before | levels | + prefetch |
|---|---|---:|---|---|---|
| ext | copy | 1 ms | 15.08 / 27.0, 15.33 / 27.4 | 0.92 / 13.5, 0.92 / 13.4 | 0.88 / 12.8, 0.88 / 12.9 |
| s19 | copy | 1 ms | 15.92 / 30.7, 16.38 / 31.1 | 1.00 / 15.0, 1.04 / 15.4 | 0.92 / 13.7, 0.96 / 14.0 |
| kv20 | copy | 1 ms | 19.75 / 38.3, 20.08 / 38.6 | 1.04 / 17.0, 1.08 / 17.0 | 0.96 / 14.2, 0.96 / 14.5 |
| s19 | touches | 1 ms | 165.71 / 186.4, 167.83 / 186.1 | 0.50 / 8.3, 0.50 / 8.3 | 0.50 / 8.2, 0.50 / 8.2 |
| s19 | copy | 10 ms | 27.42 / 91.0, 27.29 / 90.0 | 11.00 / 71.2, 11.04 / 71.4 | 10.33 / 66.0, 10.42 / 66.7 |

Microbenchmark, one baseline, encode p50 us (3000 periods; 1500 at 480
touches):

| baseline | MiB | touches | before | levels | + prefetch |
|---|---:|---:|---:|---:|---:|
| copy | 16 | 48 | 8.79 | 1.50 | 0.71 |
| copy | 18 | 48 | 8.88 | 1.50 | 0.71 |
| copy | 30 | 48 | 13.46 | 1.67 | 0.75 |
| copy | 16 | 480 | 30.79 | 17.17 | 8.58 |
| copy | 18 | 480 | 33.17 | 18.12 | 8.33 |
| copy | 30 | 480 | 45.58 | 19.96 | 8.25 |
| touches | 16 | 48 | 62.46 | 0.46 | 0.46 |
| touches | 18 | 48 | 71.25 | 0.46 | 0.46 |
| touches | 30 | 48 | 120.75 | 0.50 | 0.50 |

- The trading plan's line for the s19 replica at 1 ms (encode p50 at most
  3 us, the three sizes within 10%) holds: 0.92 / 0.96 us, and 0.88 to
  0.96 us across ext, s19 and kv20.
- As on the cloud VM, the cost now follows the touches, not the buffer: 48
  touches take 0.71 to 0.75 us at 16 to 30 MiB, 12 to 18 times less than
  before; the prefetch halves the 480-touch delta again.

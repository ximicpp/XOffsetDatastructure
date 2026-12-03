# Shared memory publication under load (record only)

`shm_stress.cpp` is the trading plan's V4 for `xbuffer_shm_publish.hpp`
([USER_GUIDE.md](../../docs/USER_GUIDE.md) section 9, "Shared memory
publication"). One writer process keeps an order book state, 280,000 orders
in a pool of 350,000 32-byte records and their `XIdIndex` (2^20 entries),
17.3 MB of compact wire, and every 10 ms changes 2,000 orders (a cancel and
an add, or a quantity) and publishes the whole state (`publish`: a
`save_compact_into` into a slot, the design's way (a)). Reader processes
read the latest publication in place under a lease (`read`) or copy it into
a buffer of their own (`copy_into`), back to back or with a pause, and check
every read: head and tail (written by the writer at both ends of the root)
agree, 16 sampled orders are where the index says, and every 16th read the
sum over the whole pool and the count of live orders match what the writer
wrote. A read that fails a check is torn; one whose head is older than the
reader's previous read is stale.

    bench/shm/run.sh [--out DIR] [--seconds S] [--short S]

`run.sh` builds the stress program and `tests/test_shm_publish.cpp` with the
P2996 toolchain (-O2, libc++), runs the test, its thread case under
ThreadSanitizer with the host compiler, then:

| run | readers | length |
|---|---|---|
| alone | none | `--short` (60 s) |
| lease4 | four lease readers, back to back | `--short` |
| paced | two lease and two copy readers, 1 ms between reads | `--short` |
| stress | two lease and two copy readers, back to back | `--seconds` (600 s) |
| writer | as stress; the writer killed 1 to 2 times a second, every other time in the middle of a write (it writes half a slot and kills itself), and a new writer takes the region over each time | `--short` |
| reader | as stress; a reader that takes a lease and keeps it is started, killed while it holds the lease, and the time until the writer's check (every 100 ms) clears its entry is measured, again and again | `--short` |

Fields (one JSON line per run): `published`, `skipped` (publications that
found every slot but the latest leased), `publish_p50_ns` / `p99` / `max`
(the writer's `publish` call), `step_p50_ns` (the writer's own edit of the
period, for scale); per reader `reads`, `torn`, `stale`, `errors` and
`first_p50_ns` / `p99` (from the read call to the first field read: for a
lease read the lease and the framing check, for a copy read the whole
copy); for the crash runs `writer_kills`, `killed_in_write`,
`latest_incomplete_after_kills` (must be 0), `reader_kills`,
`reap_mean_ms` / `reap_max_ms`, `reap_missed` (must be 0). A run fails
(exit 1) on a torn, stale or failed read or a failed crash check.

The program must be built with `-DNDEBUG`: without it the library checks
every view on a copy (`XBUFFER_FORCE_FULL_CHECK`), which makes a lease read
of this state take milliseconds.

## 2026-12-03, Apple M4 (16 GB, 4P + 6E, macOS 27.2.1), P2996 d77eff1, -O2, libc++

`MAC_STEPS_L3.md` in the project files: the L3 head `18617439` merged with
main `7045af4` (tree `f61eb284`). The library tests the chain touches
(`test_delta_touch_levels`, `test_delta_sync`, `test_id_index`,
`test_shm_publish`) passed on ARM64 with main's NEON block compare; the
thread case passed under ThreadSanitizer (Apple clang) with no warning.

Every run: no torn, stale or failed read; no publication skipped.

| run | publications | publish p50 / p99 / max | writer edit p50 | lease reads | lease first field p50 / p99 | copy reads | copy p50 / p99 |
|---|---:|---|---:|---:|---|---:|---|
| alone | 6,005 | 1.88 / 2.43 / 3.98 ms | 1.62 ms | - | - | - | - |
| lease4 | 6,003 | 0.63 / 0.81 / 2.26 ms | 0.54 ms | 4 x 1.89 M | < 1 us / 1 us | - | - |
| paced | 6,009 | 0.93 / 2.07 / 3.24 ms | 0.67 ms | 2 x 45,581 | < 1 us / 1 us | 2 x 24,067 | 1.13 / 1.91 ms |
| stress (600 s) | 60,011 | 1.35 / 1.64 / 6.67 ms | 1.04 ms | 2 x 17.7 M | < 1 us / 1 us | 2 x 957 K | 0.57 / 0.92 ms |
| writer | 205 (last writer) | 1.31 / 1.74 / 2.32 ms | 1.06 ms | 2 x 1.78 M | < 1 us / 1 us | 2 x 95 K | 0.58 / 0.92 ms |
| reader | 6,004 | 1.34 / 1.63 / 2.59 ms | 1.04 ms | 2 x 1.79 M | < 1 us / 1 us | 2 x 97 K | 0.56 / 0.89 ms |

- The clock (`CLOCK_MONOTONIC` on macOS) counts whole microseconds, so a
  lease read's way to its first field shows as 0 (p50) or 1 us (p99); the
  cloud VM below has the nanoseconds.
- The writer's time depends on where macOS runs it as much as on the
  readers: alone (asleep most of each 10 ms) its own edit takes 1.62 ms, with
  four busy lease readers 0.54 ms, which is a core and clock change, not the
  readers. Against its own edit, a publication costs 1.16x the edit alone,
  1.17x with four lease readers, 1.38x with paced copy readers and 1.30x with
  two copy readers copying back to back (each copy reads the 17.3 MB the
  writer's save writes): lease readers cost the writer nothing measurable,
  copy readers about 12 to 19% of a publication through memory bandwidth.
- Writer crashes: 72 kills, 36 in the middle of a write (each left its slot
  odd); after every kill `latest` named a complete publication, the readers
  read on with no torn or older state, and a new writer took the region
  over and went on from the latest publication.
- Reader crashes: 67 lease holders killed; the writer cleared each entry
  within 49 ms on average and 109 ms at most (its 100 ms check runs between
  publications); none missed.

CLOUD_SECTION

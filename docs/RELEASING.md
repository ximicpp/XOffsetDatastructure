# Release process

Releases and prereleases are cut from `main`. GitHub CI is currently off; release evidence comes from
running the local validation scripts in this repository. Tags are created and pushed by a repository
maintainer after validation and the release PR pass (pushing tags from automated runners is disabled).

## 1. Version numbers

- `XOFFSET_VERSION` at the repository root is the only version source: `MAJOR.MINOR.PATCH`, plus
  `-(alpha|beta|preview|rc|readiness).N` for prereleases, no leading zeros. CMake and the packaging tools fail on a
  malformed value. The `readiness.N` series identifies candidates built on this branch. Advance
  `N` when distributing a changed public header set so mixed versions can be detected.
- `xoffset_version.hpp` carries the same version as macros (`XOFFSET_VERSION_MAJOR`, `_MINOR`, `_PATCH`,
  `_PRERELEASE`, `_STRING` and the detail prerelease code: alpha 1, beta 2, preview 3, rc 4, readiness 5, stable 9,
  times 1000000 plus the number). It is checked in, not generated; CMake configure, the `meta` step of
  `tools/local_validate.sh` and `tools/prepare_release.py` (create, audit, pack-prefix) refuse a tree
  whose header disagrees with `XOFFSET_VERSION`.
- The tag is `v` plus the version, annotated, on the merge commit of the release PR. Legacy
  `v1.0.0` and `v2.0-*` tags belong to older prototype implementations. The pre-public internal V2
  iterations are tagged `internal-3.0.0` to `internal-4.3.0` (named `v3.0.0`–`v4.3.0` until 2026-11-26,
  renamed so they are not taken for releases newer than 2.0.0; the GitHub releases of
  `internal-4.2.0` and `internal-4.3.0` are marked pre-release); check
  `git ls-remote --tags origin` for collisions.
- Stable install packages support CMake `SameMajorVersion` matching in `find_package`; prereleases
  accept only unversioned discovery plus exact `STREQUAL` checks
  ([BUILD_AND_PLATFORMS.md](BUILD_AND_PLATFORMS.md)).

### 1.1 Compatibility policy

**Pre-public internal iterations (`internal-3.x` and `internal-4.x`) did not promise API or wire compatibility between
versions**: a minor release could change the wire format or rename public API (`internal-4.2.0` did both),
and both ends of a link upgraded together.

**2.0.0 previews** (`2.0.0-preview.N`; the first one was published on 2026-11-25) come before the
final 2.0.0. They are for evaluation: the public API, the wire format and the delta format may change
between previews and in the final 2.0.0, so both ends of a link use the same preview. Each preview
installs with `exact-full-version-only` matching.

**From the final 2.0.0, the first public stable release of XOffset V2 meant for adoption by outside projects**,
versions follow Semantic Versioning, with the wire format part of the contract:

- **Major** (`X.0.0`): the only releases that may make an incompatible change: a wire or delta format
  that a reader of the previous major version rejects or reads differently, a change to how existing
  wires are read, or a source-incompatible change to the public API (a removed or renamed public name,
  a changed signature, a changed default that changes results). CHANGELOG lists each one with what
  to do.
- **Minor** (`2.Y.0`): compatible additions only: new API and options, new optional behaviour,
  performance work. Within one major version, every release reads every wire and delta that any other
  release of that major version writes, older or newer, with the same meaning, so servers and clients
  on different minor or patch releases interoperate. The schemas (the user's types) must still match,
  as K6 requires.
- **Patch** (`2.Y.Z`): fixes only. A fix may reject an input that a check should always have rejected
  (a malformed wire, a security fix); it does not reject a wire a correct writer produces.
- Not covered: ABI (the library is header-only; one executable or process uses one version), names in
  `detail` namespaces, interfaces marked experimental in [USER_GUIDE.md](USER_GUIDE.md) (such as
  `XBufferPool`), performance numbers, the text of error messages and diagnostic output, and the
  minimum compiler and platform versions, which a minor release may raise.
- Stable releases (the final `2.0.0` and later) accept CMake `find_package` requests for any compatible version
  of the same major version (`SameMajorVersion`); prereleases remain `exact-full-version-only`.

## 2. Before release: Ir gates

The candidate commit C runs the GCC 16 and P2996 Ir gates against the previous release tag (the `ir`
and `p2996-ir` steps of section 3). Each compiler is judged separately on head ÷ base
([PERF_GATE.md](PERF_GATE.md) section 3):

- **Fail**: any total > 1.010 or any stage > 1.05. Fix it (find the PR, revert or fix) or escalate the
  data to a maintainer.
- **Warning**: any total > 1.003 or any stage > 1.02. Put the metrics and the function diff table in the
  release PR and the release notes.

Merges use the same cloud gates: class S and L PRs pass both Ir gates before merging, class L also
attaches a cache-sim comparison ([PERF_GATE.md](PERF_GATE.md) section 5a). The Mac only reviews after
merges and releases, report only.

## 2a. Cloud x86 columns

`tools/perf_gate/x86_columns.sh <slg_bench> <directory> 10` (GCC 16 `-O3`, M scale, native off, one
process per format per batch, 10 interleaved batches, one pinned core; `D3=1` adds the shared-delta
rows). `tools/perf_gate/x86_columns.py` pairs ratios by (batch, cycle ≥ 1) and judges the geometric
mean of xoffset_trusted ÷ rival (the upper bound is printed, not judged; the host is noisy):

- Pass ≤ 1.00; warning 1.00–1.05 (run 10 more batches, judge on 20, still a warning goes in the
  release PR); fail > 1.05 (as for the Ir gates).
- UL.send, ULF.recv and bytes are report only.

## 2b. The scorecard in one command

`tools/perf_gate/repro_scorecard.sh <ref> <directory> [batches=8] [cycles=21]` reproduces the SLG
scorecard from a tag or commit on any x86-64 Linux with docker, git, python3 and network access.

- Pinned inputs: the gcc:16 image by digest, zpp_bits v4.7.6, cista v0.16, zstd v1.5.7, lz4 v1.10.0,
  fetched by commit; the `<ref>` tree via `git archive`; `slg_bench.cpp` as one translation unit, `-O3`.
- Run: M scale, seed 20261021, `SLG_REUSE=1 SLG_CASES=demo`; per batch one native-off process per
  format, one XOffset `SLG_D3=1` process and one per rival shared encoding; interleaved, pinned to
  `CPU=` (default 2), fresh container per process. A second binary with compression runs one batch for
  zstd-3 bytes (`ZSTD=0` skips it). Compression is not timed.
- Output: `SCORECARD.md`, `scorecard.json`, `env.json` (commit, image, compiler, flags, binary hashes,
  CPU, load), `raw/`, `rawz/`, `logs/`.
- Scoring (`tools/perf_gate/scorecard.py`, today's rules): each main cell is xoffset_trusted ÷ the
  strongest rival (D cells also against the rival's shared encoding), paired by (batch, cycle ≥ 1).
  **Win < 0.95, tie 0.95–1.05, loss > 1.05.** UL.send is report only, so 19 cells count.
- About 5 minutes to build and 25 minutes for 8 batches on a 4-core container; build nothing else
  meanwhile. `BASELINE=tools/perf_gate/scorecard_v3.6.0.json` prints a baseline per cell. Single cells
  move about 10% between runs of the same code: read the class, not the third decimal.

## 2c. Re-judging borderline D3 cells

Run one formal scorecard on C (section 2b, `CPU=2`, 8 × 21, nothing else running). A D3 main cell (DP,
DC, DPTW, DCTW) with a geometric mean between **1.02 and 1.08** is layout-sensitive and is re-judged:

1. Run the whole scorecard once under each fixed layout, on the same machine:

   ```sh
   for a in 16 32 64; do
     EXTRA_CXXFLAGS=-falign-functions=$a tools/perf_gate/repro_scorecard.sh <C> <directory>/align$a
   done
   ```

2. The cell takes the **median** of the three: ≤ 1.05 tie, > 1.05 loss. All three go into the release
   record. Other cells keep the default-layout verdict.
3. A loss: do not tag; escalate the numbers to a maintainer.

## 3. Before release: local validation

```sh
tools/local_validate.sh --release --base <previous tag>
```

`--release` adds GCC 16 TSan, the map state demo end to end (`demo`: servers A and B and the current
and the schema version-1 clients over TCP, every tier in both buffer modes and the failure inputs;
[demo/mapstate](../demo/mapstate/README.md)), the whole C++20/C++23 matrix and all client columns to
the PR tier.
Every step must pass; the Ir gates are judged per section 2. Client columns reported "not run" (no
toolchain) are stated in the release PR. Paste `REPORT.md` into the release PR. Run it in parallel with
section 3.1.

### 3.1 Pre-release fuzzing (K4)

One ASan+UBSan round over every receive entry point, on C, one background job per phase (start dockerd
first for the GCC phase, see `fuzz-nightly/README.md`):

```sh
OUT="$PWD/build/release-X.Y.Z/fuzz"
tools/fuzz_prerelease.sh --out "$OUT" --phase gcc --budget hour
tools/fuzz_prerelease.sh --out "$OUT" --phase libfuzzer --budget hour
tools/fuzz_prerelease.sh --out "$OUT" --phase client --budget hour
tools/fuzz_prerelease.sh --out "$OUT" --phase verdict --budget hour
```

`--budget hour` is about 70 minutes plus builds (`release` about 4.5 hours; `quick` does not count); all phases
use the same budget. Each phase writes to a fresh attempt directory. A retry selects a new attempt for
that phase and preserves the previous reports. VERDICT is PASS only when the latest attempt of every
phase completed on the clean C with no findings. The verdict lists the attempt paths. On a finding,
`tools/fuzz_report.py` opens an issue, the fix puts the minimized input in
`tests/fuzz/regressions/<target>/`, and the round repeats on the new C. Paste `VERDICT.md` into the
release PR.

## 4. Release PR (class 0)

Title `Release X.Y.Z`, base `main`, version and docs only:

1. Set `XOFFSET_VERSION` and, in the same commit, the macros of `xoffset_version.hpp` (all six;
   `python3 tools/prepare_release.py check-closure --source-dir .` names any that disagree).
2. `CHANGELOG.md`: move `## Unreleased` under `## X.Y.Z: <theme>` with two or three sentences of scope,
   and leave an empty `## Unreleased` above it. Keep entries short.
3. Update the old version in current documents: `git grep -n '<old version>' -- 'README*.md' 'docs/*.md'`.
   Measured numbers stay until a new scorecard replaces them; `docs/validation/` is not changed.
4. Regenerate `SOURCE_MANIFEST.json` and check the packaging end to end (prepare the pinned submodules
   first, [PACKAGING.md](PACKAGING.md#fixed-inputs)):

   ```sh
   python3 tools/prepare_release.py create --source-dir . --out build/release-source
   cp build/release-source/xoffsetdatastructure-X.Y.Z.manifest.json SOURCE_MANIFEST.json
   python3 tools/prepare_release.py audit \
     --archive build/release-source/xoffsetdatastructure-X.Y.Z.tar.gz \
     --manifest build/release-source/xoffsetdatastructure-X.Y.Z.manifest.json \
     --checksums build/release-source/SHA256SUMS
   ```

5. Run `tools/local_validate.sh --steps gcc,p2996`, then one storage install:

   ```sh
   cmake -S . -B build/release-storage -DXOFFSET_STORAGE_ONLY=ON -DXOFFSET_BUILD_TESTS=OFF \
     -DCMAKE_INSTALL_PREFIX=$PWD/build/release-storage-prefix
   cmake --build build/release-storage && cmake --install build/release-storage
   python3 tools/prepare_release.py pack-prefix --prefix build/release-storage-prefix \
     --component storage --out build/release-storage-pack
   ```

Merge when sections 2 and 3 passed on C and nothing else merged into `main` after C; otherwise re-run
section 3 on the new head.

## 5. Tagging (3 commands)

`<commit>` is the release PR's merge commit; check the push with `git ls-remote` afterwards:

```sh
git fetch origin main
git tag -a vX.Y.Z <commit> -m "XOffset vX.Y.Z"
git push origin vX.Y.Z
```

Optionally draft a GitHub release from the tag with the CHANGELOG section as the body (tick
"pre-release" for prereleases).

## 6. When a verdict does not pass

Tag the last commit that passed sections 2 and 3 (branch the release PR from it), or postpone the
release. Changes that did not pass stay under `## Unreleased`.

## 7. After the release

- The tag is the baseline for the next version's "no regression" verdicts.
- Class-0 PR: move `bench/perf/ANCHOR` to the tag's commit and stale ledger entries to
  `bench/perf/ledger_archive.json` ([PERF_GATE.md](PERF_GATE.md) section 4).
- Mac stage review (head = tag, anchor = previous tag), report only, in the first free Mac slot; a
  regression gets a fix in the next patch release.
- Record the tag, commit, `REPORT.md` and the Mac review path in the release records.

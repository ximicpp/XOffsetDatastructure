#!/usr/bin/env bash
# One-command local validation of a PR in a Linux cloud container. GitHub CI is off
# for good (susu 2026-10-23), so this is the merge evidence: it validates the checked-out
# working tree (HEAD) against a base commit and writes REPORT.md for the PR description.
#
#   tools/local_validate.sh [--base REV] [--tier TIER | --steps LIST | --release] [--clients]
#                           [--work DIR] [-j N] [--columns K] [--fail-fast]
#
# Tiers (susu 2026-11-11: tiered validation; the default is pr):
#   pr       every PR that touches the library: meta gcc asan fuzz diff smoke ir p2996
#            p2996-ir asm, plus diff-c++20 and client-c++20 (one C++20 client column)
#   quick    PRs that leave the library alone (bench/, tools/, tests/, docs/): meta gcc smoke
#            p2996; refuses to run when a top-level source file, CMakeLists.txt or cmake/
#            differs from the base
#   daily    once a day on the head of main: tsan, demo, gameserver, trading, the whole C++20/C++23
#            matrix, every client column and wire-matrix (the steps the pr tier leaves out)
#   full     the default before 2026-11-11: pr plus the C++20/C++23 matrix and wire-matrix
#   release  the same as --release: every step, tsan, demo, gameserver, trading and every client column
#            included
#
# Steps, in this order (--steps LIST picks them by name; --clients adds every client column;
# LIST may also name the groups "classic" = the steps up to trading, "matrix" = the C++20/C++23
# columns and "clients" = the client columns):
#   meta      the library's own files (top-level *.hpp, *.cpp) use reflection (std::meta, ^^)
#             only in xbuffer_schema_reflect.hpp; every other walk goes through the schema
#             interface (xbuffer_schema.hpp), so the field-list builds see the same code;
#             no tracked text file has CJK characters (tools/check_no_cjk.py); no tracked
#             file or path spells the old library name outside its allowlist
#             (tools/check_old_name.py); no example names XUntypedBuffer, XBufferCore or
#             raw() (tools/check_examples_surface.py); and the
#             tracked files pass the release packaging closure (tools/prepare_release.py
#             check-closure, no submodules needed): every REQUIRED_FILES entry exists,
#             xbuffer_version.hpp agrees with XBUFFER_VERSION, every literal local include and
#             CMake input ships, every relative link of a shipped Markdown file resolves inside
#             the archive
#   gcc       GCC 16 Release: build + full CTest
#   asan      GCC 16 Debug, -fsanitize=address,undefined -fno-sanitize-recover=undefined
#             (no exclusions): build + full CTest
#   tsan      GCC 16 RelWithDebInfo, -fsanitize=thread: build + full CTest (release candidates)
#   fuzz      test_v2_fuzz 200k cases x seeds 1, 2 (Release) and 20k x seed 7 (ASan+UBSan)
#   diff      tools/validation_differential.sh base vs head, 200000 cases, seeds 1 2, and
#             tools/no_exceptions_differential.sh (head with exceptions on vs off)
#   smoke     bench/ci_smoke.sh with g++ 16 (frozen benchmark trees, formal M wire)
#   ir        tools/perf_gate with GCC 16: instruction counts of anchor/base/head
#   p2996     P2996 Clang + libc++ Release via ./build.sh: build, CTest, signature
#             export/matrix/compat; tools/sigs must not change (the old P2996 CI job)
#   p2996-ir  tools/perf_gate with P2996 Clang + libc++ (the Mac's compiler and library)
#   asm       tools/perf_gate/asm_equal.py, GCC 16 and P2996: do base and head of the three
#             benchmark programs have the same instructions per function and the same .text
#             layout (MERGE_RULES_V2 class-0 evidence)? Reuses the Ir builds; a difference is
#             reported in REPORT.md and fails the step only with --asm-strict
#   demo      the map state demo (demo/mapstate), GCC 16 Release: servers A and B and the
#             clients, then demo/mapstate/tools/run_all_tiers.sh: the self-test, the schema
#             lock check, 1 / 100 / 10000 units x 500 steps in both buffer modes with the
#             schema version-1 client (mapdemo_client_v1) beside the current one, and the
#             --evil failure inputs. The only run of the server -> client path between
#             processes over TCP (handshake, snapshots, deltas, write-backs); release and
#             daily only
#   gameserver the multi-process game server demo (demo/gameserver), GCC 16 Release (C++26
#             reflection): gs_logic, gs_logic_v1, gs_gateway, gs_bot, gs_client (with and without
#             exceptions) and the unit tests, then
#             CTest -L demo: the unit tests, the end-to-end run and tools/run_faults.sh all (the
#             scenarios in demo/gameserver/tools/faults_required.txt must pass, the others
#             report). Needs redis-server and redis-cli on the host (copied with their
#             libraries into the cache and run in the image); release and daily only
#   trading   the multi-process trading demo (demo/trading), GCC 16 Release (C++26 reflection):
#             td_gateway, td_state, td_state_v2, td_strategy, td_risk, td_replay, then CTest -L
#             demo: demo/trading/tools/run_demo.sh (a crash, a handover and a stalled primary,
#             each followed by a takeover; a rolling upgrade to version 2 of the state's schema
#             with version-1 readers; the session's end compared in every process; every
#             checkpoint replayed); release and daily only
# The C++20/C++23 build matrix (XBUFFER_CXX_STANDARD, XBUFFER_RECORD field lists), each
# column a Release build + full CTest unless named -asan:
#   gcc13-c++20          the host's GCC 13         gcc13-c++20-asan    same, Debug + ASan/UBSan
#   clang18-c++20        the host's Clang 18       clang18-c++20-asan  same, Debug + ASan/UBSan
#   gcc16-c++20          GCC 16 image, C++20       gcc16-c++23         GCC 16 image, C++23
#   gcc16-c++26d         GCC 16 image, C++26 with the field-list schema backend (M26D)
#   p2996-c++20          P2996 Clang + libc++, C++20 (no reflection)
#   diff-c++20           GCC 16: tools/validation_differential.sh, the C++26 reflection build
#                        against the C++20 field-list build of HEAD, 200000 cases, seeds 1 2,
#                        both with XBUFFER_SCRUB_POPPED/ERASED; the wires must be the same
#                        bytes and the outcomes identical
#   wire-matrix          after the columns: tools/wire_matrix.sh over the C++26 GCC 16
#                        build (the reference, built if missing), the C++26 P2996 build if
#                        present and every non-ASan column: each writes the cross-compiler
#                        corpus, each loads every other's, all corpora the same bytes
# The native client columns (tools/native_targets.sh: full CTest, the no-exceptions
# programs *_noexc among them, and the wire corpus read and diffed against the corpus the
# GCC 16 C++26 build of HEAD writes):
#   msvc-c++20, msvc-c++23  MSVC (cl, link) under wine, $XBUFFER_MSVC_ROOT (default /opt/msvc,
#                           made by tools/msvc-wine/fetch_msvc.py)
#   clang-cl-c++20          clang-cl + lld-link with the same MSVC STL and SDK, under wine
#                           (also tools/msvc-wine/case_links.py once)
#   mingw-c++20             MinGW-w64 GCC (g++-mingw-w64-x86-64-posix) under wine
#   ndk29-c++20, ndk30-c++20  Android NDK r29 / r30 ($XBUFFER_NDK_R29, $XBUFFER_NDK_R30, default
#                           /opt/android-ndk-r29, -r30), static arm64 programs under qemu-aarch64
#   client-c++20            the rule that every PR runs at least one C++20 client column: the
#                           first of msvc-c++20, clang-cl-c++20, ndk29-c++20, ndk30-c++20,
#                           mingw-c++20 that the host can run, unless one of them is selected
#                           anyway; FAILS when the host can run none (apt-get install wine
#                           g++-mingw-w64-x86-64-posix is the quickest way to one)
# The matrix columns run in parallel after the other steps, at most K at a time (--columns,
# default min(4, columns)), each with -j max(1, N/K), or -j N when there are at most two
# columns. A column whose compiler, sanitizer runtime or image is missing, or a tree
# without the C++20 build, is reported as "not run".
#
# The GCC steps run in the pinned gcc:16 image (the digest the CI used). The P2996 steps
# run on the host with the toolchain at $P2996_ROOT (default /opt/p2996-toolchain): if it
# is missing and $P2996_TARBALL exists, it is unpacked there first; without either they
# are reported as "not run", never silently dropped.
#
# Exit status: 0 when every step that ran passed, 1 otherwise. The Ir steps count as passed
# on "warn"; REPORT.md says whether the S-class condition (verdict "pass") holds.
set -uo pipefail

REPO=$(git rev-parse --show-toplevel) || exit 2
cd "$REPO"
BASE_REV=""
STEPS=""
WORK=""
JOBS=$(nproc)
FAIL_FAST=0
IMG=${XBUFFER_GCC_IMAGE:-mirror.gcr.io/library/gcc@sha256:27470de79376e1033091a1f2cbfa805a10d790dcbd980389a07c4d6dc3606240}
P2996_ROOT=${P2996_ROOT:-/opt/p2996-toolchain}
P2996_TARBALL=${P2996_TARBALL:-/mnt/project-files/toolchains/p2996-d77eff1-linux-x86_64.tar.xz}
CACHE=${XO_VALIDATE_CACHE:-$HOME/.cache/xo-validate}
SANITIZE="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
CLASSIC_STEPS="meta gcc asan tsan fuzz diff smoke ir p2996 p2996-ir asm demo gameserver trading"
ASM_STRICT=0
CLIENT_STEPS="msvc-c++20 msvc-c++23 clang-cl-c++20 mingw-c++20 ndk29-c++20 ndk30-c++20"
# client-c++20 picks the first of these the host can run.
CLIENT_CXX20_ORDER="msvc-c++20 clang-cl-c++20 ndk29-c++20 ndk30-c++20 mingw-c++20"
MATRIX_GROUP="gcc13-c++20 gcc13-c++20-asan clang18-c++20 clang18-c++20-asan gcc16-c++20 gcc16-c++23 gcc16-c++26d p2996-c++20 diff-c++20"
MATRIX_STEPS="$MATRIX_GROUP $CLIENT_STEPS wire-matrix"
ALL_STEPS="$CLASSIC_STEPS $MATRIX_STEPS client-c++20"
RELEASE_STEPS="${ALL_STEPS/ client-c++20/}"
FULL_STEPS="${RELEASE_STEPS/ tsan / }"
for c in $CLIENT_STEPS; do FULL_STEPS=${FULL_STEPS/ $c / }; done
FULL_STEPS="$FULL_STEPS client-c++20"
PR_STEPS="${CLASSIC_STEPS/ tsan / }"
PR_STEPS="${PR_STEPS% demo gameserver trading} diff-c++20 client-c++20"
QUICK_STEPS="meta gcc smoke p2996"
DAILY_STEPS="tsan demo gameserver trading $MATRIX_GROUP $CLIENT_STEPS wire-matrix"
TIER=pr
CLIENTS=0
MSVC_ROOT=${XBUFFER_MSVC_ROOT:-/opt/msvc}
NDK_R29=${XBUFFER_NDK_R29:-/opt/android-ndk-r29}
NDK_R30=${XBUFFER_NDK_R30:-/opt/android-ndk-r30}
COLUMNS=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --base) BASE_REV=$2; shift 2 ;;
        --steps) STEPS=${2//,/ }; TIER=custom; shift 2 ;;
        --release) STEPS=$RELEASE_STEPS; TIER=release; shift ;;
        --tier)
            TIER=$2
            case $2 in
                pr) STEPS=$PR_STEPS ;;
                quick) STEPS=$QUICK_STEPS ;;
                daily) STEPS=$DAILY_STEPS ;;
                full) STEPS=$FULL_STEPS ;;
                release) STEPS=$RELEASE_STEPS ;;
                *) echo "unknown tier: $2 (pr, quick, daily, full, release)" >&2; exit 2 ;;
            esac
            shift 2 ;;
        --clients) CLIENTS=1; shift ;;
        --work) WORK=$2; shift 2 ;;
        -j) JOBS=$2; shift 2 ;;
        --columns) COLUMNS=$2; shift 2 ;;
        --fail-fast) FAIL_FAST=1; shift ;;
        --asm-strict) ASM_STRICT=1; shift ;;
        -h|--help) awk 'NR == 1 { next } /^#/ { print; next } { exit }' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

HEAD_SHA=$(git rev-parse HEAD)
if [[ -z "$BASE_REV" ]]; then
    git fetch -q origin main 2>/dev/null || true
    BASE_REV=$(git merge-base HEAD origin/main) || { echo "no merge-base with origin/main; pass --base" >&2; exit 2; }
fi
BASE_SHA=$(git rev-parse "$BASE_REV^{commit}") || exit 2
WORK=${WORK:-$HOME/xo-validate-${HEAD_SHA:0:7}}
mkdir -p "$WORK/logs" "$CACHE"
WORK=$(cd "$WORK" && pwd)
STEPS=${STEPS:-$PR_STEPS}
# The quick tier is evidence only for a PR that leaves the library alone.
if [[ $TIER == quick ]]; then
    lib=$(git diff --name-only "$BASE_SHA" -- | grep -E '^[^/]+\.(hpp|h|cpp)$|^CMakeLists\.txt$|^cmake/' | paste -sd ' ')
    if [[ -n $lib ]]; then
        echo "--tier quick is for PRs that leave the library alone; changed against ${BASE_SHA:0:12}: $lib (use --tier pr)" >&2
        exit 2
    fi
fi
STEPS=" $STEPS "
STEPS=${STEPS// classic / $CLASSIC_STEPS }
STEPS=${STEPS// matrix / $MATRIX_GROUP wire-matrix }
STEPS=${STEPS// clients / $CLIENT_STEPS }
(( CLIENTS )) && STEPS="$STEPS$CLIENT_STEPS "
DIRTY=$(git status --porcelain --untracked-files=no | wc -l)
RESULTS="$WORK/results.tsv"
: > "$RESULTS"

log() { printf '[local_validate %s] %s\n' "$(date -u +%H:%M:%S)" "$*" >&2; }

# ---------------------------------------------------------------- setup

docker_up() {
    docker info >/dev/null 2>&1 && return 0
    # A daemon left over from an earlier turn of the session is often dead.
    pkill -x dockerd 2>/dev/null; pkill -x containerd 2>/dev/null; sleep 1
    rm -f /var/run/docker.pid /var/run/docker.sock
    (nohup dockerd >/tmp/dockerd.log 2>&1 &)
    for _ in $(seq 60); do docker info >/dev/null 2>&1 && return 0; sleep 1; done
    echo "dockerd did not start; see /tmp/dockerd.log" >&2
    return 1
}

need_gcc=0; need_p2996=0; want_gcc=0
for s in $STEPS; do
    case " $ALL_STEPS " in *" $s "*) ;; *) echo "unknown step: $s" >&2; exit 2 ;; esac
    # The GCC 16 matrix columns report "not run" without docker; the classic steps need it.
    # The client columns need the GCC 16 image only for the reference corpus.
    case $s in p2996*) need_p2996=1 ;; meta|gcc13-*|clang18-*) ;; gcc16-c++*|diff-c++20|wire-matrix) want_gcc=1 ;;
        msvc-*|clang-cl-*|mingw-*|ndk*|client-*) want_gcc=1 ;; asm) need_gcc=1; need_p2996=1 ;; *) need_gcc=1 ;; esac
done

log "head $HEAD_SHA (uncommitted tracked changes: $DIRTY), base $BASE_SHA, tier $TIER, work $WORK"
git submodule update --init --depth 1 external/typelayout external/boost >/dev/null 2>&1
for lib in container core config throw_exception static_assert container_hash type_traits winapi intrusive predef move assert; do
    [[ -e external/boost/libs/$lib/include ]] || git -C external/boost submodule update --init --depth 1 "libs/$lib" >/dev/null 2>&1
done
[[ -x build/cmake-tool/root/bin/cmake ]] || python3 tools/prepare_vm_cmake.py --platform linux-x86_64 --out build/cmake-tool >/dev/null
CMAKE_BIN=$REPO/build/cmake-tool/root/bin
[[ -d $CACHE/cereal/include ]] || { git clone -q https://github.com/USCiLab/cereal.git "$CACHE/cereal" && git -C "$CACHE/cereal" checkout -q ebef1e929807629befafbb2918ea1a08c7194554; }
[[ -f $CACHE/vginc/valgrind/callgrind.h ]] || { mkdir -p "$CACHE/vginc" && cp -r /usr/include/valgrind "$CACHE/vginc/"; }

GCC_OK=0
if (( need_gcc )); then
    docker_up || exit 2
    docker image inspect "$IMG" >/dev/null 2>&1 || docker pull -q "$IMG" >/dev/null || exit 2
    GCC_OK=1
elif (( want_gcc )); then
    docker_up && { docker image inspect "$IMG" >/dev/null 2>&1 || docker pull -q "$IMG" >/dev/null; } && GCC_OK=1
fi
P2996_OK=0
if (( need_p2996 )); then
    if [[ ! -x $P2996_ROOT/bin/clang++ && -f $P2996_TARBALL ]]; then
        log "unpacking $P2996_TARBALL into $(dirname "$P2996_ROOT")"
        mkdir -p "$(dirname "$P2996_ROOT")" && tar -xJf "$P2996_TARBALL" -C "$(dirname "$P2996_ROOT")"
    fi
    [[ -x $P2996_ROOT/bin/clang++ ]] && P2996_OK=1
fi

# Runs a command in the GCC 16 image with the repository, the work and the cache
# directories at their host paths.
in_gcc() {
    docker run --rm -v "$REPO:$REPO" -v "$WORK:$WORK" -v "$CACHE:$CACHE" -w "$REPO" \
        -e PATH="$CMAKE_BIN:/usr/local/bin:/usr/bin:/bin" \
        -e UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
        -e ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
        "$IMG" bash -c "$1"
}

# ---------------------------------------------------------------- steps

# Each step writes logs/<step>.log and echoes a one-line detail on its last stdout line.
ctest_line() { grep -E 'tests passed|tests failed' "$1" | tail -n 1; }

step_meta() {
    python3 - "$REPO" <<'PY' || return 1
import pathlib, re, subprocess, sys
repo = pathlib.Path(sys.argv[1])
files = subprocess.run(["git", "-C", str(repo), "ls-files", "*.hpp", "*.cpp", "*.h"],
                       capture_output=True, text=True, check=True).stdout.split()
token = re.compile(r"std::meta|\^\^")
bad = 0
for name in files:
    if "/" in name or name == "xbuffer_schema_reflect.hpp":
        continue
    text = (repo / name).read_text()
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    for n, line in enumerate(text.splitlines(), 1):
        code = re.sub(r'"(?:\\.|[^"\\])*"', '""', line.split("//", 1)[0])
        if token.search(code):
            print(f"{name}:{n}: {line.strip()}")
            bad += 1
checked = sum(1 for f in files if "/" not in f)
print(f"reflection outside the backend: {bad} lines in {checked} library files")
sys.exit(1 if bad else 0)
PY
    python3 "$REPO/tools/check_no_cjk.py" "$REPO" || return 1
    python3 "$REPO/tools/check_old_name.py" --root "$REPO" || return 1
    python3 "$REPO/tools/check_examples_surface.py" --root "$REPO" || return 1
    git -C "$REPO" ls-files -z |
        python3 "$REPO/tools/prepare_release.py" check-closure --source-dir "$REPO" --names-from - |
        python3 -c 'import json, sys
r = json.load(sys.stdin)
errors = r.get("errors", [r["reason"]] if "reason" in r else [])
for e in errors:
    print("packaging closure: " + e)
print("packaging closure: %d problems in %s tracked release files" % (len(errors), r.get("file_count", "?")))
sys.exit(0 if r.get("status") == "passed" else 1)'
}

step_gcc() {
    in_gcc "g++ --version | head -n 1 &&
        cmake -S . -B '$WORK/gcc' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ &&
        cmake --build '$WORK/gcc' --parallel $JOBS &&
        ctest --test-dir '$WORK/gcc' --output-on-failure --parallel $JOBS --timeout 900"
}

step_asan() {
    in_gcc "cmake -S . -B '$WORK/asan' -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++ \
            '-DCMAKE_CXX_FLAGS=$SANITIZE' -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined &&
        cmake --build '$WORK/asan' --parallel $JOBS &&
        ctest --test-dir '$WORK/asan' --output-on-failure --parallel $JOBS --timeout 1800"
}

step_tsan() {
    in_gcc "cmake -S . -B '$WORK/tsan' -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_COMPILER=g++ \
            -DCMAKE_CXX_FLAGS=-fsanitize=thread -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread &&
        cmake --build '$WORK/tsan' --parallel $JOBS &&
        TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1 \
            ctest --test-dir '$WORK/tsan' --output-on-failure --parallel $JOBS --timeout 1800"
}

step_fuzz() {
    local rel asan
    rel=$(find "$WORK/gcc" -name test_v2_fuzz -type f -perm -u+x 2>/dev/null | head -n 1)
    asan=$(find "$WORK/asan" -name test_v2_fuzz -type f -perm -u+x 2>/dev/null | head -n 1)
    if [[ -z $rel ]]; then
        in_gcc "cmake -S . -B '$WORK/gcc' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ &&
            cmake --build '$WORK/gcc' --target test_v2_fuzz --parallel $JOBS" || return 1
        rel=$(find "$WORK/gcc" -name test_v2_fuzz -type f -perm -u+x | head -n 1)
    fi
    if [[ -z $asan ]]; then
        in_gcc "cmake -S . -B '$WORK/asan' -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++ \
                '-DCMAKE_CXX_FLAGS=$SANITIZE' -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined &&
            cmake --build '$WORK/asan' --target test_v2_fuzz --parallel $JOBS" || return 1
        asan=$(find "$WORK/asan" -name test_v2_fuzz -type f -perm -u+x | head -n 1)
    fi
    # The three runs in parallel; each one's exit status counts.
    in_gcc "'$rel' 200000 1 > '$WORK/logs/fuzz-1.txt' 2>&1 & a=\$!
        '$rel' 200000 2 > '$WORK/logs/fuzz-2.txt' 2>&1 & b=\$!
        '$asan' 20000 7 > '$WORK/logs/fuzz-7-asan.txt' 2>&1 & c=\$!
        rc=0; wait \$a || rc=1; wait \$b || rc=1; wait \$c || rc=1
        tail -n 5 '$WORK/logs/fuzz-1.txt' '$WORK/logs/fuzz-2.txt' '$WORK/logs/fuzz-7-asan.txt'; exit \$rc"
}

step_diff() {
    rm -rf "$WORK/base"
    mkdir -p "$WORK/base"
    git archive "$BASE_SHA" | tar -x -C "$WORK/base"
    in_gcc "XBUFFER_DIFF_OUT='$WORK/diff' tools/validation_differential.sh '$WORK/base' '$REPO' 200000 1 2 &&
        XBUFFER_DIFF_OUT='$WORK/diff-noexc' tools/no_exceptions_differential.sh '$REPO' 200000 1 2"
}

step_smoke() {
    rm -rf "$WORK/smoke"
    in_gcc "JOBS=$JOBS bench/ci_smoke.sh g++ '$CACHE/cereal/include' '$CACHE/vginc' '$WORK/smoke'"
}

# perf_gate build for one compiler: prepare (git) and build base and head into $WORK/ir-<compiler>.
perf_gate_build() {
    local compiler=$1 w="$WORK/ir-$1" P="$REPO/tools/perf_gate/perf_gate.py" cxx extra
    rm -rf "$w"
    python3 "$P" prepare --work "$w" --repo "$REPO" --base "$BASE_SHA" --head "$HEAD_SHA" || return 1
    if [[ $compiler == gcc16 ]]; then
        cxx="$WORK/gxx.sh"
        cat > "$cxx" <<EOF
#!/bin/sh
exec docker run --rm -i -v "$REPO:$REPO" -v "$WORK:$WORK" -v "$CACHE:$CACHE" -w "\$PWD" "$IMG" g++ "\$@"
EOF
        chmod +x "$cxx"
        extra="-static -isystem $CACHE/vginc"
    else
        cxx="$P2996_ROOT/bin/clang++"
        extra="-isystem $CACHE/vginc"
    fi
    (cd "$w" && P2996_ROOT="$P2996_ROOT" python3 "$P" build --work "$w" --compiler "$compiler" --cxx "$cxx" \
        --cereal "$CACHE/cereal/include" --extra-flags "$extra" --jobs "$JOBS")
}

# perf_gate for one compiler: build, measure (valgrind on the host), compare.
perf_gate() {
    local compiler=$1 w="$WORK/ir-$1" P="$REPO/tools/perf_gate/perf_gate.py"
    perf_gate_build "$compiler" || return 1
    python3 "$P" measure --work "$w" --compiler "$compiler" --jobs "$JOBS" || return 1
    python3 "$P" compare --work "$w" --compiler "$compiler" --summary "$w/summary.md" --json "$w/gate.json"
    local rc=$?
    cat "$w/summary.md"
    return $rc
}

step_ir() { perf_gate gcc16; }

step_p2996() {
    git diff --quiet -- tools/sigs || { echo "tools/sigs has uncommitted changes before the run"; return 1; }
    PATH="$CMAKE_BIN:$P2996_ROOT/bin:$PATH" CTEST_PARALLEL_LEVEL=$JOBS bash ./build.sh --compiler "$P2996_ROOT/bin/clang++" \
        --build-dir "$WORK/p2996" -j "$JOBS" || return 1
    if ! git diff --quiet -- tools/sigs || [[ -n $(git status --porcelain --untracked-files=all -- tools/sigs) ]]; then
        git status --short --untracked-files=all -- tools/sigs
        echo "type signatures changed: review tools/sigs and commit intentional baseline updates"
        return 1
    fi
}

step_p2996_ir() { perf_gate p2996; }

# The map state demo, built and run in the GCC 16 image (its binaries need the image's
# libstdc++). zstd 1.5.7 comes from the cache (CMake checks its SHA-256), fetched once.
step_demo() {
    local zstd="$CACHE/zstd-1.5.7.tar.gz"
    if [[ ! -f $zstd ]]; then
        curl -fsSL -o "$zstd.part" https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz &&
            mv "$zstd.part" "$zstd" || return 1
    fi
    rm -rf "$WORK/demo-results"
    in_gcc "cmake -S . -B '$WORK/demo' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ \
            -DXBUFFER_BUILD_DEMOS=ON -DXBUFFER_BUILD_TESTS=OFF -DXBUFFER_BUILD_TOOLS=OFF \
            -DXBUFFER_BUILD_EXAMPLES=OFF '-DMAPDEMO_ZSTD_URL=$zstd' &&
        cmake --build '$WORK/demo' --parallel $JOBS &&
        MAPDEMO_CLIENT2='$WORK/demo/bin/Release/mapdemo_client_v1' MAPDEMO_LABEL='local_validate ${HEAD_SHA:0:12}' \
            demo/mapstate/tools/run_all_tiers.sh '$WORK/demo/bin/Release' '$WORK/demo-results'"
}

# redis-server and redis-cli of the host with the libraries they load (all but the C
# library), for the GCC 16 image, which has no Redis: bin/ holds wrappers that set
# LD_LIBRARY_PATH. The host's glibc is older than the image's, so they run there.
gameserver_redis_bundle() {
    local dir=$1 server cli b lib name
    server=$(command -v redis-server) || return 1
    cli=$(command -v redis-cli) || return 1
    rm -rf "$dir"
    mkdir -p "$dir/bin" "$dir/lib"
    cp "$server" "$dir/lib/redis-server.bin" && cp "$cli" "$dir/lib/redis-cli.bin" || return 1
    for b in "$server" "$cli"; do
        for lib in $(ldd "$b" | awk '$3 ~ /^\// { print $3 }'); do
            case $(basename "$lib") in libc.so*|libm.so*|libpthread.so*|libdl.so*|librt.so*|ld-linux*) continue ;; esac
            cp -L "$lib" "$dir/lib/" || return 1
        done
    done
    for name in redis-server redis-cli; do
        printf '#!/bin/sh\nexec env LD_LIBRARY_PATH="%s/lib" "%s/lib/%s.bin" "$@"\n' "$dir" "$dir" "$name" > "$dir/bin/$name"
        chmod +x "$dir/bin/$name"
    done
}

# The game server demo, built and run in the GCC 16 image with the host's Redis.
step_gameserver() {
    local rb="$CACHE/redis-bundle"
    if [[ ! -x $rb/bin/redis-server ]]; then
        gameserver_redis_bundle "$rb" || { echo "no redis-server and redis-cli on the host (apt-get install redis-server)"; return 1; }
    fi
    rm -rf "$WORK/gameserver/demo/gameserver/faults"
    in_gcc "cmake -S . -B '$WORK/gameserver' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ \
            -DXBUFFER_BUILD_GAMESERVER_DEMO=ON -DXBUFFER_BUILD_TESTS=ON -DXBUFFER_BUILD_TOOLS=OFF \
            -DXBUFFER_BUILD_EXAMPLES=OFF '-DGS_REDIS_SERVER=$rb/bin/redis-server' '-DGS_REDIS_CLI=$rb/bin/redis-cli' &&
        cmake --build '$WORK/gameserver' --target gs_logic gs_logic_v1 gs_gateway gs_bot gs_unit_tests gs_client gs_client_noexc gs_client_tests gs_client_tests_noexc --parallel $JOBS &&
        PATH='$rb/bin':\$PATH ctest --test-dir '$WORK/gameserver' -L demo --output-on-failure --timeout 1800"
    local rc=$? sum="$WORK/gameserver/demo/gameserver/faults/summary.tsv"
    [[ -f $sum ]] && awk -F'\t' 'NR > 1 { printf "fault scenario %s: %s (%s)\n", $1, $2, $3 == "yes" ? "required" : "report-only" }' "$sum"
    return $rc
}

# The trading demo, built and run in the GCC 16 image (-V: the run's summary goes into the log).
step_trading() {
    in_gcc "cmake -S . -B '$WORK/trading' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ \
            -DXBUFFER_BUILD_TRADING_DEMO=ON -DXBUFFER_BUILD_TESTS=ON -DXBUFFER_BUILD_TOOLS=OFF \
            -DXBUFFER_BUILD_EXAMPLES=OFF &&
        cmake --build '$WORK/trading' --target td_gateway td_state td_state_v2 td_strategy td_risk td_replay --parallel $JOBS &&
        ctest --test-dir '$WORK/trading' -L demo -V --timeout 600"
}

# Class-0 evidence per compiler, on the Ir builds when those steps ran (else builds them).
step_asm() {
    local c rc=0 r
    for c in gcc16 p2996; do
        [[ $c == p2996 ]] && (( ! P2996_OK )) && { echo "asm $c: not run (no P2996 toolchain)"; rc=1; continue; }
        [[ -f $WORK/ir-$c/build-$c.json ]] || perf_gate_build "$c" || { echo "asm $c: build failed"; rc=1; continue; }
        python3 "$REPO/tools/perf_gate/asm_equal.py" gate --work "$WORK/ir-$c" --compiler "$c" \
            --summary "$WORK/asm-$c.md" --json "$WORK/asm-$c.json"
        r=$?
        (( r == 2 || (r == 1 && ASM_STRICT) )) && rc=1
    done
    return $rc
}

# ---------------------------------------------------------------- C++20/C++23 matrix

# Why a matrix column cannot run here, or nothing when it can.
matrix_blocker() {
    local s=$1
    if ! grep -q XBUFFER_CXX_STANDARD CMakeLists.txt || ! grep -qs '#define XBUFFER_RECORD(' ./*.hpp; then
        echo "this tree has no C++20 build (XBUFFER_CXX_STANDARD / XBUFFER_RECORD missing)"; return
    fi
    case $s in
        gcc13-*|clang18-*)
            local cxx=g++-13; [[ $s == clang18-* ]] && cxx=clang++-18
            command -v $cxx >/dev/null || { echo "no $cxx on the host"; return; }
            if [[ $s == *-asan ]]; then
                printf 'int main() { return 0; }\n' > "$WORK/san_probe.cpp"
                $cxx -fsanitize=address,undefined "$WORK/san_probe.cpp" -o "$WORK/san_probe" 2>/dev/null ||
                    echo "$cxx has no ASan/UBSan runtime (for clang 18: apt-get install libclang-rt-18-dev)"
            fi ;;
        p2996-*) (( P2996_OK )) || echo "no P2996 toolchain at $P2996_ROOT (and no $P2996_TARBALL)" ;;
        msvc-*|clang-cl-*|mingw-*)
            command -v wine >/dev/null || { echo "no wine"; return; }
            case $s in
                msvc-*|clang-cl-*)
                    compgen -G "$MSVC_ROOT/VC/Tools/MSVC/*/bin/Hostx64/x64/cl.exe" >/dev/null ||
                        { echo "no MSVC at $MSVC_ROOT (tools/msvc-wine/fetch_msvc.py $MSVC_ROOT)"; return; }
                    [[ $s == clang-cl-* ]] && ! compgen -c clang-cl | grep -qE '^clang-cl(-[0-9]+)?$' &&
                        { echo "no clang-cl (a clang-cl link to clang, e.g. /usr/lib/llvm-19/bin/clang)"; return; } ;;
                mingw-*) command -v x86_64-w64-mingw32-g++-posix >/dev/null || command -v x86_64-w64-mingw32-g++ >/dev/null ||
                        { echo "no MinGW-w64 g++ (apt-get install g++-mingw-w64-x86-64-posix)"; return; } ;;
            esac
            (( GCC_OK )) || echo "no GCC 16 image for the reference corpus (docker or $IMG unavailable)" ;;
        ndk*)
            local ndk=$NDK_R29; [[ $s == ndk30-* ]] && ndk=$NDK_R30
            [[ -f $ndk/build/cmake/android.toolchain.cmake ]] || { echo "no NDK at $ndk"; return; }
            command -v qemu-aarch64-static >/dev/null || command -v qemu-aarch64 >/dev/null ||
                { echo "no qemu-aarch64 (apt-get install qemu-user-static)"; return; }
            (( GCC_OK )) || echo "no GCC 16 image for the reference corpus (docker or $IMG unavailable)" ;;
        *) (( GCC_OK )) || echo "no GCC 16 image (docker or $IMG unavailable)" ;;
    esac
}

# The corpus the client columns read and must write byte for byte: written by the GCC 16
# C++26 build of HEAD (the wire-matrix reference build, built here if missing).
client_reference() {
    local bin
    if [[ -z $(find "$WORK/gcc" -name test_cross_compiler_wire -type f -perm -u+x 2>/dev/null) ]]; then
        in_gcc "cmake -S . -B '$WORK/gcc' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ &&
            cmake --build '$WORK/gcc' --target test_cross_compiler_wire --parallel $JOBS" || return 1
    fi
    bin=$(find "$WORK/gcc" -name test_cross_compiler_wire -type f -perm -u+x | head -n 1)
    rm -rf "$WORK/client-ref"
    docker run --rm -v "$WORK:$WORK" "$IMG" "$bin" --write "$WORK/client-ref"
}

# A native client column: tools/native_targets.sh <target> --std <std> against the reference.
client_column() {
    local dir=$1 target=$2 std=$3 ndk=${4:-}
    env ${ndk:+ANDROID_NDK=$ndk} XBUFFER_MSVC_ROOT="$MSVC_ROOT" WINEDEBUG=-all PATH="$CMAKE_BIN:$PATH" \
        tools/native_targets.sh "$target" --std "$std" --build "$dir" --ref "$WORK/client-ref" -j "$COL_JOBS"
}

# Configure, build and CTest one column on the host: <dir> <cxx> <std> <type> <cxxflags> <ldflags>.
host_column() {
    local dir=$1 cxx=$2 std=$3 type=$4 flags=$5 ldflags=$6 timeout=900
    [[ $type == Debug ]] && timeout=1800
    $cxx --version | head -n 1
    PATH="$CMAKE_BIN:$PATH" cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=$type -DCMAKE_CXX_COMPILER=$cxx \
        -DXBUFFER_CXX_STANDARD=$std "-DCMAKE_CXX_FLAGS=$flags" "-DCMAKE_EXE_LINKER_FLAGS=$ldflags" &&
    PATH="$CMAKE_BIN:$PATH" cmake --build "$dir" --parallel "$COL_JOBS" &&
    UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
        PATH="$CMAKE_BIN:$PATH" ctest --test-dir "$dir" --output-on-failure --parallel "$COL_JOBS" --timeout $timeout
}

gcc16_column() {
    local dir=$1 std=$2 extra=${3:-}
    in_gcc "g++ --version | head -n 1 &&
        cmake -S . -B '$dir' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DXBUFFER_CXX_STANDARD=$std $extra &&
        cmake --build '$dir' --parallel $COL_JOBS &&
        ctest --test-dir '$dir' --output-on-failure --parallel $COL_JOBS --timeout 900"
}

step_matrix() {
    local s=$1 dir="$WORK/m-$1" lib="$P2996_ROOT/lib/x86_64-unknown-linux-gnu"
    case $s in
        gcc13-c++20) host_column "$dir" g++-13 20 Release "" "" ;;
        gcc13-c++20-asan) host_column "$dir" g++-13 20 Debug "$SANITIZE" "-fsanitize=address,undefined" ;;
        clang18-c++20) host_column "$dir" clang++-18 20 Release "" "" ;;
        clang18-c++20-asan) host_column "$dir" clang++-18 20 Debug "$SANITIZE" "-fsanitize=address,undefined" ;;
        gcc16-c++20) gcc16_column "$dir" 20 ;;
        gcc16-c++23) gcc16_column "$dir" 23 ;;
        gcc16-c++26d) gcc16_column "$dir" 26 -DXBUFFER_SCHEMA_BACKEND=describe ;;
        p2996-c++20) host_column "$dir" "$P2996_ROOT/bin/clang++" 20 Release "-stdlib=libc++" \
                         "-stdlib=libc++ -Wl,-rpath,$lib" ;;
        msvc-c++20) client_column "$WORK/c-$s" msvc-x64 20 ;;
        msvc-c++23) client_column "$WORK/c-$s" msvc-x64 23 ;;
        clang-cl-c++20) client_column "$WORK/c-$s" clang-cl-x64 20 ;;
        mingw-c++20) client_column "$WORK/c-$s" mingw-x64 20 ;;
        ndk29-c++20) client_column "$WORK/c-$s" android-arm64 20 "$NDK_R29" ;;
        ndk30-c++20) client_column "$WORK/c-$s" android-arm64 20 "$NDK_R30" ;;
        diff-c++20)
            # Both builds scrub popped and erased slots: with the default (no
            # scrub) a vacated slot keeps whatever bytes the destructor left,
            # which the optimizer may or may not have written, so the two
            # builds' wires could differ there while the live data is equal.
            in_gcc "XBUFFER_DIFF_OUT='$dir' \
                XBUFFER_DIFF_BASE_FLAGS='-std=c++26 -freflection -DXBUFFER_SCRUB_POPPED=1 -DXBUFFER_SCRUB_ERASED=1' \
                XBUFFER_DIFF_FLAGS='-std=c++20 -DXBUFFER_SCRUB_POPPED=1 -DXBUFFER_SCRUB_ERASED=1' XBUFFER_DIFF_SAME_INPUTS=1 \
                tools/validation_differential.sh '$REPO' '$REPO' 200000 1 2" ;;
    esac
}

# The cross-compiler corpus of every build that has one, read by every other.
step_wire_matrix() {
    local dirs=() names=() d s bin args=() run
    if [[ ! -d $WORK/gcc ]] || [[ -z $(find "$WORK/gcc" -name test_cross_compiler_wire -type f -perm -u+x 2>/dev/null) ]]; then
        in_gcc "cmake -S . -B '$WORK/gcc' -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ &&
            cmake --build '$WORK/gcc' --target test_cross_compiler_wire --parallel $JOBS" || return 1
    fi
    names+=(gcc16-c++26); dirs+=("$WORK/gcc")
    [[ -d $WORK/p2996 ]] && { names+=(p2996-c++26); dirs+=("$WORK/p2996"); }
    for s in $MATRIX_STEPS; do
        case $s in *-asan|diff-*|wire-matrix) continue ;; esac
        [[ -d $WORK/m-$s ]] && { names+=("$s"); dirs+=("$WORK/m-$s"); }
    done
    for i in "${!names[@]}"; do
        bin=$(find "${dirs[i]}" -name test_cross_compiler_wire -type f -perm -u+x 2>/dev/null | head -n 1)
        [[ -n $bin ]] || { echo "${names[i]}: no test_cross_compiler_wire, left out"; continue; }
        run=$bin
        [[ ${names[i]} == gcc16-* ]] && run="docker run --rm -v '$WORK:$WORK' '$IMG' $bin"
        [[ ${names[i]} == p2996-* ]] && run="env LD_LIBRARY_PATH='$P2996_ROOT/lib/x86_64-unknown-linux-gnu' $bin"
        args+=("${names[i]}=$run")
    done
    (( ${#args[@]} >= 2 )) || { echo "fewer than two builds with a cross-compiler corpus"; return 1; }
    tools/wire_matrix.sh "$WORK/wire-matrix" "${args[@]}"
}

detail_of() {
    local s=$1 f="$WORK/logs/$1.log" w
    case $s in
        gcc|asan|tsan) ctest_line "$f" ;;
        diff-c++20) grep -E '^seed [0-9]+:' "$f" | sed 's/^/C++26 vs C++20 /' | paste -sd ';' ;;
        wire-matrix) grep -E '^wire matrix:' "$f" | tail -n 1 ;;
        msvc-*|clang-cl-*|mingw-*|ndk*)
            { if grep -qE "tests passed|tests failed" "$WORK/c-$s/native-logs/ctest.log" 2>/dev/null; then
                  ctest_line "$WORK/c-$s/native-logs/ctest.log"
                  echo "$(grep -cE 'Test +#[0-9]+: [A-Za-z0-9_]+_noexc[A-Za-z0-9_]* .*Passed' "$WORK/c-$s/native-logs/ctest.log") no-exceptions tests passed"
              else grep -m1 -E '\*\*failed\*\*' "$WORK/c-$s/NATIVE_RESULT.md" 2>/dev/null | cut -d'|' -f2,3 | sed 's/^ *//'; fi
              if grep -q '^| corpus diff -r against reference | passed' "$WORK/c-$s/NATIVE_RESULT.md" 2>/dev/null &&
                 grep -q '^| corpus read (reference wires accepted, same bytes) | passed' "$WORK/c-$s/NATIVE_RESULT.md"; then
                  echo "corpus read and same bytes as the GCC 16 C++26 build"
              else echo "corpus check FAILED or not run"; fi; } | paste -sd ';' ;;
        gcc13-*|clang18-*|gcc16-c++*|p2996-c++*)
            { if grep -qE "tests passed|tests failed" "$f"; then ctest_line "$f"
              elif grep -q '^CMake Error' "$f"; then grep -m1 -A1 -E '^CMake Error' "$f" | tail -n 1 | sed 's/^ */configure: /'
              else echo "build failed: $(grep -oE 'CMakeFiles/[A-Za-z0-9_]+\.dir/all' "$f" | sed -E 's|CMakeFiles/||; s|\.dir/all||' | sort -u | paste -sd ' ')"; fi
              [[ -f $WORK/m-$s/test-inventory.json ]] && python3 -c 'import json, sys
n = len(json.load(open(sys.argv[1])).get("cxx26_only_not_built", []))
print(f"{n} C++26-only tests/tools not built")' "$WORK/m-$s/test-inventory.json"; } | paste -sd ';' ;;
        p2996) { ctest_line "$f"; grep -m1 -E 'type signatures changed|completed successfully' "$f"; } | paste -sd ';' ;;
        fuzz) grep -E '^test_v2_fuzz: seed=' "$f" | sed -E 's/.*seed=([0-9]+).* cases=([0-9]+).*inconsistencies=([0-9]+).*/seed \1: \2 cases, \3 inconsistencies/' | paste -sd ';' ;;
        diff) grep -E '^seed [0-9]+:' "$f" | paste -sd ';' ;;
        meta) grep -E '^(reflection outside the backend|CJK characters|packaging closure): [0-9]' "$f" | paste -sd ';' ;;
        smoke) grep -E 'bench smoke passed|input wire' "$f" | tail -n 1 ;;
        demo) grep -E '^summarize: |^(selftest|schema lock check|evil): ' "$f" | paste -sd ';' ;;
        gameserver) { ctest_line "$f"; grep -E '^fault scenario ' "$f" | sed 's/^fault scenario //'; } | paste -sd ';' ;;
        trading) { ctest_line "$f"; grep -oE 'run_demo: .*' "$f" | tail -n 1; } | paste -sd ';' ;;
        asm) for c in gcc16 p2996; do [[ -f $WORK/asm-$c.json ]] && python3 -c 'import json, sys
print(sys.argv[2] + ": " + json.load(open(sys.argv[1]))["verdict"])' "$WORK/asm-$c.json" "$c"; done | paste -sd ';' ;;
        ir|p2996-ir)
            w="$WORK/ir-${s%-ir}"; [[ $s == ir ]] && w="$WORK/ir-gcc16"
            [[ -f $w/gate.json ]] && python3 -c 'import json, sys
v = json.load(open(sys.argv[1]))["verdict"]
print(f"verdict {v}; S-class Ir condition: " + ("yes" if v == "pass" else "no"))' "$w/gate.json" ;;
    esac
}

overall=0
record() {   # <step> <rc> <minutes>
    local s=$1 rc=$2 mins=$3 res detail
    if (( rc == 0 )); then res=pass; else res=FAIL; overall=1; fi
    # build.sh colours its last line; keep escape codes out of the table.
    detail=$(detail_of "$s" 2>/dev/null | sed -E $'s/\x1b\\[[0-9;]*m//g' | tr '\t\n' '  ')
    printf '%s\t%s\t%s\t%s\n' "$s" "$res" "$mins" "$detail" >> "$RESULTS"
    log "$s: $res in ${mins} min${detail:+ ($detail)}"
}
# fuzz, diff and smoke run at the same time: one after another they left most cores idle
# (2026-11-24 on 4 cores: 53%, 38% and 31% CPU). Each has its own log and work directory;
# they are recorded in this order.
OVERLAP=" fuzz diff smoke "
stopped=0 overlap_done=0
for s in $CLASSIC_STEPS; do
    case "$STEPS" in *" $s "*) ;; *) continue ;; esac
    if [[ $s == p2996* ]] && (( ! P2996_OK )); then
        printf '%s\tnot run\t0\tno P2996 toolchain at %s (and no %s)\n' "$s" "$P2996_ROOT" "$P2996_TARBALL" >> "$RESULTS"
        log "$s: not run (no toolchain)"
        continue
    fi
    if [[ $OVERLAP == *" $s "* ]]; then
        (( overlap_done )) && continue
        overlap_done=1
        group=() pids=() grc=0
        for g in $OVERLAP; do [[ $STEPS == *" $g "* ]] && group+=("$g"); done
        for g in "${group[@]}"; do
            log "$g: start"
            ( t0=$(date +%s); "step_${g//-/_}" > "$WORK/logs/$g.log" 2>&1; rc=$?
              echo "$rc $(( ($(date +%s) - t0 + 30) / 60 ))" > "$WORK/step-$g.rc" ) &
            pids+=($!)
        done
        wait "${pids[@]}"
        for g in "${group[@]}"; do
            rc=1 mins=0
            [[ -f $WORK/step-$g.rc ]] && read -r rc mins < "$WORK/step-$g.rc"
            rm -f "$WORK/step-$g.rc"
            record "$g" "$rc" "$mins"
            (( rc )) && grc=1
        done
        if (( grc && FAIL_FAST )); then stopped=1; break; fi
        continue
    fi
    log "$s: start"
    t0=$(date +%s)
    "step_${s//-/_}" > "$WORK/logs/$s.log" 2>&1
    rc=$?
    record "$s" $rc $(( ($(date +%s) - t0 + 30) / 60 ))
    if (( rc != 0 && FAIL_FAST )); then stopped=1; break; fi
done

# client-c++20: one C++20 client column runs on every PR (the rule), so a client compiler
# never regresses unseen. A selected C++20 client column satisfies it; otherwise the first
# one the host can run is added; none at all fails the run.
CLIENT_RULE="" CLIENT_PICK=""
if [[ $STEPS == *" client-c++20 "* ]] && (( ! stopped )); then
    STEPS=${STEPS// client-c++20 / }
    for c in $CLIENT_CXX20_ORDER; do [[ $STEPS == *" $c "* ]] && { CLIENT_PICK=$c; CLIENT_RULE="met by $c (selected)"; break; }; done
    if [[ -z $CLIENT_RULE ]]; then
        whys=()
        for c in $CLIENT_CXX20_ORDER; do
            why=$(matrix_blocker "$c")
            if [[ -z $why ]]; then STEPS="$STEPS$c "; CLIENT_PICK=$c; CLIENT_RULE="met by $c"; break; fi
            whys+=("$c: $why")
        done
        if [[ -z $CLIENT_RULE ]]; then
            CLIENT_RULE="no C++20 client column can run here ($(IFS=';'; echo "${whys[*]}"))"
            overall=1
        fi
    fi
    log "client-c++20: $CLIENT_RULE"
fi

# The matrix columns, in parallel: at most COLUMNS at a time, results in canonical order.
cols=()
for s in $MATRIX_STEPS; do
    case "$STEPS" in *" $s "*) ;; *) continue ;; esac
    (( stopped )) && break
    [[ $s == wire-matrix ]] && continue
    why=$(matrix_blocker "$s")
    if [[ -n $why ]]; then
        printf '%s\tnot run\t0\t%s\n' "$s" "$why" > "$WORK/col-$s.tsv"
        log "$s: not run ($why)"
    else
        cols+=("$s")
    fi
done
# The client columns' reference corpus, once, before they start.
for s in "${cols[@]}"; do
    case $s in msvc-*|clang-cl-*|mingw-*|ndk*) ;; *) continue ;; esac
    log "client reference corpus: start"
    if ! client_reference > "$WORK/logs/client-reference.log" 2>&1; then
        log "client reference corpus: FAILED (logs/client-reference.log)"
        keep=()
        for c in "${cols[@]}"; do
            case $c in
                msvc-*|clang-cl-*|mingw-*|ndk*)
                    printf '%s\tFAIL\t0\t%s\n' "$c" "the reference corpus could not be written (logs/client-reference.log)" > "$WORK/col-$c.tsv"
                    overall=1 ;;
                *) keep+=("$c") ;;
            esac
        done
        cols=(${keep[@]+"${keep[@]}"})
    fi
    break
done
if (( ${#cols[@]} )); then
    (( COLUMNS > 0 )) || COLUMNS=$(( ${#cols[@]} < 4 ? ${#cols[@]} : 4 ))
    COL_JOBS=$(( JOBS / COLUMNS )); (( COL_JOBS > 0 )) || COL_JOBS=1
    # Two columns (the pr tier: diff-c++20, about 1 min, and msvc-c++20, the longest step) each
    # get every core: -j N/2 left msvc-c++20 on half the cores after diff-c++20 ended.
    (( ${#cols[@]} <= 2 )) && COL_JOBS=$JOBS
    log "matrix: ${#cols[@]} columns, $COLUMNS at a time, -j $COL_JOBS each"
    running=0
    for s in "${cols[@]}"; do
        if (( running >= COLUMNS )); then wait -n; running=$((running - 1)); fi
        log "$s: start"
        ( t0=$(date +%s); step_matrix "$s" > "$WORK/logs/$s.log" 2>&1; rc=$?
          echo "$rc $(( ($(date +%s) - t0 + 30) / 60 ))" > "$WORK/col-$s.rc" ) &
        running=$((running + 1))
    done
    wait
fi
case "$STEPS" in
    *" wire-matrix "*)
        why=$(matrix_blocker wire-matrix)
        if (( stopped )); then :
        elif [[ -n $why ]]; then
            printf '%s\tnot run\t0\t%s\n' wire-matrix "$why" > "$WORK/col-wire-matrix.tsv"
            log "wire-matrix: not run ($why)"
        else
            log "wire-matrix: start"
            t0=$(date +%s); step_wire_matrix > "$WORK/logs/wire-matrix.log" 2>&1; rc=$?
            echo "$rc $(( ($(date +%s) - t0 + 30) / 60 ))" > "$WORK/col-wire-matrix.rc"
        fi ;;
esac
for s in $MATRIX_STEPS; do
    if [[ -f $WORK/col-$s.tsv ]]; then
        cat "$WORK/col-$s.tsv" >> "$RESULTS"; rm -f "$WORK/col-$s.tsv"
    elif [[ -f $WORK/col-$s.rc ]]; then
        read -r rc mins < "$WORK/col-$s.rc"; rm -f "$WORK/col-$s.rc"
        record "$s" "$rc" "$mins"
    fi
done
# The rule holds when the column that meets it ran and passed.
if [[ -n $CLIENT_RULE ]]; then
    res=FAIL
    [[ -n $CLIENT_PICK ]] && [[ $(awk -F'\t' -v s="$CLIENT_PICK" '$1 == s { print $2 }' "$RESULTS") == pass ]] && res=pass
    [[ $res == FAIL && -n $CLIENT_PICK ]] && CLIENT_RULE="$CLIENT_RULE, which did not pass"
    [[ $res == FAIL ]] && overall=1
    printf 'client-c++20\t%s\t0\t%s\n' "$res" "$CLIENT_RULE" >> "$RESULTS"
fi

{
    echo "### Local validation (tools/local_validate.sh)"
    echo
    echo "head \`${HEAD_SHA:0:12}\`$( (( DIRTY )) && echo " + $DIRTY uncommitted tracked files"), base \`${BASE_SHA:0:12}\`, tier \`$TIER\`, $(nproc) cores, GCC image \`${IMG##*@}\`"
    (( P2996_OK )) && echo "P2996: \`$("$P2996_ROOT/bin/clang++" --version | head -n 1)\`"
    echo
    echo "| Step | Result | Minutes | Detail |"
    echo "| --- | --- | --- | --- |"
    while IFS=$'\t' read -r s r m d; do echo "| $s | $r | $m | $d |"; done < "$RESULTS"
    for c in gcc16 p2996; do
        [[ -f $WORK/asm-$c.md ]] || continue
        echo
        echo "<details><summary>Machine code, $c</summary>"
        echo
        cat "$WORK/asm-$c.md"
        echo
        echo "</details>"
    done
    for c in gcc16 p2996; do
        [[ -f $WORK/ir-$c/summary.md ]] || continue
        echo
        echo "<details><summary>Ir gate, $c</summary>"
        echo
        cat "$WORK/ir-$c/summary.md"
        echo
        echo "</details>"
    done
} > "$WORK/REPORT.md"
cat "$WORK/REPORT.md"
log "report: $WORK/REPORT.md; logs: $WORK/logs/"
exit $overall

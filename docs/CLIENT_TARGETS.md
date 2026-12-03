# Client targets (K8)

Servers are Linux; clients are Windows, iOS and Android; all are 64-bit little-endian. Server and
clients build from one schema header. Versions that only add fields in reserved `XSpare` bytes talk with
no conversion and update in any order; any other schema change is a new generation, released to servers
and clients together ([DEPLOYMENT.md](DEPLOYMENT.md) section 2). The library has two build paths that
write byte-identical wires:

- **C++26** (servers): P2996 reflection describes each record. Needs GCC 16+ or the P2996 Clang.
- **C++20 / C++23** (clients): each record has one `XBUFFER_RECORD` field list
  (`-DXBUFFER_CXX_STANDARD=20|23`), so native client compilers build it. In a C++26 build the same list
  is checked against reflection.

NDK Clang, MSVC, clang-cl and Apple clang have no reflection, so Android, Windows and iOS clients use
the field-list build. K8 (clients and servers share the library and the wire) is a core guarantee,
re-run before every release ([STABILITY_TESTS.md](STABILITY_TESTS.md)).

## Field-list build

[tools/native_targets.sh](../tools/native_targets.sh) runs the full Release CTest, then checks the
wire corpus. Each client reads every reference wire, verifies that re-saving produces the same
bytes, applies fixed edits, and checks `save_verified` and `save_compact` against the reference edit
outputs. `diff -r` compares the entire client and server corpora. The Linux x86-64 GCC 16 C++26 build
of the same source writes one original and two edited reference files per case.

The source archive includes the runner and its toolchain files. From any working directory, point
`src` at the extracted tree and choose separate build directories for the server and each client:

```sh
# On the Linux x86-64 server build host with GCC 16+ selected as CXX.
"$src/tools/native_targets.sh" host --std 26 --build "$PWD/xo-server"
# On the Mac, after making xo-server/corpus available locally and booting the simulator.
"$src/tools/native_targets.sh" ios-sim --std 20 --build "$PWD/xo-ios" \
  --ref "$ref" -- "-DXBUFFER_IOS_SIM_DEVICE=$udid"
# On a host with an ARM64 Android emulator or phone reachable through adb.
"$src/tools/native_targets.sh" android-arm64 --std 20 --build "$PWD/xo-android" \
  --ref "$ref" -- -DXBUFFER_ANDROID_QEMU=OFF \
  "-DCMAKE_CROSSCOMPILING_EMULATOR=$src/tools/device/adb_run.sh"
```

Set `ref` to the server's `xo-server/corpus` directory on the client build host and `udid` to the
booted simulator's identifier. In the Android example set `ANDROID_NDK` to the NDK root, put `adb`
on PATH and set `ANDROID_SERIAL` when selecting a device. Without the Android overrides, the runner
uses QEMU user mode on Linux. Bash, CMake/CTest 3.21+ (3.30+ for C++26), Ninja, Python 3.10+ and
the platform inputs below are supplied by the build host. Each run writes `NATIVE_RESULT.md`,
the CTest command inventory and a JUnit report under its build directory. Some CTest entries are
host-side compile checks. The command inventory identifies which tests run on the target.

In a Git checkout, `tools/local_validate.sh` has the client columns `msvc-c++20`, `msvc-c++23`, `clang-cl-c++20`,
`mingw-c++20`, `ndk29-c++20`, `ndk30-c++20`. Every PR tier runs at least one of them (the first that can
run locally); `--clients`, `--tier daily` and `--release` run all. To install MSVC in a fresh cloud
container: `tools/msvc-wine/fetch_msvc.py /opt/msvc`, then `tools/msvc-wine/case_links.py /opt/msvc`
for clang-cl.

The Windows cross targets require Wine. The MSVC toolchain also needs `llvm-rc` and the Visual
Studio toolset and SDK under `XBUFFER_MSVC_ROOT`. The clang-cl toolchain uses the same SDK layout
with `clang-cl`, `lld-link`, `llvm-lib`, `llvm-rc` and `llvm-mt`.

| Target | Compiler | Standard | How it runs |
| --- | --- | --- | --- |
| Android arm64-v8a | NDK r29 / r30 Clang 21, API 28, `c++_static` | C++20 | Fully static, CTest under `qemu-aarch64-static` |
| Windows x64 | MSVC 19.44 (VS 2022 17.14), `/MT` | C++20, C++23 | `cmake/toolchains/msvc-wine-x86_64.cmake`, CTest under wine |
| Windows x64 | clang-cl 19 with the same STL and SDK | C++20 | `cmake/toolchains/clang-cl-x86_64.cmake`, CTest under wine |
| Windows x64 | MinGW-w64 GCC 13.2, `-static` | C++20 | CTest under wine |
| macOS arm64 | Apple clang 21, deployment target macOS 12.0+ (`XBUFFER_USE_PMR=0` below 14.0) | C++20, C++23 | Native on a Mac, `tools/native_targets.sh macos` |
| iOS simulator | Apple clang 21, default deployment target iOS 15.0 (`XBUFFER_USE_PMR=0` below 17.0) | C++20 | `ios-simulator.cmake`, CTest via `simctl spawn` |
| Linux x86-64 | GCC 13 / 16, Clang 18, P2996 Clang | C++20, C++23 | Matrix and ASan columns of `tools/local_validate.sh` |

On every target the full CTest passes (including the no-exception `*_noexc` programs) and the corpus
is accepted and byte-identical. Real devices (internal-3.2.0-rc.1 and 3.2.x): an Android 11 phone, Windows 11
and macOS machines, and an iPhone 15 Pro Max passed CTest and the corpus; evidence in
[validation/2026-10-28-rc1-platform](validation/2026-10-28-rc1-platform/README.md) and
[DEVICE_TESTING.md](DEVICE_TESTING.md).

**Lower Apple minimums (fec8450) and real-device Wire 3.0 checks (2026-11-24).** Builds for macOS 12.0
and iOS 14.0 automatically set `XBUFFER_USE_PMR=0` (header-only `XMemoryResource`, zero `std::pmr`
imports):

- **macOS 12.0 & iOS 14.0 simulator (main `91df69a`)**: `tools/native_targets.sh macos` at deployment
  target 12.0 (C++20 and C++23) and `ios-sim` at 14.0 (C++20) passed the full CTest, 215/215 each; every
  test binary records minimum OS 12.0 / 14.0 and imports no `std::pmr` symbol.
- **Physical Android 11 arm64-v8a & iPhone 15 Pro Max arm64 (main `c304e1f7`)**:
  - Xiaomi `M2102K1C` (Android 11 / API 30, 4 KB page size, NDK `27.0.12077973` Clang 18.0.1, zero
    submodules): C++20 (`PMR=1`) full CTest **206/206** passed; C++23 (`XBUFFER_USE_PMR=0`) key suite
    **9/9** passed; `xo_slg_bench --mode verify --scale S` passed; `xo_mem_probe` (`--single` 2047 MiB,
    `--va 64 256` = 16 GiB VA, `--va 1024 64` = 64 GiB VA) passed; `test_v2_fuzz 10000 20261124` 0
    inconsistencies.
  - iPhone 15 Pro Max (`iPhone16,2`, iOS `26.6.2`, 16 KB page size, AppleClang 21, `ios-device.cmake`,
    `minos 14.0`, automatic `XBUFFER_USE_PMR=0`, 0 `std::pmr` undefined symbols): resident test host full
    CTest **207/207** passed; `xo_slg_bench --mode verify --scale S` passed; `test_v2_fuzz 10000 20261124`
    0 inconsistencies; default-entitlement `xo_mem_probe` measured `--single` 2047 MiB, `--va 1024` 3
    buffers (3.0 GiB VA), `--va 64` 56 buffers (3.5 GiB VA, clean refusal beyond budget).
  - **Six-platform Wire 3.0 corpus identity**: all 27 reference `.xwire` files are SHA-256 byte-identical
    across Linux x86-64 GCC 16.2 C++26, Windows x64 MSVC 19.44 C++23, macOS 12.0 arm64 Clang 21 C++20,
    iOS 14.0 Simulator arm64 Clang 21 C++20, physical Android 11 arm64-v8a (C++20 `PMR=1` & C++23 `PMR=0`),
    and physical iPhone 15 Pro Max arm64 (`minos 14.0`, `PMR=0`).
- **Still uncovered on hardware**: running binaries directly on macOS 12–13 / iOS 14–16 OS images (above
  runs executed `minos 12.0`/`14.0` binaries on newer macOS/iOS hosts), iOS paid-team
  `com.apple.developer.kernel.extended-virtual-addressing` (`XO_IOS_EXTENDED_VA=1`) on a physical iPhone,
  and Android 15+ 16 KB page / ARM64 MTE hardware.

**iOS deployment target 15.0 (2026-11-30).** Since 2026-11-30 the iOS columns build at deployment
target 15.0 (the default of `ios-simulator.cmake` and `ios-device.cmake`): the libc++ of the iOS SDK
of Xcode 27.2 no longer supports lower targets and raises `#warning "The selected platform is no
longer supported by libc++"` in every translation unit, which the warnings-as-errors tests turn into a
build failure. The rows above measured at `minos 14.0` are kept as dated history.

### Notes per target

- **Android**: test builds default to API 28 (failure injection uses `aligned_alloc`); the library does
  not need it. Without KVM only fully static programs run, so `XBUFFER_ANDROID_QEMU=ON` adds `-static`.
  bionic allocates thread destructor nodes with `operator new`, so tests that replace it see one extra
  allocation the first time a thread uses a cache.
- **MSVC, clang-cl**: `XBUFFER_RECORD` needs `/Zc:preprocessor` (the CMake target adds it). The library
  defines `WIN32_LEAN_AND_MEAN` and `NOMINMAX` around `<windows.h>` unless you did; `near` and `far`
  are still macros. MSVC ignores `[[no_unique_address]]`, so do not use it in shared types: the layout
  differs from GCC/Clang and a pin fails. Sources build with `/utf-8`.
- **MinGW GCC**: emulated TLS breaks the per-thread caches at thread exit, so they are off
  (`XBUFFER_THREAD_CACHES=0`).
- **macOS / iOS**: Apple's system libc++ exports `std::pmr` only from macOS 14 / iOS 17. On lower
  deployment targets (macOS 12+ / iOS 15+), `XBUFFER_USE_PMR` automatically defaults to `0` and uses
  the header-only `XMemoryResource` backed by global `operator new/delete` with no `<memory_resource>`
  dependency (setting `-DXBUFFER_USE_PMR=1` on older Apple targets remains a compile error).
- **Windows checkouts**: set `core.autocrlf false` and `core.eol lf` before checkout, or the dependency
  lock check fails on CRLF files.

## C++26 build on other platforms

In a Git checkout, `tools/platform_matrix.sh TARGET` builds, runs the full CTest, reads and diffs the reference corpus,
and writes `PLATFORM_RESULT.md` in the build directory. Columns: Windows x64 under wine (self-built
MinGW-w64 GCC 16, `tools/build_mingw_toolchain.sh`), Linux arm64 (GCC 16 and P2996 in a VM on a Mac),
Linux x86-64 (GCC 16 and P2996). GitHub CI is off; these runs are the record.

## Handshake and no-exception builds

Client and server agree on the schema at connect time ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md)):
versions of one add-only family read each other's bytes as they are, and a peer of another generation is
refused. The client only sends `make_schema_hello<...>()` and reads `read_schema_ack<...>()`; neither
throws, and the client has no conversion code.

Engines without exceptions (`-fno-exceptions`, MSVC `/EHs-c- /D_HAS_EXCEPTIONS=0`) receive with
`XBuffer<T>::try_load` or an `XReceiver` (both return `XResult` / `XStatus`; the low-level direct
receive has `try_begin_verified_reload`) and route other failures to `set_fatal_handler` ([USER_GUIDE.md](USER_GUIDE.md) 6.2). The Git
checkout's `tools/no_exceptions_differential.sh` compares builds with and without exceptions on the same
mutated wires.

## Scope

64-bit little-endian only: Windows x64, Android arm64-v8a, iOS arm64 (device and simulator) and macOS
arm64 clients; Linux x86-64 and arm64 servers. 32-bit and big-endian targets are out of scope;
big-endian support is deferred with a decided approach ([ROADMAP.md](ROADMAP.md)).

## Running on phones: the test host

`-DXBUFFER_TEST_HOST=ON` builds target programs as shared libraries
(`cmake/XBufferTestHost.cmake`) run by a host: an iOS app (`tools/test_host/host_ios.mm`) or a
command-line host elsewhere. The source archive includes the test host, its runner, iOS signing
helper and the sources of the phone measurement programs. Device builds require Xcode, a paired
iPhone and signing credentials. The device scripts that build the map-state demo use a Git checkout
([DEVICE_TESTING.md](DEVICE_TESTING.md)). On devices the host stays resident (`XO_HOST_SERVE=0` runs one program per
launch) and the computer sends programs in one by one. Program libraries share one owner table
(`XBUFFER_OWNER_MAP_SHARED`); when less than `XO_HOST_HEADROOM_MIB` (default 2048) MiB of address space
is left, the host writes its results and exits, and the runner restarts it.

`tools/test_host/xo_host_run.py` installs, launches, transfers files and collects results:

| Backend | Target | Tools used |
| --- | --- | --- |
| `local` | Linux / macOS, to check the flow | The command-line host |
| `sim` | iOS simulator | `xcrun simctl` |
| `device` | iPhone (USB or Wi-Fi) | `xcrun devicectl`; sign with `tools/test_host/sign_ios_app.sh` |

It works as CTest's `CMAKE_CROSSCOMPILING_EMULATOR` (`ios-simulator.cmake`, `ios-device.cmake` with
`XO_HOST_DEVICE`) or as the client wrapper of `demo/mapstate/tools/run_e2e.sh`. Programs see the same
paths as on the computer; the exit code is the program's own, or 128 + signal. A program's replaced
`operator new` / `delete` are forwarded by the host (`test_host_new_forwarding`).

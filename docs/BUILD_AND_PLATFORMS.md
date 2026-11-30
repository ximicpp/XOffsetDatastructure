# Build, platforms and storage rules

Requirements, building, installing and consuming the library, and the storage rules. The
[README](../README.md) has the quick start; the [user guide](USER_GUIDE.md) is the full reference.

## Requirements

| Use | Requirements |
| --- | --- |
| Full library, C++26 reflection build (servers), `XBuffer::xbuffer` | P2996 Clang with `<experimental/meta>` and matching libc++, or GCC 16+ (`-freflection`, `<meta>`, libstdc++); CMake 3.30+; 64-bit little-endian target; Linux, macOS or Windows VM APIs |
| Client build, field-list backend | C++20 or C++23 with the platform's native compiler (Android NDK Clang, MSVC 19.44 with `/Zc:preprocessor`, clang-cl, MinGW GCC, Apple clang for iOS 15+ and macOS 12+); one `XBUFFER_RECORD` line per record; CMake 3.20+; 64-bit little-endian target |
| OS storage only, `XBuffer::storage` | C++17 compiler; CMake 3.13+; Linux, macOS or Windows VM APIs and threads |
| Maintained validation tools and their tests | Python 3.10+; CMake/CTest 3.21+ for storage, 3.30+ for full; the C++ library has no Python runtime dependency |

The oldest compilers that ran the full CTest and the wire corpus for C++20/C++23 builds are GCC 13,
Clang 18, Apple clang 21 (Xcode 26.4) and MSVC 19.44 (Visual Studio 2022 17.14). Without
`-DXBUFFER_CXX_STANDARD`, configure picks C++26 when the toolchain has reflection (CMake 3.30+, GCC 16+
or the P2996 Clang) and otherwise builds C++20 and says so.

Ordinary C++26 support does not imply P2996 support. Clients (Windows, Android, iOS) build the same
library with C++20/C++23 and a one-line field list per record
([user guide 2.1](USER_GUIDE.md#21-field-lists-xbuffer_record)); servers keep
C++26 reflection, which also checks each field list, and both builds write the
same wire bytes ([CLIENT_TARGETS.md](CLIENT_TARGETS.md)). The supported
reflection compilers are the Bloomberg clang-p2996
fork pinned in [toolchains/README.md](../toolchains/README.md) and GCC 16 (the
official `gcc:16` image, pinned by digest). Local validation checks that both
compilers produce byte-identical wires and accept each other's.
Native Windows (MSVC, clang-cl) runs the full library only through the
field-list backend; the reflection builds do not support it.

C++20 and C++23 field-list builds use only the C++ standard library and require
no external submodules or third-party headers. C++26 reflection builds and the
full source archive include the locked TypeLayout and ten Boost header modules
that its signature tools and reflection tests use. Neither package includes a
compiler, SDK or runtime. Fixed compiler/image, CMake and dependency recipes are
in [toolchains/README.md](../toolchains/README.md),
[toolchains/vm-validation.json](../toolchains/vm-validation.json), and the
[package guide](PACKAGING.md#fixed-inputs).

## Build and consume

C++20/C++23 builds can configure directly from a plain Git checkout with no
submodules initialized (`-DXBUFFER_CXX_STANDARD=20` or `23`). For C++26
reflection builds from Git, first initialize the exact submodules using the
[LF-preserving recipe](PACKAGING.md#fixed-inputs) (the versioned source archive
already contains them).

For a full source build with an already prepared P2996 toolchain:

```sh
cmake -S . -B build/alpha-full -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=/path/to/p2996/bin/clang++
cmake --build build/alpha-full --parallel 2
ctest --test-dir build/alpha-full --output-on-failure -C Release
```

For storage only, use your platform compiler:

```sh
cmake -S . -B build/alpha-storage -DXBUFFER_STORAGE_ONLY=ON
cmake --build build/alpha-storage --config Release --parallel 2
ctest --test-dir build/alpha-storage --output-on-failure -C Release
```

To install a full package (C++20/C++23 zero-dependency, or C++26 reflection with
`-DCMAKE_CXX_COMPILER=...` and `-DXBUFFER_CXX_STANDARD=26`), use a new build
directory and your chosen prefix:

```sh
cmake -S . -B build/xbuffer-install \
  -DXBUFFER_CXX_STANDARD=20 \
  -DCMAKE_INSTALL_PREFIX=/path/to/xbuffer-prefix \
  -DXBUFFER_BUILD_TESTS=OFF -DXBUFFER_BUILD_TOOLS=OFF -DXBUFFER_BUILD_EXAMPLES=OFF
cmake --build build/xbuffer-install --config Release
cmake --install build/xbuffer-install --config Release
```

An installed full-library consumer uses:

```cmake
cmake_minimum_required(VERSION 3.20)   # 3.30+ for C++26 reflection installs
project(MyConsumer LANGUAGES CXX)
# A stable release also accepts a version: find_package(XBuffer 2.0 ...).
find_package(XBuffer CONFIG REQUIRED COMPONENTS full)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE XBuffer::xbuffer)
```

Configure the consumer with `-DCMAKE_PREFIX_PATH=/path/to/xbuffer-prefix` and a
matching C++20/C++23 compiler (or the matching P2996/GCC 16 toolchain for C++26
installs). For storage, request `COMPONENTS storage`, link `XBuffer::storage`,
and use CMake 3.13+. From the final 2.0.0, stable packages accept any `find_package`
request for a compatible version of the same major version (`SameMajorVersion`,
[RELEASING.md](RELEASING.md) section 1.1); prereleases such as 2.0.0-preview.8 reject
numeric, `EXACT` and range requests (discover unversioned and compare
`XBuffer_VERSION` with `STREQUAL`).

For embedded source consumption, use `FetchContent` or
`add_subdirectory(path/to/XBuffer)` and link `XBuffer::xbuffer`:

```cmake
include(FetchContent)
FetchContent_Declare(
    xbuffer
    # The release's source archive (about 3 MB): no Git history, no submodules.
    URL https://github.com/ximicpp/XOffsetDatastructure/archive/refs/tags/v2.0.0-preview.8.tar.gz
)
set(XBUFFER_CXX_STANDARD 20 CACHE STRING "" FORCE)
FetchContent_MakeAvailable(xbuffer)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE XBuffer::xbuffer)
```

Subprojects default tests, tools, examples and install rules to OFF. Set
`XBUFFER_STORAGE_ONLY=ON` before adding the subdirectory when only storage is
needed.

Use the release archive (`URL`) rather than `GIT_REPOSITORY` for C++20/C++23
builds: a Git clone fetches every branch and the recursive Boost submodule, about
2 GB, and the field-list build needs none of it.

## Without CMake (engine build systems)

The library is header-only, so an engine's own build (Unreal Build Tool, Visual
Studio, Xcode or Gradle projects) can use the headers directly. A C++20/C++23
client build needs:

- the repository root, or an install's `include/`, on the include path; nothing
  to link except the platform's threads library;
- C++20 or C++23;
- with MSVC, `/Zc:preprocessor /Zc:__cplusplus /permissive-` (`XBUFFER_RECORD`
  needs the conforming preprocessor, and the headers stop with an `#error`
  without it); with clang-cl, `/Zc:__cplusplus /permissive-`;
- the same `XBUFFER_*` settings (for example `XBUFFER_DEFAULT_MAXIMUM_CAPACITY`,
  `XBUFFER_USE_PMR`, `XBUFFER_CHECK_UPLINK`, `XBUFFER_HARDENED`) in every
  translation unit of one executable;
- no RTTI. Exceptions are optional: `-fno-exceptions`, or MSVC `/EHs-c-` with
  `_HAS_EXCEPTIONS=0` ([user guide 6.2](USER_GUIDE.md#62-no-exception-builds--fno-exceptions-msvc-ehs-c-)).

Engines define function-like macros with common names before any third-party
header: Unreal Engine's `check`, `checkf`, `verify`, `ensure`, `LIKELY`,
`UNLIKELY` and `TEXT`, and Apple's `AssertMacros.h` `check`, `verify` and
`require`. The library's client headers use none of these names; the
`test_engine_macros` test defines them and then builds and runs the client
headers in every CTest build, with and without exceptions. In an Unreal Engine
module, include the headers between `THIRD_PARTY_INCLUDES_START` and
`THIRD_PARTY_INCLUDES_END`, and on Windows also between
`Windows/AllowWindowsPlatformTypes.h` and `Windows/HideWindowsPlatformTypes.h`,
because the library includes `<windows.h>` (with `WIN32_LEAN_AND_MEAN` and
`NOMINMAX`). No build inside an actual Unreal Engine project has been run yet.

## Validation scope

Results are per toolchain, not a promise for every compiler on an OS. GitHub CI is off; the record is
`tools/local_validate.sh` (Linux GCC 13/16, Clang 18, P2996, sanitizers, and the client columns) and the
platform runs in [CLIENT_TARGETS.md](CLIENT_TARGETS.md) (Android NDK, MSVC, clang-cl, MinGW, Apple
clang, Linux arm64, real devices). Every column runs the full CTest and checks the cross-compiler wire
corpus byte for byte; none of them is a timing result.

## Storage and ownership rules

- A strict per-buffer limit is `XUntypedBuffer::maximum_capacity(bytes)`. The default is
  64 MiB, or the initial length if larger; the payload ceiling is `0x7ffffff8`.
  `max_capacity(bytes)` is a legacy reservation hint, not a strict limit.
- Growth defaults to `XGrowPolicy::Explicit`; exhaustion throws `XBadAlloc`.
  `XGrowPolicy::Automatic` and `XBufferPool` are opt-in. Pool budgets bound idle
  cached reservations, not live owners or total process memory.
- Storage is chosen when a buffer is created (`storage_kind()` reports it):
  - **VM** (a reserved virtual-memory range, address fixed for life): with an
    `XBufferPool`, with `with_storage(XStorage::Pinned)`, with Automatic growth
    and a maximum above `XUntypedBuffer::SLOT_MAX` (256 KiB − 64 B), or when the initial
    size is above `SLOT_MAX`.
  - **Pinned slot** (a slot of the library slab, address fixed for life): a
    maximum of at most `SLOT_MAX`.
  - **Movable slot**: otherwise, which includes the default (Explicit growth,
    64 MiB maximum) for small buffers and loads.
- Addresses stay fixed through Automatic growth, container mutation, save,
  `shrink_to_fit` and `reclaim_tail_pages`. On a movable slot, `grow()` may move
  the payload to a larger slot (or to VM above `SLOT_MAX`, pinned from then on),
  and so may `reload_verified`, `begin_verified_reload` and
  `set_growth_policy(XGrowPolicy::Automatic)`. A move invalidates root references,
  element pointers, `allocator<T>()` results and borrowed spans; `XHandle`
  re-resolves, and `epoch()` changes. `address_stable()` tells which case applies;
  use `with_storage(XStorage::Pinned)` for an address that never changes.
- `reserved_bytes()` counts page-rounded virtual address space (the slot size on
  a slot); `accessible_bytes()` counts enabled pages (the slot capacity on a
  slot), not RSS. Logical shrink retains enabled pages; `reclaim_tail_pages()`
  explicitly attempts page reclamation (a no-op on a slot). Freed slots stay in
  the process for reuse; `XUntypedBuffer::trim_slot_storage()` discards their pages.
- Container mutation can move or destroy elements. Borrowed spans and handles do
  not own the buffer; the C++ buffer object must outlive its handles. Use a
  buffer from one thread at a time, reads included
  ([user guide section 3.6](USER_GUIDE.md#36-threads-one-thread-per-buffer)).
- Library container mutations preserve logical contents on allocation failure;
  capacities and allocator bookkeeping need not roll back. User operation
  sequences and external constructor effects are not transactions.
- Arena memory allocated by hand (for example `XUntypedBuffer::allocator<T>()`) and not
  reachable from the root must be released before `save_verified`; the exact
  coverage check rejects unreachable regions.
- Bound wire size, per-buffer capacity and aggregate in-flight work before
  accepting untrusted input. Verified validation is not cryptographic
  authentication; see the [compatibility contract](ALPHA_COMPATIBILITY.md).

All library headers installed by CMake (`xbuffer*.hpp`) are required for full
consumers. Keep header versions, compile-time options and toolchain settings
consistent across translation units.
A release does not promise stable source API, ABI or arbitrary cross-toolchain
wire compatibility; the core guarantees K0–K9 and the three receive check tiers
are in [user guide section 8](USER_GUIDE.md#8-core-guarantees-and-api-stability).

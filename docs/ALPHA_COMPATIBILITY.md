# 2.0.0-readiness.6 compatibility and input boundaries

(The file name dates from the alpha period and is kept for link stability.) This branch candidate builds on upstream `2.0.0-preview.8`.
For XOffset V2, Semantic Versioning starts with the final 2.0.0, and until then the API
and the wire format may still change (`docs/RELEASING.md` section 1.1; the `internal-3.x` and
`internal-4.x` tags are pre-public internal iterations). Teams pin their compiler,
schemas and wire format 3.0 (`docs/WIRE_FORMAT.md`) and run release acceptance tests for their
target platforms. The core guarantees K0–K9 are defined in `docs/STABILITY_TESTS.md`; wire format
3.0 is the current fixed wire contract (older 1.x / 2.0 / 2.1 wires are not read). Cross-version
ABI compatibility across arbitrary compilers, standard libraries, or unvalidated layouts is not
claimed.

## Version and toolchain

`XOFFSET_VERSION` at the source root (`share/XOffsetDatastructure/VERSION` after install) is the single
text source of the full version `2.0.0-readiness.6`; the CMake project's numeric version is `2.0.0`.
Installed consumers of stable releases (from the final 2.0.0) can request any compatible version of the same major version:

```cmake
find_package(XOffsetDatastructure 2.0 CONFIG REQUIRED COMPONENTS full)
```

Or discover unversioned and assert an exact identifier (required for prereleases):

```cmake
find_package(XOffsetDatastructure CONFIG REQUIRED COMPONENTS full)
if(NOT XOffsetDatastructure_VERSION STREQUAL "2.0.0-readiness.6")
    message(FATAL_ERROR "This consumer requires XOffsetDatastructure 2.0.0-readiness.6")
endif()
```

Storage consumers use `COMPONENTS storage` and `XOffset::storage` instead. Stable releases use
`SameMajorVersion` compatibility; prereleases (`-(alpha|beta|preview|rc|readiness).N`, such as this preview) reject numeric, `EXACT` and
version-range lookups so a prerelease is never taken for a stable version. In source builds the full
version variable is `XOFFSET_VERSION_FULL`.

All full-library targets require 64-bit little-endian and provide two build paths that write
byte-identical wire format 3.0 outputs (`docs/CLIENT_TARGETS.md`):

- **C++20 / C++23 field-list builds** (`-DXOFFSET_CXX_STANDARD=20|23`): require only a standard
  C++20/C++23 native compiler (Windows MSVC 19.44+ with `/Zc:preprocessor`, clang-cl, MinGW-w64 GCC,
  Android NDK Clang 18+, Apple clang 21+ for macOS 12+ / iOS 14+, Linux GCC 13+ / Clang 18+) and **zero
  external submodules or third-party headers**. Each record declares one `XOFFSET_RECORD` field list.
- **C++26 reflection builds** (`-DXOFFSET_CXX_STANDARD=26`): require GCC 16+ (`-freflection`,
  `<meta>`) or the pinned P2996 Clang toolchain (`<experimental/meta>` and matching libc++). Ordinary
  C++26 compilers without P2996 reflection are not substitutes for the reflection path.

The pinned recipes and dependency sources (needed only for the C++26 reflection/signature tools) are
in `docs/PACKAGING.md`, `toolchains/README.md` and `toolchains/vm-validation.json`; these recipes are
not copied into the install prefix. Support verdicts are given per concrete profile; full compiler
support cannot be inferred from an OS API being present. Results from WSL, QEMU, simulator and Docker
must keep their actual virtualization/emulation category.

Within one executable, use consistent production headers, toolchain and compile options. Macros such
as `XOFFSET_DEFAULT_MAXIMUM_CAPACITY` and `XOFFSET_USE_PMR` must be consistent across all translation
units. The validated multi-translation-unit install and source consumption does not extend to ABI
guarantees for shared libraries, dynamic plugins, crossing CRTs, mixed standard libraries or mixed
header versions.

## Admission and compatibility of wires

The current fixed format is wire format 3.0 (magic bytes `'X' 'O' 3 0`, 40-byte header). V1 wires are
always rejected with `wire format 1 is not supported`, 2.0 wires (internal-3.0.0 and earlier) with `wire format
2.0 is not supported; this build reads 3.0`, and 2.1 wires (internal-4.1.0 and earlier) with `wire format 2.1 is
not supported; this build reads 3.0 (sender and receiver must upgrade together)`; the library has no read
or migration path for older formats, and both ends must upgrade together. No schema
evolution in this path, general schema migration or arbitrary ABI conversion is offered: loading requires
matching root/schema/type/layout identities and a valid object graph (the live blocks, the free
directory and the free blocks tile the used region exactly); registering the same schema name does not make different layouts compatible.
When persisted data must be read across versions, keep a toolchain, schema and conversion program that
can read the original format, and validate the migration result separately.

- Stored types must satisfy `XOffsetDatastructure::is_byte_copy_safe_v<T>`.
- The fixed-schema verified path also requires `is_wire_admitted_v<T>`; this is an extra wire admission
  constraint and does not mean "every trivially copyable C++ type can be used".
- Use the library's arena containers such as XString/XVector. Ordinary process addresses, native
  pointers/references, member pointers and unions cannot enter this admitted wire domain; ordinary
  `std::string/std::vector` are not substitutes for the offset containers.
- Record types must pass the actual admission checks, including standard-layout, non-polymorphic, no base
  classes, alignment no more than 8, and all members recursively admitted. Arrays, scalars, enums and
  container elements are checked recursively too.
- Register each root with `XOFFSET_REGISTER_SCHEMA_NAME(T, "a unique and stable name")`. Do not take a
  name, a single signature or one roundtrip as proof of compatibility with an arbitrary target platform.

The four-target signatures in the repository's `tools/sigs/` are baselines generated from the explicit
wire catalog and target ABI metadata; they are not native export/run evidence for those targets, and do
not establish compatibility of arbitrary user schemas.

`save()`/`save_verified()` use canonicalizing transport semantics: they save the admitted object graph and
support further changes after loading, without promising to keep the original spare capacity or
allocator fragmentation. save produces an owning byte copy; load copies the input into a new
reservation. This is not an external read-only mapping or a general zero-copy load API.

## Verified is not an authentication protocol

`TypedXBuffer<T>::load()` uses the verified path; `XBuffer::load_verified<T>()` validates the wire,
schema, allocator and object graph before publishing the typed root. `save_verified()` checks the typed
root/schema/allocator and canonicalizes the output, but should not be described as a full object graph
scan or authentication of malicious input. `load_unverified()` is only for raw payloads the caller
already trusts.

The signature, FNV and file SHA-256 lists in the format are for identity/integrity checks; they provide no
sender authentication, confidentiality, MAC or digital signature. The format 3.0 wire header has no
checksum field (the `crc32c` field fixed at 0 in the 2.0 header was removed), and no CRC check is done.
When the application needs source authenticity or protection against modification, authenticate in an
outer protocol and protect the corresponding version/schema/length information there; the library's
verified mark does not replace that protocol.

When accepting untrusted input, the caller must bound the total wire length before allocating/loading,
and set a reasonable `XBuffer::maximum_capacity(bytes)`. Separately bound the number of concurrent
buffers, the aggregate memory/virtual address budget, queue lengths, execution time and cleanup after
failure; the validity of a single buffer cannot bound total resource use. The payload limit is
`0x7ffffff8`, but that is not a budget to reserve for each request.

## Lifetime, growth and concurrency

After a successful create/load, the arena base stays stable across grow, logical shrink and save; on
reaching the hard limit or on OS failure it does not switch to a relocating allocation. Container growth,
insert/erase, assignment and replacement can still move or destroy elements; do not keep element pointers
long term because the arena base is stable. Compaction creates a separate buffer.

Container objects themselves should live in their owning arena; pass native strings/views to insertion
interfaces rather than constructing arena-bound XString temporaries on the stack. There is no per-object
delete; the buffer owns all objects. `get_buffer()` is a borrowed view; `copy_bytes()` is the explicit
owning copy.

`XHandle<T>` follows the C++ buffer object and cannot extend its lifetime; the buffer object must be
destroyed after the handle. move/swap/replacement and changes of type/verified state follow the handle
checking rules; a handle cannot be used as shared ownership across owners. A buffer, with its handles,
proxies, baselines and scopes, is used by one thread at a time, reads included
([user guide section 3.6](USER_GUIDE.md#36-threads-one-thread-per-buffer)).

The default Explicit growth can throw `XBadAlloc` when the current logical region is too small; Automatic
is still bounded by the hard limit and OS failures. Library container changes keep the logical content
when allocation fails, but capacity and allocator bookkeeping need not roll back; multi-step business
operations, ordinary record assignment and external construction side effects do not become
transactions because of this.

The default maximum is 64 MiB, or the initial length if larger. `maximum_capacity()` is the hard limit;
the old `max_capacity(bytes)` argument is only a reservation hint. `reserved_bytes()` is the page-rounded
virtual address range; `accessible_bytes()` is the readable/writable pages, not RSS. Logical shrink keeps
pages already enabled; explicit reclaim can complete partially, so check the returned result. Pool limits
only bound idle reservations, not live owners or whole-process memory; policies and pools are not
serialized.

## Promises not included in this version

Production asynchronous transport, real business network integration, the three N7 I/O extensions and
performance attribution are not promised by this version. The existing network acceptance is a
synchronous TCP loopback reference plus a separately injected lifetime model. The current WSL F/F
calibration did not reach the planned 2% noise qualification, so no speedup, equivalence, regression or
candidate adoption can be inferred from it. Later Linux measurements may use WSL or Docker; inputs must
still be fixed in advance, the environment recorded, and the noise qualification passed. This version's
documents do not rewrite the scope, failure evidence or start conditions of earlier experiments.

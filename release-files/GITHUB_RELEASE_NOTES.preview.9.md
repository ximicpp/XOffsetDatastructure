Ninth preview of 2.0.0 and the first under the name XBuffer: the repository is now
https://github.com/ximicpp/XBuffer (the old URL redirects to it) and the release archive is
`xbuffer-2.0.0-preview.9.tar.gz`. The API, the wire format and the delta format may still change until
the final 2.0.0. Source code written against an earlier preview needs the renames and the migration
below. Wire 3.0, Delta 2.0, shared delta 2.0 and every schema fingerprint are unchanged, so
2.0.0-preview.9 exchanges data with the earlier previews; use the same schemas on both ends. Upgrade
wherever data from untrusted senders is received with the full check (the first entry). Published
without the full release gate and the fuzz run, as for every preview; GCC 16 and P2996 ran again on the
release commit.

- Fixed: the full check refuses a free directory of fewer than two entries (`invalid_payload`,
  "invalid free blocks"): `XBuffer<T>::load`, `XReceiver` `load`, `reload` and `apply_delta` with
  `XCheck::full` (the default on `XLink::from_client`), and the low-level `load_verified`,
  `reload_verified` and `apply_delta_verified`. A refused delta leaves the replica and the cursor as
  they were. The library never writes such a directory, so no wire it writes is affected, and the wire
  format is unchanged. Every earlier 2.0.0 preview accepted such a wire from an untrusted sender, and
  editing the buffer after that was not memory safe. Upgrade wherever data from untrusted senders is
  received with the full check. `XCheck::admit` (trusted links) still takes the free directory as the
  sender's promise, as documented.
- Fixed: with Android NDK r30, `save_compact` of a root whose compact size equals its `sizeof` warned
  `'memset' will set 0 bytes` (failing `-Werror` builds); the dead branch is now `if constexpr`.
- Renamed to XBuffer. The library was XOffsetDatastructure; from 2.0.0 every name follows the new
  one (`tools/rename/rename_to_xbuffer.py` did the rename, `tools/rename/README.md`):

  | Before | From 2.0.0 |
  | --- | --- |
  | namespace `XOffsetDatastructure` | `xbuffer` |
  | CMake package `XOffsetDatastructure` (`find_package`, `lib/cmake/...`, `share/...`) | `XBuffer` |
  | targets `XOffset::xoffset`, `XOffset::storage` | `XBuffer::xbuffer`, `XBuffer::storage` |
  | umbrella header `xoffsetdatastructure.hpp`, FetchContent name | `xbuffer.hpp`, `xbuffer` |
  | headers `xoffset_*.hpp` | `xbuffer_*.hpp` |
  | macros, CMake options and environment variables `XOFFSET_*` | `XBUFFER_*` (same suffix) |
  | version file `XOFFSET_VERSION`, archive `xoffsetdatastructure-<version>.tar.gz` | `XBUFFER_VERSION`, `xbuffer-<version>.tar.gz` |
  | class `TypedXBuffer<T>` | `XBuffer<T>` |
  | class `XBuffer` (untyped) | `XUntypedBuffer` |

  There is no compatibility layer (no namespace alias, forwarding headers or old macro names). A
  build that still defines a documented switch under its old name (`-DXOFFSET_CHECK_UPLINK=0`,
  `-DXOFFSET_NO_EXCEPTIONS=1`, ...) stops with an `#error` instead of silently getting the default,
  and a configure that sets a CMake option or cache setting under its old name
  (`-DXOFFSET_HARDENED=ON`, `XOFFSET_CXX_STANDARD`, ...) stops with a message naming the new one.
  Frozen headers written by the freeze tool (`xbuffer_schema_freeze.hpp`) spell the namespace, so
  regenerate checked-in ones. Kept as they were: the handshake schema names `"xoffset.hello"` and
  `"xoffset.hello.ack"`, the wire magic, and every byte of the wire. Wire 3.0, Delta 2.0, shared
  delta 2.0 and every schema fingerprint are unchanged, so 2.0.0 exchanges data with every preview
  on the same schemas. Released entries below keep the names of their release.
- `XBuffer<T>` is the one public buffer class. It now holds the untyped class privately instead of
  deriving from it publicly, so the members below are all a typed buffer offers; everything else of
  the untyped class is the low-level interface, reached through `raw()`, with no compatibility promise
  (USER_GUIDE sections 8 and 11). Migration:

  | Before | From 2.0.0 |
  | --- | --- |
  | `XBuffer<T>::load_verified(wire, cap)`, `try_load_verified` | `XBuffer<T>::load(wire, cap)`, `try_load` (the same full check) |
  | `XBuffer<T>::load_unverified`, `reload_verified`, `try_reload_verified` | `XReceiver<L>::reload(buf, wire)` (the link's tier; `reload<XCheck::full>` on any link); unverified loads only through `raw()` |
  | `XBuffer<T>::apply_delta_verified`, `try_apply_delta_verified` | `XReceiver<L>::apply_delta(buf, delta, cursor)` (`apply_delta<XCheck::full>` on any link) |
  | `XBuffer<T>::matches_schema()` and every untyped member used on a typed buffer (`root<T>()`, `make<T>()`, `epoch()`, `storage_kind()`, `get_buffer()`, `copy_bytes()`, `allocator<T>()`, the free-table and statistics members, ...) | `buf.raw().<member>` (low-level) |
  | `XUntypedBuffer::maximum_capacity(bytes)`, `XUntypedBuffer::relocating(max)`, `XUntypedBuffer::MaximumCapacity` | `maximum_capacity(bytes)`, `relocating(max)`, `MaximumCapacity` at namespace scope |
  | `XBuffer<T> buf(size)`, `XBuffer<T> buf(size, cap)` (constructors inherited from the untyped class: a buffer with no root) | `XBuffer<T>::create(size, cap)` (a buffer with a default-constructed root); `XBuffer<T>()` stays the empty buffer a reload fills |
  | `XUntypedBuffer::trim_slot_storage()`, `slot_storage_stats()` | the same names at namespace scope (storage tuning, an add-on) |
  | an `XBuffer<T>` passed where `XUntypedBuffer&` is expected | `buf.raw()`; the constructor from `XUntypedBuffer&&` is now `explicit` |
  | `XReceiver<L>::load<T>(wire)` returning `XResult<XUntypedBuffer>`, `load_typed<T>` | `load<T>(wire)` returns `XResult<XBuffer<T>>`; the untyped result is `load_untyped<T>` |
  | `XHandle<T>`, `handle<T>()`, `make_handle<T>()`, `unsafe_handle<T>()` | removed: use the proxy `root()` (it follows the content and survives moves of the buffer) or a pin scope (`edit` / `read`) |
  | `XCompactor`, `xbuffer_compactor.hpp` | removed from the library (it stays in `tests/support/` as the tests' oracle): use `save_compact` (`XCompactOptions{.slack_div = 0}` for the smallest wire) and load the result, or `relayout()` in place |

  `tests/test_public_surface.cpp` pins the list. The instructions on the measured paths are unchanged,
  and so are the wire and every fingerprint.
- Stable scope from 2.0.0 (USER_GUIDE section 8): the guarantees K0 to K9, plus K10, versions of one
  add-only family interoperate without conversion and a peer of another generation is refused at
  connect time (`XSpare`, `XBUFFER_SCHEMA_FAMILY`, `make_schema_hello`, `accept_schema_hello`,
  `read_schema_ack`; tests in STABILITY_TESTS). The stable interface is `XBuffer<T>` with the listed
  members, the containers, `XOptional`, `XVariant`, the proxies, `XReceiver`, `XView`, the deltas and
  the handshake. Add-ons are experimental (USER_GUIDE section 9): the viewport publisher, stored data of
  older generations and the freeze tool, fixed-size messages (now in `docs/FIXED_MESSAGE.md`), JSON
  diagnostics, storage tuning, `XWireEmission::zero_runs` and the composing `save_compact_into`. The
  low-level interface (section 11) carries no promise. The documents use the public form throughout.
- Changed behavior: `XReceiver::reload` and a key delta in `XReceiver::apply_delta` into a buffer
  without storage (default constructed or moved from) give it storage as the receiver's `load` would,
  from the receiver's `MaximumCapacity` (limit, growth policy, pool, storage kind). Before, such a
  buffer got the default limit (64 MiB) whatever the receiver's was, so a wire or key delta above the
  receiver's limit was accepted there; it is now refused with `capacity_exceeded`, and the buffer
  stays as it was (without storage, with its own growth policy). A buffer that has storage keeps its own limit, as before, and the low-level
  `reload_verified<T>` and `apply_delta_verified<T>` are unchanged.
- Fixed: `edit(f, expected_growth)` makes room for `expected_growth` bytes on every kind of storage.
  On an Explicit buffer that does not move (a pinned slot, which every Explicit limit up to
  256 KiB - 64 B gets, and `XStorage::Pinned`) the argument was ignored, and such a buffer does not
  grow inside the scope, so a batch stopped midway with `out_of_storage`, also when the documents'
  `expected_growth` was passed. Such a buffer now grows in place up to its limit before the scope
  opens; room past the limit is not made, and the operation inside fails as before. `build(f,
  expected_growth)` gets the same room. Automatic and relocating buffers give the same results.
- iOS: `cmake/toolchains/ios-simulator.cmake` and `ios-device.cmake` default to deployment target
  15.0 (was 14.0), and the documented iOS minimum is iOS 15. The libc++ of the iOS SDK of Xcode 27.2
  raises `#warning "The selected platform is no longer supported by libc++"` in every translation unit
  below iOS 15.0, so the warnings-as-errors tests failed to build at 14.0 and the iOS simulator column
  had not built since 2026-11-29. The library code is unchanged; a project may still pass its own
  `CMAKE_OSX_DEPLOYMENT_TARGET`.
- macOS: embedding the library (`FetchContent`, `add_subdirectory`) no longer sets the embedding
  project's deployment target. A macOS project that embedded an earlier preview without setting
  `CMAKE_OSX_DEPLOYMENT_TARGET` was built for macOS 12.0 as a whole (every target, also ones that do
  not link the library, so for example `std::to_chars` for `double` was unavailable). It now keeps its
  own target, and `XBUFFER_USE_PMR` follows that target (1 from macOS 14). The library's own top-level
  C++20 / C++23 build still defaults to macOS 12.0. `tests/package_consumer` fails when the embedded
  library changes `CMAKE_OSX_DEPLOYMENT_TARGET`.


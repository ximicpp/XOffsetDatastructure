First public stable release of XBuffer V2, under the name XBuffer (the library was XOffsetDatastructure
until 2.0.0-preview.8). Coming from a preview: whoever receives data from untrusted senders with the full
check upgrades from every preview before 2.0.0-preview.9, which added the check of a received free
directory's size (the first entry of 2.0.0-preview.9 below); and a client whose shared-delta target has
only fixed tables needs 2.0.0 to compile with Clang or MSVC in `NDEBUG` builds (the entry below). From
this release versions follow Semantic Versioning with the wire format in the contract: incompatible wire,
delta or public API changes come only in a new major version, and every 2.x release reads the wires and
deltas of every other 2.x release (`docs/RELEASING.md` section 1.1); the install packages accept
`find_package(XBuffer 2.0 ...)`. Wire 3.0, Delta 2.0 and shared delta 2.0 are unchanged since
2.0.0-preview.1, so 2.0.0 exchanges data with every preview on the same schemas (schemas that use
`XOptional` or `XVariant` need 2.0.0-preview.7 or later). Source code written against a preview needs the
renames and the migration list of 2.0.0-preview.9 below. The full release gate and the K4 pre-release
fuzz round ran on the release candidate `cd1703e` (main after #422; the SLG scorecard there: 19 main
cells, 18 wins, 1 tie, 0 losses); the release pull request carries the reports.

- Fixed: a shared-delta target whose tables are all fixed (no `enter<K>` or `leave<K>`, which only
  keyed tables need) did not compile with Clang or MSVC in `NDEBUG` builds when
  `XReceiver::apply_sync` used the default check, `XCheck::admit` ("no member named 'enter'",
  error C2039 in `xbuffer_shared_delta.hpp`). GCC compiled it, and so did debug builds, where the
  full check replaces admit. A compile error only: the wire and the behaviour are unchanged.

The 2.0.0-preview.9 section and the earlier previews referred to above are in
[CHANGELOG.md](https://github.com/ximicpp/XBuffer/blob/v2.0.0/CHANGELOG.md).

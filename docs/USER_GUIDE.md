# XBuffer User Guide (2.0.0, wire format 3.0)

This guide is for users of the library. It explains how to define types, build,
modify, save and load them, and the constraints you must follow.
If this is your first time, start with [GETTING_STARTED.md](GETTING_STARTED.md): it has one runnable
example of the recommended pattern per use case (server to client, client uplink, server to server).
Deployment requirements are in [DEPLOYMENT.md](DEPLOYMENT.md), format details in [WIRE_FORMAT.md](WIRE_FORMAT.md),
and the input and compatibility boundary in [ALPHA_COMPATIBILITY.md](ALPHA_COMPATIBILITY.md).

## 1. Basic model

- An `XBuffer<T>` owns one contiguous arena whose root object is a `T`. The root and every string,
  array and set it references live in that arena and point at each other with relative offsets, so
  the arena works at any address (storage: section 3.4).
- The arena bytes are the serialized form; reading and writing fields needs no encoding or decoding.
- `save_verified` copies the arena into a wire (`std::string`) owned by the caller; the sender
  can keep modifying the original buffer afterwards.
- `XBuffer<T>::load` first validates the whole wire, then copies the bytes into a new arena (a
  receiver that reuses its buffer, or that trusts the link, uses `XReceiver`, section 8). Once
  validation passes, reading is plain member access.
- So sending needs no encode or decode, but it is not zero-copy: the sender copies once when
  saving and the receiver copies once when loading (the receive entry point that reads straight
  into the final arena is that same single copy).

## 2. Defining types

```cpp
#include "xbuffer.hpp"
using namespace xbuffer;

struct Profile {
    std::int32_t           id{0};
    XString                name;     // strings of <= 10 bytes are stored inline in the 12-byte header
    XString                bio;      // longer strings take one arena block
    XVector<std::int32_t>  scores;
    XSet<std::int32_t>     tags;
    XMap<XString, std::int32_t> stats;
};
XBUFFER_RECORD(Profile, id, name, bio, scores, tags, stats)   // field list (section 2.1)
XBUFFER_REGISTER_SCHEMA_NAME(Profile, "example.Profile")
```

- Plain aggregates are enough; there is no IDL. Write one `XBUFFER_RECORD` line at global scope
  for every record (section 2.1): C++20/C++23 builds (clients) learn the record's shape from it,
  and C++26 builds check it entry by entry against reflection, so the same source compiles in both
  builds with identical wire bytes, and every field gets an accessor of the same name (section 3.5).
  Code compiled only as C++26 may omit it; layout and schema identity then come from P2996 reflection.
- Members may only be scalars, enums, fixed-size arrays, library containers (`XString`, `XVector`,
  `XSet`, `XMap`), optional values (`XOptional`, section 2.4), one-of values (`XVariant`, section
  2.5) and structs that recursively satisfy these rules. Raw pointers,
  references, `union`, polymorphic types, `std::string`/`std::vector` and the like are rejected at
  compile time.
- Register a unique and stable name for each root type with `XBUFFER_REGISTER_SCHEMA_NAME`.

### 2.1 Field lists: `XBUFFER_RECORD`

In builds without reflection (C++20/C++23, or `XBUFFER_SCHEMA_BACKEND_DESCRIBE=1`) the library
learns a record's shape from a one-line field list. C++26 builds may omit it; if it is written,
the macro checks it against reflection entry by entry (members, order, offsets, types, bases) and
fails to compile on any mismatch, so the same source describes the same schema in both builds and
the wire bytes are identical.

```cpp
struct Troop { std::int32_t type{}; std::int32_t count{}; };
struct March { std::int64_t id{}; std::int32_t eta{}; XVector<Troop> troops; };
struct Entity { std::int64_t id{}; };
struct Player : Entity { std::int32_t level{}; XVector<std::int32_t> items; };

// Global scope, after the type definitions and before first use; contained records come first.
XBUFFER_RECORD(Troop, type, count)
XBUFFER_RECORD(March, id, eta, troops)
XBUFFER_RECORD(Entity, id)
XBUFFER_RECORD_DERIVED(Player, (Entity), level, items)   // bases in parentheses, in declaration order
```

- List **all** non-static data members in declaration order. A misspelled name does not compile;
  a missing, duplicated or misordered member is caught by a compile-time completeness proof:
  offsets strictly increasing and non-overlapping, plus the aggregate initialization count
  (`T{x1..xE}` is valid and `T{x1..xE+1}` is not). `sizeof` alone is not enough: leaving out a
  1-byte member that looks like padding does not change the size.
- Records must therefore be aggregates (no user-declared constructors, private or protected
  members, or virtual functions). Use an alias when a type name contains a comma.
- `XBUFFER_RECORD` also declares the record ordinary (section 3.1); do not write both. Without
  reflection that is a promise that the record has no user-declared destructor, copy/move constructor
  or assignment, which the library can only partly check; C++26 builds check it fully. A record that
  cannot make the promise uses `XBUFFER_RECORD_DERIVED(T, (), members...)` (field list only), and then
  middle inserts, erases and growth of an `XVector` of it move elements one by one instead of one
  `memmove`.
- Enums on the wire must have a fixed underlying type (`enum class`, or
  `enum E : std::uint8_t {...}`); otherwise compilation fails with a suggested fix (section 2.2).
- `XString`, `XVector`, `XSet`, `XMap`, `XKeyValue`, `XOptional`, `XVariant` and `std::array` come
  with library field lists.
- Unions and non-aggregate classes (`std::string`, classes with virtual functions or constructors)
  cannot have a field list. Without reflection the library treats them as opaque: not admitted
  (`is_byte_copy_safe_v` is false), and no "missing field list" error.
- `tools/describe_dump` (built with GCC 16 or P2996) prints these lines for every record reachable
  from a root type, in dependency order.
- Before release, compile the schema at least once with a C++26 compiler so reflection checks the
  field lists and the promises.
- The field list also generates by-name accessors on the record's proxy (section 3.5): `u.hp()` is
  `u.field<&Unit::hp>()`. Records described only by reflection, with no field list, have no
  accessors; use `field<&T::m>()`.

### 2.2 Portable scalars

To exchange data between Linux, Windows, Android, iOS and macOS (all 64-bit little-endian), use
only the types in the left column in a schema.

| Use | Do not use | Why |
| --- | --- | --- |
| `std::int8_t` … `std::int64_t`, `std::uint8_t` … `std::uint64_t` | `long`, `unsigned long`, `std::size_t`, `std::ptrdiff_t`, `std::intptr_t`, `std::time_t` | Width or underlying type varies by platform: `long` is 32-bit on Windows; `std::size_t` is `unsigned long` on Linux and `unsigned long long` on Windows. On a platform where they happen to be `std::int64_t` or `std::uint64_t` they compile; on another platform compilation fails (for example `long` on Windows and Apple platforms, `std::size_t` on Apple platforms). The library cannot catch this on Linux, where they are the same types as the fixed-width integers |
| `float`, `double` | `long double` | 16 bytes on Linux x86-64 and MinGW, 8 bytes on MSVC and Apple platforms; rejected at compile time |
| `bool`, `std::byte` | `wchar_t`, `char16_t`, `char32_t` | `wchar_t` is 2 bytes on Windows and 4 bytes elsewhere; all of these are rejected at compile time |
| `char` for plain fields; `std::int8_t`, `std::uint8_t` or `XString` for set and map keys | Keys ordered by `char`: `XSet<char>`, `XMap<char, V>`, and arrays or record members containing `char` in a key, enums whose underlying type is `char` | `char` is signed on x86-64, Apple and Windows and unsigned on Linux and Android arm64, so the two sides order keys differently and reject each other's wire, while the schema hash is the same and the handshake cannot notice; rejected at compile time. `XString` compares as unsigned bytes on every platform and can be a key |
| Enums with an explicit underlying type: `enum class E { ... }`, `enum E : std::uint32_t { ... }` | `enum E { ... }` without an underlying type | The compiler picks the underlying type: `int` on MSVC, `unsigned int` on GCC and Clang when there are no negative values, so the schemas differ; rejected at compile time |

### 2.3 Same-version interoperability

Two peers built from the same library version and the same schema source exchange any wire type
byte for byte on every supported platform (64-bit little-endian: Linux x86-64 and arm64,
Windows x64, Android arm64, iOS and macOS arm64), whichever compiler and flags each side uses and
whether it builds with C++26 reflection or C++20/C++23 field lists. A schema that could break this
does not compile; a peer whose layout still differs is rejected before its bytes are read.

Checked at compile time, on both backends:

- The platform: 64-bit pointers, `std::endian::native == std::endian::little`, 8-bit bytes, a
  one-byte `bool`, IEEE 754 `float` and `double`, each fixed-width scalar aligned to its size.
  There is no switch that turns these checks off.
- The scalars: the left column of section 2.2 only. `long double`, `wchar_t`, `char8_t`,
  `char16_t`, `char32_t`, pointers, references and unions are rejected; `long`, `long long` and
  `std::size_t` compile only where they are the fixed-width type of the same width.
- Keys and enums: no key ordered by plain `char`, no enum without a fixed underlying type.
- The record layout: no base classes, no bit-fields, alignment at most 8, and the natural layout:
  each member at the next offset its type's alignment allows, the size rounded up to the record's
  alignment. `#pragma pack`, MSVC `/Zp`, GCC `-fpack-struct`, `alignas` on a member,
  `[[no_unique_address]]` and unnamed bit-fields move members away from it, and compilers and
  flags disagree about them, so such a record does not compile even when both sides would agree.
  `alignas` on the record itself (up to 8) is standard and allowed. `std::array<E, 0>` (an empty
  class in libstdc++ and libc++, one element in MSVC's library) is rejected.
- These checks run for every type that reaches the wire: a root type with a schema name
  (`XBUFFER_REGISTER_SCHEMA_NAME`, which every sending and receiving call requires) and everything
  it contains.

Checked when a wire arrives: the wire header holds the root type's fingerprint (schema name and
the ABI signature: every record's size, alignment and member offsets and types, recursively).
`XBuffer<T>::load`, every `XReceiver` tier, delta apply and the schema handshake compare it with
the receiver's and reject a mismatch (`XErrc::schema_mismatch`).

Outside the guarantee: a root type without a schema name (a local buffer; it may use base classes,
and its image carries no fingerprint; recursive types, such as a record holding an `XVector` of
itself, are not supported in any buffer), and the unverified load of the low-level interface
(section 11), which reads raw bytes without the fingerprint check.

### 2.4 Optional fields: `XOptional<T>`

`std::optional` is not a wire type (its layout is the standard library's). `XOptional<T>` is a value
that is present or absent, with one layout on every platform:

```cpp
struct Stat { std::int32_t hp{}; std::int32_t mp{}; };
struct Unit {
    std::int32_t            id{};
    XOptional<std::int32_t> hp;     // 8 bytes: the state, 3 zero bytes, the value
    XOptional<XString>      nick;   // 16 bytes
    XOptional<Stat>         stat;   // 12 bytes
};
XBUFFER_RECORD(Stat, hp, mp)
XBUFFER_RECORD(Unit, id, hp, nick, stat)

Unit& u = buf.plain_root();
u.hp = 100;                        // present
u.stat.emplace().mp = 5;           // present, Stat{0, 5}
u.nick = "a nickname longer than ten bytes";
if (u.hp) total += *u.hp;
const std::int32_t hp = u.hp.value_or(0);
u.nick.reset();                    // absent; the string's block is freed
```

- **Layout.** `alignof(T)` state bytes, then the `T`: `sizeof` is `alignof(T) + sizeof(T)`, the
  alignment is `alignof(T)`, and there is no padding (`std::uint8_t` 2 bytes, `std::int32_t` 8,
  `std::int64_t` and `double` 16, `XString` and `XVector` 16). An absent optional takes the same bytes
  as a present one and still holds a `T`: `T{}` after `reset()`, zero bytes in a new object.
- **State.** The first byte is 1 when present. Every other value reads as absent, so no receive tier
  checks it. The value is checked as a `T` whether present or absent: a corrupted `bool` or container
  inside an absent optional is rejected like any other.
- **T** may be any wire type: scalars, enums, `std::array`, records and containers. Built-in arrays
  (use `std::array<E, N>`), references, const or volatile types and `XSpare` do not compile.
- **Writes go through `emplace()`, `emplace(v)` or assignment (`opt = v`).** `*opt` and `opt->` are
  defined when absent (they read the `T{}`, and never throw), but writing through them does not change
  the state: `u.hp.emplace() = 5`, not `*u.hp = 5`. `reset()` makes the value a new `T{}` (a string or
  container frees its block) and the optional absent; `emplace()` does the same and marks it present.
- **Initialization.** The state is a library enum no value converts to, so `XOptional<int>{5}` and
  brace elision into a record (`Unit{1, 100}`) do not compile. Use `{}`, assignment, or
  `XOptional<int>::of(5)`. `of` and `value_or` need a trivially copyable `T`.
- **Proxies** (section 3.5): the field's proxy (`u.hp()`, `field<&Unit::hp>()`) has `has_value()`,
  `explicit operator bool` (which means `has_value()`, not "the proxy names an object"), `value()`
  (the value's proxy; it never changes the state), `emplace()` and `emplace(v)` (they return the value's
  proxy), `set(v)`, `= v` and `reset()`. A proxy that names nothing reads absent and records its writes
  as misses, as other proxies do.
- **JSON** (section 9): `null` when absent, otherwise the value.
- **Schema evolution.** An `XOptional` of a type without containers can be taken from `XSpare`
  bytes: zero bytes are an absent optional ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md), section 3).

### 2.5 One-of values: `XVariant<Ts...>`

`std::variant` is not a wire type either. `XVariant<Ts...>` holds one of its alternatives or nothing,
with one layout on every platform:

```cpp
struct Damage { std::int32_t amount{}; std::int32_t source{}; };
struct Heal   { std::int32_t amount{}; };
enum class Mode : std::uint8_t { idle, run };
struct Event {
    std::uint64_t                   seq{};
    XVariant<Damage, Heal, Mode>    what;   // 12 bytes: 8 of storage, the index, 3 zero bytes
    XVector<XVariant<Heal, Mode>>   log;
};
XBUFFER_RECORD(Damage, amount, source)
XBUFFER_RECORD(Heal, amount)
XBUFFER_RECORD(Event, seq, what, log)

Event& e = buf.plain_root();
e.what = Heal{25};                       // holds Heal
e.what.emplace<Damage>(40, 7);           // holds Damage{40, 7}
if (auto* d = e.what.get_if<Damage>()) total += d->amount;
e.what.visit([&](auto& v) { /* v is the alternative held */ });
e.what.reset();                          // empty
```

- **Scope.** An alternative is a type every byte pattern of which is valid and that owns no block:
  scalars and enums, `std::array`, records of those, an `XOptional` of such a type and a nested
  `XVariant`. `bool` and the containers (`XString`, `XVector`, `XSet`, `XMap`) at any depth do not
  compile ("an XVariant alternative must be a type every byte pattern of which is valid and that owns no
  block"): use `std::uint8_t` or an enum for a flag, and for values with containers a record of
  `XOptional` fields, at most one of them present. Alternatives are distinct, at most 255, and aligned
  to at most 8; built-in arrays (use `std::array<E, N>`), references, const or volatile types do not
  compile.
- **Layout.** The storage is as large as the largest alternative, the index byte follows it (0 empty,
  i + 1 the i-th alternative), and the size is rounded up to the largest alignment. Unused bytes are 0:
  `emplace` and assignment zero the storage behind a smaller alternative. `XVariantSpare<N>` in the list
  reserves N bytes of storage and takes no index, for alternatives a later version appends
  ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md), section 3).
- **No receive tier checks it.** Every byte pattern is valid, so neither the index nor the storage is
  validated, and no copy, compact, relayout or delta needs to know which alternative is held.
- **Unknown index.** An index above `alternative_count` is an alternative that a later version appended.
  It is accepted as opaque bytes: `unknown()` is true, `holds`, `get_if` and `visit` miss, and a relay
  sends the bytes on unchanged. Code that switches on the alternatives has a branch for it.
- **Members.** `index()`, `empty()`, `unknown()`, `holds<T>()`, `get_if<T>()` (null when T is not held;
  there is no throwing `get`), `emplace<T>(args...)` (holds `T{args...}`; the arguments may refer to the
  value held now), `= value` for an alternative, `reset()` (every byte 0), and `visit(f)`, which calls
  `f(alternative&)` and returns true, or returns false when empty or unknown. `index_of<T>`,
  `alternative_count` and `storage_size` are constants.
- **Initialization.** The bytes are the only member, so `XVariant<int, Mode>{7}` does not compile. Use
  `{}`, assignment or `emplace`.
- **Proxies** (section 3.5): the field's proxy has `index()`, `empty()`, `holds<T>()`, `get<T>()` (the
  alternative's proxy, or one that names nothing when T is not held, like a missing map key),
  `emplace<T>(args...)` (returns the alternative's proxy) and `reset()`.
- **JSON** (section 9): `null` when empty, `{"index":i,"value":...}` when held, `{"index":i}` when
  unknown.
- **Schema evolution.** Alternatives can be appended in a later version of a family, and an `XVariant`
  can be taken from `XSpare` bytes (zero bytes are empty). Across generations, `evolve` converts it
  alternative by alternative, by position, and the freeze tool writes it with its alternatives and
  reserves ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md), sections 6 and 7).

## 3. Building and modifying

The recommended pattern (also used by [HOW_IT_WORKS.md](HOW_IT_WORKS.md) and `examples/helloworld.cpp`):

```cpp
auto cap = maximum_capacity(32u << 20);   // hard limit
auto buf = XBuffer<Profile>::create(4096, cap);
auto p = buf.root();                    // proxy (XRef<Profile>): stays valid when the buffer moves (section 3.5)
p.id() = 7;
p.name() = "Alice";
p.bio() = "a much longer biography text";
p.scores().push_back(90);
p.tags().insert(3);
p.stats().insert_or_assign("hp", 100);

buf.edit([](Profile& r) {               // hot loop: plain references inside the pinned scope, as fast as a plain struct
    std::vector<std::int32_t> v{1, 2, 3, 4};
    r.scores.assign(v.begin(), v.end());   // contiguous and trivially copyable: one exact allocation
});
if (!buf.ok()) { /* buf.error(): reason for the first failure; failures do not throw */ }
```

`root()` returns a proxy (`XRef<T>`), not a plain reference (section 3.5); `edit(f)` and `read(f)`
hand `f` plain references inside a pinned scope, and `plain_root()` is a plain reference for storage
that never moves.

- The default growth policy is `XGrowPolicy::Explicit`: running out of space fails. Through a proxy
  or inside `edit()` the operation has no effect and the buffer records the failure (`ok()`,
  `error()`); through a plain reference from `plain_root()` it throws `XBadAlloc`. Choose
  `XGrowPolicy::Automatic` explicitly when you need automatic growth. `maximum_capacity` is
  always a hard limit.
- One payload is at most 2 GiB - 8 bytes (offsets inside a payload are 32-bit). If
  `maximum_capacity` exceeds it, creating the buffer fails immediately with `XBadAlloc`, error
  code `capacity_exceeded`, and a message stating the limit. Split larger data across several
  buffers.
- Automatic growth usually doubles the logical length; after a reload (`XReceiver::reload`), within
  the range used before, it grows by only 4 KiB at a time (re-exposed bytes must be zeroed, and
  zeroing on demand is cheaper), and goes back to doubling past the previous high-water mark. The
  logical length only affects `get_size()`, not the wire.
- Container headers must live inside their arena. Pass native values such as `std::string_view`
  or `std::string` to insert functions; do not build arena-bound `XString` temporaries on the stack.
- Growth, insertion and erasure move elements under the same rules as `std::vector`; `XSet` and
  `XMap` are sorted flat arrays with the same rules as `std::flat_set` and `std::flat_map`,
  **not like `std::set` and `std::map`**. Per-operation rules are in section 3.2. Automatic growth
  and container operations do not move the arena; an explicit `grow()` may move it on a movable
  slot (section 3.4).
- Declare record types used as `XVector` elements ordinary (section 3.1); otherwise middle
  insert/erase and growth move elements one by one.
- What you can and cannot change (schema, writers, ownership) is in section 3.3.
- `XBuffer<T>` is the one buffer class: `create`, `root()`, `edit` / `read`, `plain_root()`,
  `save_verified()`, `save_compact()`, `load()` (the validating path), deltas, `clone()` and
  `relayout()`. Its complete member list is the stable scope of section 8.

### 3.1 Erase and insert performance

Erasing or inserting in the middle of an `XVector` shifts all following elements, so erasing one by
one in a loop is O(n·k).

- For bulk erasure use `stable_erase_if`: one pass, original order kept, each kept element moved at
  most once.
- When elements are record types with `XString`/`XVector`/`XMap` members, declare those record
  types (and the record types they use as members) with `XBUFFER_ORDINARY_RECORDS`. This enables a
  faster path: middle `erase`/`insert`, append growth and `reserve` move the whole element range
  with one memmove/memcpy and only rebuild the inline container headers; `stable_erase_if` becomes
  available too. The declaration is a promise about the **source**: the record has only ordinary
  non-static members, no bases, `union`, bit-fields or `[[no_unique_address]]`, and members do not
  overlap.

```cpp
struct Troop { std::int32_t type{}; std::int32_t count{}; };
struct March {
    std::int64_t id{};
    std::int32_t eta{};
    XVector<Troop> troops;
};

// Global scope, after the type definitions and before first use in a container.
XBUFFER_ORDINARY_RECORDS(Troop, March)

marches.stable_erase_if([](const March& m) { return m.eta <= 0; });
```

- The macro checks each type at compile time: it must be a class (not a `union`), with no bases or
  bit-fields, and the members' `[offset, offset + sizeof)` ranges must be pairwise disjoint.
  `[[no_unique_address]]` members that share storage are detected; members that "could overlap but
  do not this time" cannot be, so the declaration remains a promise about the source, and a wrong
  declaration is undefined behavior. The library never assumes it without a declaration.
- The macro expands to two specializations, `wire_record_layout<T>::ordinary_members = true` and
  `StableEraseOrdinaryMembers<T>`; writing them by hand has the same effect but no checks.
- Without the declaration, behavior and results are identical; only the slower element-by-element
  path is taken, and `stable_erase_if` is unavailable (compile error). Both paths produce the same
  wire bytes.

### 3.2 When references and iterators are invalidated

The library does not track references to elements for you; as with std containers you reason per
operation. Addresses come in three levels:

| Level | What | Example |
| --- | --- | --- |
| Element | Element objects in a container, including container headers nested in elements | `p.scores[0]`, `marches[3]`, the header `marches[3].troops` itself |
| Child data | Blocks owned by an element | The characters `p.bio.view()` points at, the element array of `marches[3].troops` |
| Region | The whole payload: the root object and everything reachable from it | `buf.plain_root()` |

**Container operations only affect that container.** Allocation takes new blocks only from free
blocks or the end of the region, and freeing only records blocks in the free directory; elements and
child data of other containers never move.

| Operation | References, pointers, iterators to this container's elements | Compare |
| --- | --- | --- |
| `push_back`, `emplace_back` | All valid without growth; all invalidated on growth | Same as `std::vector` |
| `insert(pos, …)` | `pos` and later invalidated; all on growth | Same as `std::vector` |
| `erase(pos)`, `pop_back()` | The erased element and later invalidated | Same as `std::vector` |
| `stable_erase_if(pred)` | From the first erased position on | Same as `std::erase_if` |
| `reserve(n)`, `resize(n)` beyond capacity | All invalidated | Same as `std::vector` |
| `resize(n)` within capacity | Shrinking invalidates element n and later; growing keeps all valid | Same as `std::vector` |
| `clear()`, `assign(…)` | All invalidated | Same as `std::vector`; `clear()` keeps capacity. The old elements' bytes stay in the slack by default; `XBUFFER_SCRUB_ERASED=1` zeroes them (DEPLOYMENT section 4.1) |
| `XString` assignment, `clear()`, `reserve()` | Previously obtained `view()`, `data()`, `c_str()` invalidated | Same as `std::string` |
| `XSet` `insert`, `emplace`; `XMap` `try_emplace`, `emplace`, and `insert_or_assign` / `operator[]` inserting a new key | Insert position and later invalidated; all on growth | Same as `std::flat_set`, `std::flat_map`; **unlike `std::set`, `std::map`** (where inserts do not affect other elements) |
| `XMap` `insert_or_assign` on an existing key | Other elements unaffected | Same as std |
| `XSet`, `XMap` `erase(key)` | The erased element and later invalidated | Same as `std::flat_map`; unlike `std::map` |
| Reading or changing existing element values (container length unchanged) | All valid | Same as std |
| Move assignment within one buffer, `a = std::move(b)` | `b`'s elements do not move; they now belong to `a`, and `b` becomes empty; `a`'s old elements are invalidated. Across buffers it is a copy and `b` is unchanged | Same as `std::vector` move assignment |

- Growth can sometimes happen in place (when the container's block is at the end of the region),
  and then addresses do not change. That is not promised; write code as if "growth invalidates
  everything".
- When an element moves, the child data it owns usually stays put: the container header is rebuilt
  at the new position and still points at the original block. This is also an implementation detail,
  like small-string optimization in `std::vector<std::string>`; do not rely on it.
- `XSet`/`XMap` lookups are O(log n) and inserts and erases O(n); compare them with
  `std::flat_set`/`std::flat_map`, not the node-based `std::set`/`std::map`.
- To build an `XSet`/`XMap` from input that is already sorted by key with no duplicates (a
  `std::map`, a sorted `std::vector`, a range or iterator pair), call `assign_sorted(range)`: it
  replaces the content with one exact-size block and no lookups, and a contiguous range of the
  container's own element type is copied in one go. Input out of order is checked only when
  `XBUFFER_CHECK_SORTED` is 1 (the default in builds without `NDEBUG` and with `XBUFFER_HARDENED=1`),
  which throws `XErrc::invalid_argument` and leaves the container unchanged; otherwise lookups on
  the result miss.

**Buffer operations affect the whole region.** The epoch is a counter on the buffer object;
proxies (`XRef`) compare it on access. After the storage or the `XBuffer<T>` object moves, or
`relayout()`, they re-resolve; after the content is replaced (a reload, `reset()`, `clone_into` with
the buffer as the destination, a key delta) they are stale: take `root()` again (section 3.5).

| Operation | Root and region address | References, spans, iterators into the payload | Epoch |
| --- | --- | --- | --- |
| Automatic growth triggered by container operations; explicit `grow()` within current storage | Unchanged (extends within the reservation or slot) | Invalidated only per the table above | Unchanged |
| Explicit `grow()` past a movable slot (section 3.4) | Changes: moves to new storage | All invalidated | +1 |
| `save_verified`, `save_verified_into`, `save_compact` | Unchanged (only shrinks the logical length) | Valid | Unchanged |
| `XReceiver::reload`, `reset()` | Unchanged (mapping reused); a movable slot that cannot hold the new content switches storage (section 3.4) | All invalidated; proxies are stale (take `root()` again) | +1 |
| `relayout()` (section 4.4) | Unchanged (rewritten in place) | All invalidated; proxies (`XRef`, nested ones too) stay valid and re-resolve | +1 (unchanged when nothing is shed or the call is refused) |
| `src.clone_into(dst)` | dst unchanged (mapping reused); a movable-slot dst that cannot hold it switches storage (section 3.4) | Everything previously in dst invalidated, dst's proxies are stale (take `root()` again); `src` unaffected | dst +1 (unchanged when a self-copy is rejected) |
| `clone()` | The result is a new buffer with the same storage kind as the source (movable slot or address-stable) | Source unaffected | New buffer starts at 0 |
| `XBuffer<T>::load`, `XReceiver::load` | The result is a new buffer | Other buffers unaffected | New buffer starts at 0 |
| `XBuffer<T>` move construction, move assignment, `swap` | Unchanged; storage moves with the object | Still valid, but now belong to the other object | Both +1 |
| Destruction | Released | All invalidated | n/a |

- A proxy compares the version on every access and re-resolves only when it changed. When
  handling several events from one packet, **pin once per packet**: one `edit()` scope around the
  packet, with plain references inside it, instead of a proxy access per event (no operations that
  move or reload the buffer inside the scope).
- The payload contains no absolute addresses, so between any two operations the region's bytes can
  be copied elsewhere as a whole and used there (that is what save and load do); but the copy is a
  new buffer and references at the old address do not point into it.

### 3.3 What you can and cannot change

You can: write any field; make variable-length changes, that is, add, remove and change strings,
arrays, sets and maps; reuse free blocks; keep modifying after receiving (`load`, `XReceiver`) and send
again.

Three things you cannot do; they are limits of this kind of data structure:

1. **You cannot change the schema.** Adding, removing, reordering or changing any field makes old
   wires rejected (section 7). Update the type definition on both ends together.
2. **One buffer is used by one thread at a time.** The library does not lock, and reading also
   updates the buffer's own bookkeeping, so all use of one buffer, reads included, happens on one
   thread at a time (section 3.6). Several processes reading and writing one buffer through shared
   memory at the same time is not supported.
3. **Ownership is a tree.** Each block belongs to exactly one container header: two containers
   cannot share child data, objects cannot reference each other, and there are no cycles. Raw
   pointers and references are rejected at compile time (section 2); to express a graph, store
   element indices or IDs (for example a `std::uint32_t` index, or an `XMap` key). Copy assignment
   is a deep copy; move assignment within one buffer transfers ownership. **Do not move-assign a
   container into a container in its own subtree, or the other way round**: Release builds do not
   check this, and the result is undefined behavior.

### 3.4 Storage: VM, pinned slot, movable slot

When a buffer is created (`create`, `load`, a receiver's `load`) the storage is chosen from the
parameters (the low-level `storage_kind()`, section 11, reports it):

| Storage | Chosen when | Address |
| --- | --- | --- |
| VM (`XStorageKind::Vm`) | With an `XBufferPool`; `with_storage(XStorage::Pinned)`; Automatic with a limit above `SLOT_MAX`; initial size above `SLOT_MAX` | Fixed for the whole lifetime |
| Pinned slot (`PinnedSlot`) | Limit not above `SLOT_MAX` (any growth policy) | Fixed for the whole lifetime |
| Movable slot (`MovableSlot`) | Everything else: Explicit growth (the default), a larger limit, an initial size that fits a slot | Changes only at the explicit points below |

- `SLOT_MAX` defaults to 256 KiB − 64 B and can be changed at compile time with
  `XBUFFER_SLOT_MAX_BYTES` (a power of two; 0 disables slots). Slots come from a slab inside the
  library, in power-of-two classes, so small messages no longer reserve a range of virtual address
  space per buffer; creating and destroying a slot takes no system call.
- A movable slot moves at these points: `grow()` past the current slot moves to a larger slot
  (past `SLOT_MAX` it moves to VM and is pinned from then on); a reload (`XReceiver::reload`)
  switches storage first when the incoming content does not fit (without copying the old
  content); `set_growth_policy(XGrowPolicy::Automatic)` first moves to VM, because automatic growth
  happens inside container operations, where moving is impossible.
- After a move, previously obtained plain references, element pointers and borrowed spans are all
  invalid. Proxies (`root()`) re-resolve; or take `plain_root()` again. When `address_stable()` is
  true the buffer never moves; write `with_storage(XStorage::Pinned)` when you need an address that
  never changes.
- Automatic growth, container operations, `save*`, `shrink_to_fit` and `reset()` never move.
- Do not call `grow()` from a host callback of the same buffer (`new_handler`, the predicate of
  `stable_erase_if`).
- Released slots stay in the process for the next buffer to reuse (zeroed before being exposed
  again) and count toward resident memory like a pool; `trim_slot_storage()` drops the pages of
  free slots and `slot_storage_stats()` reports usage (storage tuning, section 9). The pages of free
  slots are kept up to `XBUFFER_SLOT_RETAIN_BYTES` (64 MiB by default) and discarded above it.
- The slot free list, the host free list and the owner lookup each have a per-thread cache. When
  GCC targets MinGW/Cygwin, TLS is emulated (emutls) and caches may be freed before destructors
  run at thread exit, so on those targets the caches are off and everything uses the global
  structures (`XBUFFER_THREAD_CACHES` defaults to 0 there and to 1 elsewhere; Clang targeting
  MinGW uses native TLS and keeps the caches).
- A default-constructed (or moved-from) `XBuffer<T>` has no storage and can go straight to
  `XReceiver::reload`, or to a key delta in `XReceiver::apply_delta`: it gets its storage as the
  receiver's `load` would, from the receiver's `MaximumCapacity` (limit, growth policy, pool,
  storage kind), and a wire or key delta above that limit is refused with `capacity_exceeded`. From
  then on the buffer has its own limit, which later reloads keep.

### 3.5 Buffers that move: proxies, field accessors, pinned scopes

A buffer created with `relocating()` first reserves 1 MiB and moves to a larger reservation when
that is used up, so plain references can dangle. There are two safe ways to access it:

```cpp
struct Unit { std::uint32_t id; std::int32_t hp; XString name; XVector<std::int32_t> items; };
XBUFFER_RECORD(Unit, id, hp, name, items)
struct View { std::uint64_t tick; XVector<Unit> units; };
XBUFFER_RECORD(View, tick, units)

auto world = XBuffer<View>::create(4096, relocating());
auto v = world.root();                     // XRef<View>
auto u = v.units().emplace_back();         // XRef<Unit>; the buffer may move, u stays valid
u.id() = 7;
u.hp() -= 3;
u.name() = "unit-7";
u.items().push_back(42);
std::int32_t hp = u.hp();                  // read: converts to a value
for (auto x : v.units()) total += x.hp();  // iterators are proxies too
if (!world.ok()) { /* world.error(): reason for the first failure */ }

world.edit([&](View& w) {                  // pinned scope: plain references, as fast as a plain struct
    for (Unit& x : w.units) x.hp -= dmg;
});
```

- **Proxy (`XRef<T>`)**: returned by `root()` and `reset()`.
  It remembers the buffer's control block and a path (root offset; container + index; map + key),
  compares a version number on every access, and stays valid when the buffer moves (including when
  the `XBuffer<T>` object itself is moved), after `relayout()` and after a delta that is not a key delta;
  after the buffer is destroyed or its content is replaced (`reset`, a reload, `clone_into` with this
  buffer as the destination, a key delta) it becomes stale: reads give value-initialized results and
  writes return false.
  A write through a stale proxy of a buffer that still exists also records `stale` in that buffer,
  which then refuses to send until `clear_error()`. Take `root()` again after the content is replaced.
- **Field accessors**: `XBUFFER_RECORD` / `XBUFFER_RECORD_DERIVED` generate a member function of the
  same name for each listed field that returns the field's proxy; when the bases also have field
  lists, derived records get accessors for the base fields too. When a field name equals one of
  the proxy's own functions (`get`, `set`, `field`, `member`, `valid`, `error`) the proxy's function
  wins; use `field<&T::m>()` for that field. Proxies of C array fields have `size()`, subscripts and
  iterators; out of range gives an empty proxy. Accessors are ordinary member functions with no
  reflection or exceptions, and work on MSVC and in no-exception builds.
- **Failures do not throw or crash**: an allocating operation that cannot be done has no effect,
  returns false (or an empty proxy), and records the first error in the buffer (`error()`:
  `capacity_exceeded`, `out_of_storage`, `borrowed`, `stale`, `out_of_range`, `invalid_argument`); later allocating
  operations fail immediately and the buffer refuses to send until `clear_error()`.
- **Pinned scope** `edit(f)` / `read(f)`: f gets plain references and runs as fast as a plain
  struct. The buffer does not move inside the scope (operations that would need to move fail and
  record `borrowed`). `edit(f, expected_growth)` makes room for that many bytes before the scope
  opens, on every kind of storage, because a buffer that may move cannot move inside the scope and an
  Explicit buffer does not grow inside it: pass the most the batch can add. Containers keep their own invalidation rules (table above, same as
  `std::vector`): after growth or erasure, earlier references must not be used, and reclaimed blocks
  may be reused by another container right away. When compiled with `XBUFFER_PIN_QUARANTINE=1`
  (the default with `XBUFFER_HARDENED=1`), reclaimed blocks are reused only after the scope ends, so
  invalidated references still read the old content; in those builds the save, delta and clone calls
  refuse inside any pin scope with `borrowed`: save, send and clone after the scope returns
  (section 3.6). f must not return a pointer, reference, `string_view` or
  `span` (checked at compile time). Use it on hot paths and to hand data to existing code that takes
  `T&`.
- `plain_root()` is an unprotected plain reference that dangles when the buffer moves. Use it only
  on storage that never moves (pinned slot, VM, Pinned), or not at all.

### 3.6 Threads: one thread per buffer

In 2.0.0 a buffer is used by one thread at a time. The library does not lock, and reading is not
free of side effects inside the buffer: a proxy creates the buffer's control block on first use, a
`read()` or `edit()` scope counts its borrows, and `save_delta_into` with `touched_only` updates the
touch log.

- One buffer, together with its proxies (`XRef`), delta baselines and `edit()` / `read()` scopes,
  is used by one thread at a time. Every call counts as use, reads included: `root()`,
  `plain_root()`, `read()`, `edit()`, the `save_*` calls and `save_delta_into`.
- Another thread can take a buffer over when the hand-over synchronizes (a mutex, a queue, a thread
  join); after that the first thread no longer uses it.
- To send one state to many connections, save it once and share the bytes: `save_verified` and
  `save_verified_into` write a copy the caller owns, which any number of threads can read and send.
  A shared-delta publisher (`xsync::XSyncPublisher`) and its tables are also used from one thread.
- Different buffers can be used on different threads at the same time; the process-wide structures
  behind them (slot storage, the owner lookup, the control-block pool) lock internally. One
  `XBufferPool` and one `XReceiver` can be shared by several threads, each loading into its own
  buffer.
- With `XBUFFER_HARDENED=1` or `XBUFFER_PIN_QUARANTINE=1`, save, send and clone outside pin scopes.
  Blocks freed inside a scope rejoin the free directory only when it ends, so an image, delta or clone
  made inside one would not be exactly covered by live blocks and holes, and full-tier receivers would
  reject it. These builds therefore refuse `save_verified`, `save_verified_into`, `save_delta`,
  `save_delta_into` (both overloads), `clone`, `clone_into` and their `try_*` forms inside any
  `edit()` or `read()` scope, whether or not a block was freed: the call throws `XException` with
  `XErrc::borrowed` (without exceptions the fatal handler runs; the `try_*` forms return the
  error), the buffer is not changed, no failure is recorded on it and an output string is left
  empty. An exception that leaves `f` is recorded by `edit()` like any failure inside the scope
  (section 3.5), so catch it
  there or, better, save after the scope returns; a delta stream simply continues with the next
  call. `save_compact` writes a new layout and works inside a scope. A save, delta or copy that is
  needed inside the scope can be asked for as a scoped checkpoint (experimental, section 9). Default
  builds are not affected.

Several threads reading one buffer at the same time is not supported in 2.0.0.

## 4. Saving and loading

```cpp
std::string wire = buf.save_verified();

auto in = XBuffer<Profile>::load(wire, cap);            // full validation first
std::int32_t id = in.root().id();                       // a proxy read gives a value
in.read([](const Profile& r) { print(r.name.view()); });   // read plain members inside a pinned scope
```

- A wire is the buffer's image: a 40-byte header, then the payload with its free blocks (a sparse
  wire has an extent table after the header; see [WIRE_FORMAT.md](WIRE_FORMAT.md) section 3). By
  default (`XWireEmission::automatic`) a buffer whose free blocks are at least 512 bytes and an
  eighth of the image (after many edits) is sent as its compact wire (`save_compact`, below):
  the same contents, laid out afresh, faster to send and receive than the churned image. Spare
  capacity counts too: a vector that grew to at least 1 KiB of capacity and then shrank to a
  quarter of it or less (`pop_back`, `erase`, `resize`, `clear`, `stable_erase_if`, a shorter
  assign) is remembered by its buffer (up to 8 of them, on the host only), and its spare is
  added to the free bytes for this choice. From 16 KiB of image the choice also reads the
  containers held directly in the root object (its members and the records it holds by value,
  not the containers inside container elements): `push_back` doubles capacity, so a freshly built
  message can be up to half spare, and the spare beyond the slack the compact wire keeps (an
  eighth of each vector plus one element) counts as well. Below 16 KiB the image copy stays in
  L1 and is faster than the compact walk, so a small message is sent as its image whatever its
  spare. Any other buffer is sent as its image; only the
  bodies of free blocks in runs that are "at least 4 KiB long and made of free blocks of at least
  1 KiB" are skipped (for example the hole left by deleting many records at once), and the rest
  is copied in one go.
  `XSaveOptions{.emission = XWireEmission::free_runs}` always sends the image, and
  `XSaveOptions{.emission = XWireEmission::dense}` forces a full copy of it.
- A fourth emission, `XWireEmission::zero_runs`, is an experimental sender option (section 9). The
  receiver needs no setting and accepts every wire kind.
- To make the wire smaller, use `save_compact()` (or `save_compact_into(out)`): it walks the object
  graph in validation order and writes a compact wire (no holes) directly, without a temporary
  buffer, and leaves the source buffer unchanged. By default containers (except strings) with at
  least 8 elements get size/8+1 elements of slack, so the receiver does not have to move them as
  soon as it modifies them. Read-only or archiving receivers pass `XCompactOptions{.slack_div = 0}`:
  capacity equals length and the wire is smallest, but the receiver must move any container the
  first time it grows it.
- **Snapshots of state with nested containers: use `save_compact_into`.** The automatic emission
  counts the spare capacity of the containers held directly in the root object and of the vectors
  it remembers shrinking, not of containers inside container elements. In a state such as order
  books (an `XVector<Book>`, each book an `XVector<Level>` per side, each level an
  `XVector<Order>` queue) the dead bytes are mostly that uncounted spare, so `save_verified` and
  `save_verified_into` send the whole image: 20.9 MB in `bench/hft`, against 13.5 MB for
  `save_compact_into` with the default slack. Write late-join snapshots and checkpoints of such
  state with `save_compact_into`; a receiver on a trusted link reloads it with
  `XReceiver<XLink::from_server>::reload` (section 8). Measured on 2.0.0 (2026-12-03), a cold late
  join was ready in 16.4 ms with the compact wire against 37.1 ms with the image on a cloud Xeon
  VM. On Apple M4 memory bandwidth hides most of the difference (cold 2.78 against 2.93 ms; into
  a warm buffer the image was faster, 0.84 against 1.12 ms), which leaves the compact wire as the
  default that holds up on both machines.
- When forwarding received data to a third party (for example a server forwarding client A's uplink
  message to client B), rebuild it with `save_compact` before sending; do not `load` and then
  `save_verified` directly: the latter carries whatever bytes A wrote into holes and container
  slack to B unchanged. The rules and what `save_compact` does not cover are in
  [DEPLOYMENT.md](DEPLOYMENT.md) section 4.2.
- To assemble one message from several pieces of existing state without assigning them into a
  draft first, `save_compact_into` has a composing overload (experimental, section 9).
- Validation on load covers: header and version, schema identity, the free directory and its free
  blocks, a full graph walk from the root, and "live blocks + free blocks exactly tile the used area". If any check fails it throws
  `XException` and the root is never published. To avoid exceptions call `try_load`; see
  section 6.1.
- A loaded buffer can be modified and saved again; free space from before the save comes along in the
  image (the free blocks and their directory) and keeps being reused.
- `load` makes a new buffer each time and always runs the full check. A receiver that reuses one
  buffer per connection, or that serves a trusted link, uses `XReceiver` (section 8): it picks the
  check for the link and reloads in place.

### 4.1 Whole-buffer copies in one process: `clone()` / `clone_into()`

When you need an independent copy in the same process (forking state, rollback, continuing to edit
after a snapshot), there is no need to go through a wire:

```cpp
auto snapshot = buf.clone();        // a new XBuffer<Profile>: size, maximum_capacity, growth policy, pool and storage kind same as buf
buf.clone_into(scratch);            // reuses scratch's mapping and address, like a reload
```

- Copies the used area once (free blocks included) and carries typed root access and schema binding along;
  no wire is produced and nothing is validated (the source is a buffer this process is using). The
  copy is fully independent of the source; the same edits afterwards give the same bytes, and
  `save_verified` output is identical too.
- After `clone_into(dst)`, root references, element pointers, `string_view`s and spans into dst's
  old content are all invalid and dst's epoch is incremented; proxies of dst taken before are stale
  (take `root()` again). dst's address, `maximum_capacity` and growth policy are unchanged, and its size becomes
  the source's (not above dst's limit).
- Failures: `clone_into(dst)` with dst as its own source throws `XException` and changes nothing;
  a source whose used area exceeds dst's `maximum_capacity` throws `XBadAlloc`; any failure other
  than self-copy leaves dst as an empty arena without a root, as when a reload fails, after which
  you can `clone_into` or `reset()` again. A failed `clone()` never changes the source.
- Detailed semantics are in [BUFFER_REUSE.md](BUFFER_REUSE.md).

### 4.2 Design conventions: which costs come from the contract

Two conventions are prerequisites for whole-region relocation (K0) and "what is sent is the arena
bytes" (K3, K5). Their cost falls on a few kinds of operations, and the contract will not change to
remove it. Below are the causes and what users can do.

**Convention one: one arena per buffer, with its own free blocks.** Free space is recorded in the
buffer's own payload (a directory block and the free blocks themselves) and travels with the image, so
after a whole-region move or send, further edits do not degrade (K5) and nothing depends on
process-global allocator state. The cost is that metadata is spread per buffer: the first edit of a
buffer that has gone cold reads its header and directory from memory.

- Remedies: keep buffers long-lived and reuse them message by message (`XReceiver::reload` /
  `reset()`, see [BUFFER_REUSE.md](BUFFER_REUSE.md)), so the mapping stays in place; concentrate
  mergeable edits on a few buffers.
- When you know which buffers are about to be edited while the data for the edit is still on its way
  (for example a battle result is being received and decoded), call `prefetch_for_update()` on those
  buffers first. It only issues non-blocking cache prefetches (owner map entry, owner word, arena
  header) and changes no content or
  allocation decision; the cold-metadata misses then overlap with receiving instead of being waited
  for one by one during the edit.
- **Many hot structures on one thread: one buffer per shard, not one per structure.** When one
  thread updates many small structures at a high rate (an order book per instrument, updated on
  every market data event), keep them in one buffer that the thread owns, with containers or an
  index-linked pool inside it. VM-backed buffers start on aligned reservations, so the root object
  and arena header of every buffer sit at the same offset modulo 2 MiB and compete for the same
  cache sets. With the 64 books of the `bench/hft` window in 64 buffers all 64 roots did, and
  callgrind's cache simulation counted 2.1 last-level misses per event, against none with all books
  in one buffer. Measured on 2.0.0 (2026-12-03) against a hand-written pool, one buffer per book
  took 1.74x (pool layout in each buffer) and 2.19x (nested containers) the pool's time on a cloud
  Xeon VM, and 1.69x and 1.77x on Apple M4; the same layouts with all books in one buffer took 1.00x
  and 1.39x (cloud), 0.84x and 1.29x (M4). Per-entity buffers ([GAME_SERVER_ARCHITECTURE.md](GAME_SERVER_ARCHITECTURE.md)
  section 2) remain the choice for entities that are saved, migrated or synced on their own and
  edited a few times per tick.

**Convention two: container slack is part of the payload.** Slack is sent with the wire like any
other bytes, and bytes newly exposed by growth must be zeroed first (uninitialized bytes must never
be sent). So the library does not reserve extra on your behalf: the first `assign` or copy
assignment into an empty container allocates only the length (later growth doubles), and
`save_compact` with `slack_div = 0` also makes capacity equal length. The cost is that when a
received message is edited on the receiver, the first growth of a container must allocate, move the
elements and zero the newly exposed part; every new message starts over.

- When the final size is known, call `reserve` on the `XVector` / `XString` first to allocate once
  instead of doubling several times.
- When sending to a receiver that edits, use the default slack of `save_compact` (`slack_div = 8`:
  containers (except strings) with at least 8 elements get size/8+1), so the receiver's first insert
  does not move; read-only or archiving receivers use `slack_div = 0` for the smallest wire.
- When sending state across machines, keep the default emission (section 4): a churned buffer goes
  out compact with slack kept for the receiver's edits. `XWireEmission::zero_runs` (section 9) keeps
  the churned image and is slower there.
- When the receiver reuses buffers, after a reload growth within the previously used range is
  4 KiB at a time (section 3), with zeroing done on demand.

Neither convention affects correctness or the wire format; the remedies above change only
performance, not semantics or the set of accepted wires.

### 4.3 Delta sync: send only the changed bytes

When the receiver already holds a copy, `xbuffer_delta.hpp` (included by the main header) sends only the
changed payload bytes and the receiver patches its copy in place; afterwards both payloads are
byte-identical. Usage, format, checks and guarantees: [DELTA_SYNC.md](DELTA_SYNC.md); a complete loop:
`examples/delta_sync.cpp`.

```cpp
XDeltaBaseline base;                                   // sender: one per receiver; the first delta is a key delta
if (world.save_delta_into(d, base); !d.empty()) send(d);

XReceiver<XLink::from_server> rx(maximum_capacity(1 << 20));   // receiver; held is an XBuffer<View>
XDeltaCursor cursor;
if (XStatus r = rx.apply_delta(held, d, cursor); !r) ask_for_key_delta();
```

- A delta that does not match the copy's version (loss, reordering, restart) returns
  `delta_base_mismatch` and changes nothing; the sender calls `base.reset()` and sends a key delta.
- The copy is read-only; to send changes back, use deltas in the other direction.
- Both ends work in one generation (the handshake answered `same` for the root type): the same
  version, or versions of one add-only family, which take the same deltas (section 7).
- A buffer that sent `touched_only` deltas and will send none again (a replica's handed to a new
  primary) calls `stop_delta_tracking()` (experimental, section 9): its touch log goes, so its
  updates record no touches again; a later delta from it is one after a lost touch (a copy baseline
  compares the whole payload, a `touches` baseline sends a key delta).
- For a viewport onto a shared world, shared deltas (format XS 2.0) are written per record: the
  server encodes each changed entity once per tick, every connection that sees it gets the same
  bytes, and the client writes each record in place through `XReceiver<L>::apply_sync`. The
  receiving side is part of the stable scope; the library's sender (the viewport publisher) is an
  add-on (section 9). Usage, format and checks: [SHARED_DELTA.md](SHARED_DELTA.md); a complete loop:
  `examples/shared_delta.cpp`.

### 4.4 A sender that edits in place for a long time: `relayout()`

A buffer that is edited in place tick after tick never gives bytes back: freed blocks become holes
and grown vectors keep their doubled capacity, so `used_end` drifts to two or more times the size of
its compact image. The automatic emission (section 4) sends the compact image when that pays, but
every path that pays per used byte keeps paying: a delta's comparison, key deltas, a `touches`
baseline's runs over whole containers, `clone()`, and the memory of every replica, which holds the
sender's layout. `relayout()` rewrites the content in place as the image `save_compact` writes
(the same values, preorder blocks, no holes, short strings inline, vectors with the slack of
`XCompactOptions{}`); `relayout_advised()` says when it pays. Call them between ticks, after
the tick's sends:

```cpp
// The sender's tick: edit, send to every receiver, then
if (world.relayout_advised()) (void)world.relayout();   // XBuffer<World>
```

- `relayout_advised()` is true when `used_end` is at least twice the used size of the last
  relayout of this content (or of the image a relayout would write, measured with one walk on the
  first call after the content changed hands: `create`, `reset`, a load, reload or `clone_into`, a
  move or `swap`). Afterwards it is a compare and a few loads. Under steady churn it fires a few
  times early on and then rarely; content that grows to twice its size triggers one relayout
  (which also drops the doubled capacity). After a known large shrink (a cleared inventory) call
  `relayout()` directly.
- After a relayout every plain reference, pointer, `span` and `string_view` into the payload is
  invalid and the epoch advances. `root()` (as a proxy) and proxies of fields and elements stay
  valid and re-resolve. The address, logical length, committed pages, growth policy and the root's
  type and fingerprint stay.
- Each delta stream from the buffer sends one larger delta next: a copy baseline compares the
  whole payload (about the size of a key delta), a `touches` baseline sends a key delta.
- **Only for content this process edits.** Never call it on a replica that applies deltas: the
  next delta assumes the replica's bytes are the sender's (section 4.3). A replica takes the
  compact layout when its sender relayouts.
- **Not for spare capacity kept on purpose, nor for content replaced every tick.** The hint counts
  spare capacity as waste: a buffer laid out once with `reserve()` so that its containers never
  move is advised at once, and the relayout gives the reserve back, after which the containers
  move again as they grow (with `touched_only`, touch a container that moved where it is now,
  docs/DELTA_SYNC.md section 1). A buffer whose content is replaced before each send (a load or
  `swap` of a received wire) is compact already: the hint measures each new content once (about
  2,000 instructions for the SLG demo's player) and never fires. Leave the call out in both cases.
- It returns `XStatus`: ok also when the image would not be smaller (nothing changes then). It is
  refused, with nothing changed and nothing recorded, inside a pin scope (`borrowed`), on a buffer
  with a recorded failure (that `error()`), without a verified root of `T` (`no_root`), when the
  storage fails (`out_of_storage`) or the image's scratch cannot be allocated
  (`host_allocation_failed`; in no-exception builds, a failing host allocation for the `std::string`
  scratch terminates as the standard library does, see section 6.2). The scratch is the thread's and
  is kept up to 256 KiB.
- Cost (Character fixture, GCC 16): 0.5 us for 8 KB of used bytes, 9.7 us for 129 KB. Under
  steady churn with relayouts as advised, the instructions per tick of a delta compare fall 13-26%
  and of a `touches` delta up to 35% (more for larger content), and the sender's and the replicas'
  `used_end` by 28-42%.

## 5. Constraints you must follow

| Constraint | Consequence if broken |
| --- | --- |
| Memory allocated by hand through the low-level interface (section 11) that is not reachable from the root must be freed before `save_verified` | The saved wire fails validation on load (the tiling check fails) |
| One buffer, with its proxies, baselines and scopes, is used by one thread at a time, reads included (section 3.6) | Data race, undefined behavior: a buffer can stay pinned for good (later growth fails with `borrowed`), and a proxy can outlive its buffer |
| With `XBUFFER_HARDENED=1` or `XBUFFER_PIN_QUARANTINE=1`, nothing is saved, sent or cloned inside a pin scope (`edit`, `read`; section 3.6); `save_compact` is allowed | The call is refused with `borrowed` (the buffer is unchanged, nothing is recorded on it) |
| Never move-assign a container into a container in its own subtree (or the other way round, section 3.3) | Undefined behavior in Release builds |
| The buffer outlives the plain references and borrowed spans taken from it | Dangling access |
| All translation units in one executable use the same header version, compile options and toolchain | Inconsistent layout or schema identity; two XBuffer versions in one linked image are refused by the configuration check (next row) |
| All translation units of one executable or shared library set the `XBUFFER_` hardening switches, `XBUFFER_CHECK_UPLINK`, `XBUFFER_USE_PMR`, `XBUFFER_NO_EXCEPTIONS`, `XBUFFER_THREAD_CACHES` and the storage sizes (`XBUFFER_SLOT_MAX_BYTES` and the others in `xbuffer_config.hpp`) the same way (the CMake option `XBUFFER_HARDENED` does this for every target that links XBuffer), and include the same XBuffer version (`xbuffer_version.hpp`: major, minor, patch and prerelease) | The program does not link: a duplicate symbol `XBUFFER_CONFIG_MISMATCH__...` (GCC, Clang on Linux and Android; with LTO the assembler reports it already defined) or `LNK2038` (MSVC, clang-cl, which compare the macro text; a version mismatch names `XBUFFER_VERSION`). On Apple it aborts before `main` with "XBuffer configuration mismatch" (the message also names different XBuffer versions). The `NDEBUG`-dependent checks are exempt, so debug and release units may link together; `-DXBUFFER_NO_CONFIG_CHECK=1` turns the check off |
| Before receiving untrusted input, limit the wire length, `maximum_capacity` and the number of concurrent buffers | Even a single valid wire can use a lot of memory |
| 64-bit little-endian platforms only, with 8-bit bytes and IEEE 754 `float` and `double` (32-bit Android builds are not supported) | `static_assert` at compile time on other platforms (section 2.3) |
| On Apple deployment targets below macOS 14 / iOS 17 (tvOS 17, watchOS 10), `XBUFFER_USE_PMR` automatically defaults to `0` (header-only `XMemoryResource` without `<memory_resource>`); forcing `-DXBUFFER_USE_PMR=1` on those older targets requires `std::pmr` symbols absent from the older system libc++ | `#error` at compile time if `-DXBUFFER_USE_PMR=1` is forced on older Apple deployment targets |

### 5.1 Limits

| Limit | Value | When it is exceeded |
| --- | --- | --- |
| One payload (one buffer) | 2 GiB - 8 bytes (offsets are 32-bit) | `XBadAlloc` with `capacity_exceeded` when the buffer is created or an allocation would pass it. Split larger data across several buffers |
| `maximum_capacity` | Default 64 MiB (`XBUFFER_DEFAULT_MAXIMUM_CAPACITY`) or the initial length if larger; at most the payload limit | An allocation past it fails with `capacity_exceeded` (plain references throw `XBadAlloc`; proxies return false and record the code). A received wire that declares more is rejected before anything is reserved |
| Elements in one `XVector`, `XSet` or `XMap` | `max_size()` = (2 GiB - 16 bytes) / `sizeof(T)`, and what fits in `maximum_capacity` | `capacity_exceeded` |
| Growth by `push_back` / `insert` | Capacity doubles; when the doubled block does not fit, the operation fails rather than taking a smaller block. One container grown this way reaches about half of `maximum_capacity` (64 MiB: an `XVector<std::int64_t>` stops at 4,194,304 elements, 32 MiB) | `capacity_exceeded`. Call `reserve(n)` first to fill more of the buffer |
| `XString` length | Less than 2 GiB - 8 bytes; up to 10 bytes are stored inside the 12-byte header | `capacity_exceeded` |
| `XString` contents | Any bytes: there is no UTF-8 check and NUL bytes are allowed. Strings compare as unsigned bytes, so UTF-8 text sorts by code point | Not checked |
| Floating-point keys (`XSet<float>`, `XMap<double, V>`, ...) | NaN is refused: it compares false with every key, so it has no place in the sorted order. -0.0 and +0.0 are the same key, as in `std::set`. Infinities are ordinary keys | Inserting NaN inserts nothing: plain references throw `XException` with `invalid_argument`; proxies return false (batch `insert`: 0) and record `invalid_argument` |
| Alignment | Wire types and the root of every buffer: at most 8. Elements of containers in a local root that is never sent may be over-aligned | Compile error that names the rule (`alignas(16)` and SIMD vector members: use `alignas(8)` or a `float v[4]` array) |
| Members in one field list | `XBUFFER_RECORD` / `XBUFFER_RECORD_DERIVED` list at most 256 members (Clang's fold-expression nesting limit; GCC accepts up to 342) | Compile error. Group members into nested records |
| Recursive types | Not supported: a record cannot hold a container of itself, directly or through other records | Compile error when the record is used in a buffer |
| VM-backed buffers alive at once, Linux | About 32,700 per process: each takes 2 of the default `vm.max_map_count` of 65,530 mappings | Creating one more fails with `out_of_storage`. Buffers on slots do not count (small Explicit buffers and small `relocating(max)` buffers, section 3.4); or raise `vm.max_map_count` |

## 6. Error handling

- All library errors are `XException` (derived from `std::runtime_error`); running out of space is
  its subclass `XBadAlloc`. Every `XException` carries an error code: `e.code()` returns an `XErrc`
  (`xbuffer_error.hpp`, for example `bad_magic`, `schema_mismatch`, `invalid_payload`,
  `capacity_exceeded`; `to_string(code)` gives the name).
- Space: `capacity_exceeded` means the request passes `maximum_capacity`, the payload limit or a
  container's `max_size()`, and growing the buffer cannot help (section 5.1). `out_of_storage` means
  the space is below those limits but was not available: an Explicit buffer is full (create it
  larger or use Automatic growth), or the operating system refused the memory.

### 6.1 Non-throwing receive entry points

Every receive entry point has a non-throwing version that returns `XResult<T>` (a value or
`XError{code, message}`) or `XStatus`. Validation is exactly the same as in the throwing version; on
failure the error code and text are what the throwing version would throw, and the buffer is left
in the same state (empty, without a root, after a failed reload).

```cpp
auto in = XBuffer<Profile>::try_load(wire, cap);         // XResult<XBuffer<Profile>>
if (!in) { log(to_string(in.code()), in.error().message); return; }
in->read([](const Profile& r) { print(r.name.view()); });

if (XStatus s = rx.reload(held, wire); !s) drop(s.error());   // XReceiver (section 8): never throws
```

`XBuffer<T>::load` and `try_load` take the wire as a `std::string`, a `std::string_view` or a byte
span (`XByteView`); every `XReceiver` entry returns `XStatus` or `XResult`. There are also
non-throwing lifecycle entries `try_create`, `try_clone` and `try_clone_into`, and non-throwing emit
entries `try_save_verified*`, `try_save_compact*`, `try_save_delta*` and
`XDeltaBaseline::try_key_delta*`. `XResult::value()` throws when there is no value (in no-exception builds it calls the
fatal handler). `*r` / `r->` do not check in release builds; builds without `NDEBUG` (and
`XBUFFER_HARDENED=1` builds) call the fatal handler when there is no value. `r.error()` on a result
with a value is an empty `XError` (code `ok`, no message), so logging it unconditionally is safe.

### 6.2 No-exception builds (`-fno-exceptions`, MSVC `/EHs-c-`)

The whole library can be used with exceptions disabled, for client engines that do not enable them.
It detects `__cpp_exceptions` / `_CPPUNWIND`; `-DXBUFFER_NO_EXCEPTIONS=1` forces it. RTTI is not
required.

- The lifecycle, receive and emit paths (`try_create`, `try_load`, `try_clone`, `try_clone_into`,
  `try_save_verified*`, `try_save_compact*`, `try_save_delta*`, `XDeltaBaseline::try_key_delta*`,
  `relayout`, every `XReceiver` entry, `grow`) return the first failure up the call chain without
  throwing or calling the fatal handler. The same wire gives the same result and the same error text
  in builds with and without exceptions (`tools/no_exceptions_differential.sh` compares 200,000 mutated
  wires one by one).
- Mutations inside `buf.edit(...)` and `buf.root()` proxies run under `SoftFailScope`: arena
  allocation failures leave the failing operation without effect and record the code in `buf.error()`
  (`buf.ok() == false`) instead of aborting. Pass `expected_growth` to `edit()` before multi-step
  mutations.
- Other failures (bare `plain_root()` writes that run out of space, `plain_root()` with no root,
  calling throwing `save_*` entries on invalid state, ...) have no caller to return to; they call
  the fatal handler and then `abort()`. That includes `save_verified_into`, `save_compact_into` and
  `save_delta_into` on a buffer with a recorded failure (`!buf.ok()`): with exceptions they throw,
  without them they call the fatal handler instead of writing an empty wire; clients send with the
  `try_save_*` entries and check the `XStatus`. Engines plug in their own crash reporting with
  `set_fatal_handler(fn)`; `fn(XErrc, const char*)` must not return. Without a handler the code and
  the message are written to `stderr` before the abort.
- A failing host `operator new` terminates as the standard library does without exceptions.
- One internal fallback that recovers from `XBadAlloc` when exceptions are on remains fatal when they
  are off: the whole-block copy in container copy assignment (with exceptions it falls back to
  element-by-element copy). Clients that mutate inside `edit()` / proxies or use `try_*` entries are
  not affected.
- When an allocation fails during a library container modification, the original logical content is
  kept, but capacity and allocator accounting are not necessarily rolled back. Multi-step business
  operations are not transactions.

## 7. Schema changes

The wire header carries the schema identity, and a reader rejects a wire whose identity differs from
its type. One change keeps the identity: a field added in bytes the previous version reserved with
`XSpare<N>`, declared with `XBUFFER_SCHEMA_FAMILY`; old and new programs then read each other's data as
it is, in both directions. Any other change (removing, reordering, renaming or retyping a field, a
field outside reserved bytes) is a new generation and needs both ends updated together: the handshake
refuses a peer of another generation, and stored data of an older one loads through a lineage, an
add-on (section 9, [SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md)). Pin shared types with
`XBUFFER_PIN_SCHEMA` ([SCHEMA_PINS.md](SCHEMA_PINS.md)) so a compiler that lays one out differently
fails to compile.

## 8. Core guarantees and API stability

From **2.0.0**, the first public stable release of XBuffer V2, incompatible wire or API changes come
only in a new major version, and every release of one major version reads the wires of every other
release of it ([RELEASING.md section 1.1](RELEASING.md#11-compatibility-policy)); the pre-public internal
iterations (`internal-3.x` and `internal-4.x`) and the 2.0.0 previews before it promised no cross-version
source API or wire compatibility. ABI stability (mixing versions in
one executable) is never promised: a program whose translation units include two XBuffer versions is
refused by the configuration check (section 5). K0–K10 are the core guarantees; later versions must not regress
them, and CHANGELOG names any renamed interface with its replacement. The
tests behind each are in [STABILITY_TESTS.md](STABILITY_TESTS.md).

The stable interface is what the guarantees name: `XBuffer<T>` with the member list below, the
containers (`XString`, `XVector`, `XSet`, `XMap`), `XOptional`, `XVariant`, the `XRef` proxies and
their field accessors, the record, schema-name and pin macros, `XReceiver<XLink>`, `XView`, `XCheck`,
`XStatus`, `XResult`, `XErrc` and the exceptions, `maximum_capacity`, `relocating`, `XGrowPolicy`,
`XSaveOptions` (automatic, dense, free_runs), `XCompactOptions`, the deltas (`XDeltaBaseline`,
`XDeltaCursor`), `apply_sync` and the shared-delta wire, `XSpare`, `XBUFFER_SCHEMA_FAMILY`, the
handshake functions and the version macros. Add-ons (section 9) are experimental; the low-level
interface (section 11) carries no promise.

`XBuffer<T>` members:

| Group | Members |
| --- | --- |
| Create | `create(initial = 4096)`, `create(initial, cap)`, `try_create(...)` (both forms); default construction (an empty buffer for `XReceiver::reload`), move, `swap` |
| Limits | `maximum_capacity()`, `growth_policy()`, `set_growth_policy(p)`, `grow(extra)`, `shrink_to_fit()`, `get_size()`, `address_stable()`, `prefetch_for_update()`; at namespace scope `maximum_capacity(bytes)` and `relocating(maximum)` (with `.with_growth`; `.with_pool` and `.with_storage` are storage tuning, section 9), type `MaximumCapacity` |
| Access | `root()`, `edit(f, expected_growth = 0)`, `read(f)`, `plain_root()`, `reset()`, `has_root()` |
| Errors | `ok()`, `error()`, `clear_error()` |
| Send | `save_verified(options)`, `save_verified_into(out, options)`, `try_save_verified`, `try_save_verified_into`; `save_compact(options)`, `save_compact_into(out, options)`, `try_save_compact`, `try_save_compact_into` |
| Receive into a new buffer | static `load(data, cap)` (throws) and `try_load(data, cap)` (`XResult<XBuffer<T>>`), both with the full check |
| Deltas | `save_delta_into` (string and span), `save_delta`, their `try_` forms, `touch`, `touch_set` |
| Copies and layout | `clone()`, `clone_into(dst)`, `try_clone()`, `try_clone_into(dst)`, `relayout()`, `relayout_advised()` |

`XReceiver<L>`: the constructor from a capacity, `maximum_capacity()`, `reload(XBuffer<T>&, wire)`,
`load<T>(wire)` (`XResult<XBuffer<T>>`), `view<T>(wire)`, `apply_delta(XBuffer<T>&, delta, cursor)`
and `apply_sync(...)`. The receiver's capacity describes every buffer it gives storage to: `load`,
and a `reload` or key delta into a buffer without storage (default constructed or moved from); a
buffer that has storage is bounded by its own limit.

| # | Guarantee | Interface / mechanism |
| --- | --- | --- |
| K0 | Relocatable: the payload has no absolute addresses, so after any modification the whole region can be copied to any address, process or machine and used there | Compile-time admission (`is_byte_copy_safe_v`) rejects raw pointers, member pointers, references and vtables; container heads hold relative offsets |
| K1 | Schemas are plain C++ aggregates, no IDL; C++26 reflection or a C++20 field list, with identical wire bytes | `XBUFFER_RECORD`, `XBUFFER_RECORD_DERIVED`, `XBUFFER_REGISTER_SCHEMA_NAME`, the containers |
| K2 | Objects are built and modified in place in the arena, including variable-length changes, with free-block reuse | `XBuffer<T>::create`, `root()`, `edit` / `read`, the containers, `maximum_capacity`, `XGrowPolicy` |
| K3 | What is sent is a copy owned by the caller; the sender keeps modifying | `save_verified`, `save_compact` |
| K4 | Receive checks in three tiers (below); the full tier rejects truncation, out-of-bounds, overlap, incomplete tiling, invalid values and schema mismatch, deltas included; one ASan fuzz round with no findings before every release | `XReceiver`, `XBuffer<T>::load`, `apply_delta` |
| K5 | A received buffer is modified and sent again; free space travels in the image (the free directory and the free blocks) | Same as K3, K4 |
| K6 | Schema fingerprints must match exactly; versions of one add-only family share one fingerprint (K10) | Wire header `schema_hash` |
| K7 | The same object representation on every verified compiler and platform | `XBUFFER_PIN_SCHEMA`; library signature baselines in `tools/sigs/`; the cross-compiler wire corpus |
| K8 | Clients (Windows, iOS, Android) build as C++20 with their native compilers and use the same library and wire as servers ([CLIENT_TARGETS.md](CLIENT_TARGETS.md)) | Field-list backend; `tools/native_targets.sh` |
| K9 | Native delta sync: whole-state deltas (format 2.0) and shared viewport deltas (XS 2.0), checked at the link's tier and fuzzed before release | `save_delta_into`, `apply_delta`, `apply_sync` ([DELTA_SYNC.md](DELTA_SYNC.md), [SHARED_DELTA.md](SHARED_DELTA.md)) |
| K10 | Versions of one add-only family interoperate without conversion, in both directions; a peer of another generation is refused at connect time | `XSpare`, `XBUFFER_SCHEMA_FAMILY`, `make_schema_hello`, `accept_schema_hello`, `read_schema_ack` ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md)) |

**Version macros** (`xbuffer_version.hpp`, included by every library header; no CMake needed): the
version of the headers a translation unit sees, for code that has to work with more than one release.

| Macro | Value |
| --- | --- |
| `XBUFFER_VERSION_MAJOR`, `XBUFFER_VERSION_MINOR`, `XBUFFER_VERSION_PATCH` | Integers, usable in `#if` |
| `XBUFFER_VERSION_PRERELEASE` | String literal: the prerelease (for example `"rc.1"`), `""` for a stable release |
| `XBUFFER_VERSION_STRING` | String literal: the content of the `XBUFFER_VERSION` file (for example `"2.1.0-rc.1"`) |
| `XBUFFER_VERSION_AT_LEAST(major, minor, patch)` | `1` when the headers are at least that version; compares major, minor and patch only, so a prerelease of X.Y.Z answers like X.Y.Z |

```cpp
#include "xbuffer.hpp"
#if XBUFFER_VERSION_AT_LEAST(2, 1, 0)
// use an interface added in 2.1.0
#endif
```

The unit that moves is the whole region (container heads cannot be copied on their own). A buffer moves
only at explicit points (receive, reload, `clone_into`, `relayout()`, `grow()` past a movable slot);
proxies follow it.

Receive checks have three tiers, chosen by the link a `XReceiver` serves (`xbuffer_receiver.hpp`):

| Tier | Default for | What it checks | What you can do after receiving |
| --- | --- | --- | --- |
| Trusted | Server to server, server to client, your own saved files | Wire header admission (fingerprint, limit, root offset) and the image bounds (extent table, total length); skips the graph walk and delta check-table maintenance | Read and write directly |
| Bounds | Client to server (`view`) | Wire header admission as above; one walk of the container headers from the root: every block inside the payload and aligned, size not above capacity, heap strings NUL-terminated, inline strings at most 10 bytes, bools only 0 or 1, total element bytes walked not above the payload size. Does not check block overlap, tiling, set/map key order or padding bytes | Read-only in place (`XView<T>`, const access only), no copy |
| Full | When modifying data sent by clients in place; can be turned on explicitly on any link | Full graph structure validation | Read and write in place, send again |

The trusted tier assumes the sender is your own service from the same build and the link has TLS or
mTLS or is on an internal network; it is not an entry point for untrusted input. Debug and sanitizer
builds still run full validation in the trusted tier. Data sent by clients is untrusted input: the
bounds tier only guarantees that reads stay in bounds, and the data is used read-only; to modify it
in place, use the full tier. A deployment whose clients are also its own code over a protected link
can build with `-DXBUFFER_CHECK_UPLINK=0`, so that the client link defaults to the trusted tier too
(receiving an SLG uplink order takes 9.6% fewer instructions); do not build a server that faces
outside clients that way.

```cpp
#include "xbuffer_receiver.hpp"

// Receivers are built per connection type, and the type decides the tier; there is no global switch and no trusted member on the buffer.
XReceiver<XLink::from_server> rx(maximum_capacity(16 << 20));   // client receiving from the server
XBuffer<Profile> held;                              // empty until the first reload
XStatus st = rx.reload(held, wire);                 // trusted tier: check the header, copy (the free directory comes along), no graph walk
XStatus full = rx.reload<XCheck::full>(held, wire); // explicit full validation on the same link
auto fresh = rx.load<Profile>(wire);                // XResult<XBuffer<Profile>>: a new buffer (a new mapping each time; use reload on hot paths)
XDeltaCursor cur;                                   // which delta stream held follows
XStatus d = rx.apply_delta(held, delta, cur);       // trusted-tier delta: checks only format, stream and version, block and hole bounds

XReceiver<XLink::from_client> up(maximum_capacity(64 << 10));   // server receiving from a client
if (auto v = up.view<Order>(wire)) {                // bounds tier: read-only in place, no copy
    const Order& o = v->root();                     // const access only; writes do not compile
    apply_order(world, o);                          // read the fields you need and write them into the server's own state
}
(void)up.reload(state, wire);                       // keeping and modifying a client's whole data (state: XBuffer<Profile>): full tier only; XCheck::admit does not compile
```

Preconditions of `view`: the wire is dense (no extent table; wires under 4 KiB are always dense, send
larger ones with `XSaveOptions{XWireEmission::dense}`), the bytes start on an 8-byte boundary, and
they are not changed or freed until you are done with the view. Sparse wires and misaligned bytes
return `XErrc::invalid_argument`. Bounds-tier results may be garbage (for example when two containers
share a block, or set keys are out of order and lookups miss), but no const access reads outside the
wire; since blocks may overlap, the walk is capped in total by the payload size, so a small message
cannot make the walk revisit the same large block over and over. On trusted links `view` defaults to
the trusted tier (only the wire header and that the root is inside the payload are checked); you can
also write `view<T, XCheck::bounds>` explicitly. With `XBUFFER_FORCE_FULL_CHECK=1`, `view` also runs
full validation on a copy and rejects whatever the full tier rejects.

The trusted tier accepts any V2 wire (every `save_verified` emission, `save_compact`), and as with the
full tier the result can be read and written in place and sent again. The trusted tier for deltas does
not build or maintain a check table (docs/DELTA_SYNC.md section 3); if the same cursor later switches
to the full tier, the first full delta validates the whole buffer once and rebuilds the check table.
`XBUFFER_FORCE_FULL_CHECK=1` makes the trusted tier run full validation: this is the default in builds
without `NDEBUG` and in ASan and TSan builds, and release builds can turn it on by hand for stress
tests or staged rollouts.

Preconditions: the receiver sets `maximum_capacity` (limits in [DEPLOYMENT.md](DEPLOYMENT.md)
section 5). No tier checks content: a well-formed message with changed field values is accepted.
K7 covers only toolchains that ran the checks ([CLIENT_TARGETS.md](CLIENT_TARGETS.md)).

The add-ons of section 9 are experimental: they may change or go in any 2.x release, and the
guarantees above do not cover them.

The low-level interface (section 11) carries no promise: `XUntypedBuffer`, `XBufferCore` and
everything reached through `raw()` (the members that take the root type as a template argument,
the unverified load, `unsafe_*`, the allocator, free-table, diagnostic and statistics members) may
change in any release, including a patch release.

## 9. Add-ons (experimental)

Each add-on has its own header or option and its own page; none of them is needed by the main line
above. They are experimental: they may change or go in any 2.x release (section 8).

| Add-on | Header or interface | Page |
| --- | --- | --- |
| Viewport publisher: the sender side of shared deltas | `xbuffer_shared_publisher.hpp` (the `xsync` classes) | [SHARED_DELTA.md](SHARED_DELTA.md) |
| Stored data of older generations, and the freeze tool | `xbuffer_evolution.hpp` (lineage, `evolve`, `evolve_load_verified`), `xbuffer_schema_freeze.hpp` | [SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md) |
| Fixed-size messages, sent as their own bytes | `xbuffer_fixed_message.hpp` | [FIXED_MESSAGE.md](FIXED_MESSAGE.md) |
| JSON diagnostics | `xbuffer_dump.hpp` | below |
| Storage tuning | `XBufferPool`, `XStorage`, `SLOT_MAX`, `trim_slot_storage()`, `slot_storage_stats()`, and on `XBuffer<T>`: `reserved_bytes()`, `accessible_bytes()`, `reclaim_tail_pages()`, `prefault()` | below, section 3.4 |
| Two sender options | `XWireEmission::zero_runs`; the composing `save_compact_into(out, options, xassign(...)...)` | below |
| Compact wires into caller storage | `save_compact_into(std::span<char>, options, xassign(...)...)`, `save_compact_at(out, offset, options, xassign(...)...)` and their `try_` forms | below, [BUFFER_REUSE.md](BUFFER_REUSE.md) |
| Scoped checkpoints (builds with pin quarantine) | `XSaveOptions::scoped_checkpoint`, `XDeltaOptions::scoped_checkpoint`, `try_checkpoint()`, `try_checkpoint_into(dst)` | below, [DELTA_SYNC.md](DELTA_SYNC.md), [BUFFER_REUSE.md](BUFFER_REUSE.md) |
| Shared-delta receive on a worker | `xsync::XSyncStreamState`, `xsync::XSyncScratch`, `XReceiver::apply_sync(msg, state, target, scratch)`, `try_reserve_operations` (also on an `XSyncCursor`), `XSyncStreamState::unbind()` | [SHARED_DELTA.md](SHARED_DELTA.md) section 1 |
| Viewport publisher additions | `xsync::XSyncSparse` with `erase(id)`, `xsync::XSyncTrackedDirtyTable` (`published_changes`), `xsync::XSyncConn<>`, the slot-aware `release(pub, cold, i, slot)`, a publication's retry and `abandon_publication(pub)`, `XSyncPublisher::interrupted()` | [SHARED_DELTA.md](SHARED_DELTA.md) |
| Id index: 64-bit ids to pool positions, in the buffer | `XIdIndex` (`xbuffer_id_index.hpp`, part of `xbuffer.hpp`) | below |
| Shared memory publication: one writer process, readers on the same machine | `XShmPublisher`, `XShmReader` (`xbuffer_shm_publish.hpp`, Linux and Apple systems) | below |
| Ending delta tracking of a buffer | `stop_delta_tracking()` on `XBuffer<T>` | section 4.3 |

**Viewport publisher.** The server encodes each changed entity once per tick and every connection
that sees it gets the same bytes; receiving them (`XReceiver::apply_sync`, section 4.3) is stable.
Usage and the target interface: [SHARED_DELTA.md](SHARED_DELTA.md); a complete loop:
`examples/shared_delta.cpp`.

**Viewport publisher additions.** Image tables take any 32-bit entity ID with `XSyncSparse`
(`erase(id)` reclaims a despawned entity's storage, under the precondition stated on the page);
`XSyncConn<>` serves root-only and fixed-table subscriptions; `XSyncTrackedDirtyTable` lists the
entities that produced a change body this tick for an interest manager. A dirty table's publication
that throws is retried, or given up with `abandon_publication(pub)`: the entities not yet sent go
out with the table's next publish, and an entity whose source keeps failing holds back no other.
`XSyncPublisher::interrupted()` says whether a publish that threw left such a publication; when it
did not (the copy of the range threw), the range is passed again. Keep a range until `publish`
returns: a retry that threw may not have taken it.

**Shared-delta receive on a worker.** A receiver that applies many streams keeps one
`XSyncStreamState` per replica and one `XSyncScratch` per worker, and passes both to the
four-argument `apply_sync`; `try_reserve_operations(n)` prepares the full check for messages of up
to `n` operations before the first one arrives. The three-argument form with `XSyncCursor` stays
the stable one and takes its target at any address. With `XBUFFER_SYNC_CHECKS` (on without `NDEBUG`)
the four-argument form refuses a state used with a target other than the one its stream was applied
to (a state copied or moved with its target needs nothing; `unbind()` covers a target moved on its
own): [SHARED_DELTA.md](SHARED_DELTA.md), "Receiving many streams on a worker".

**Stored data of older generations.** Add-only versions of one family need no conversion (K10).
Data saved by an older generation converts once on load through a lineage, and the freeze tool
writes the field list of a generation that is about to change: [SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md).

**Fixed-size messages.** A type with only scalars, enums, arrays and records made of them, no arena
container and no implicit padding needs no arena, root or wire header: it is sent and received as
its own bytes, one record or a batch, with no copy on the receiving side:
[FIXED_MESSAGE.md](FIXED_MESSAGE.md).

**JSON diagnostics.** For human-readable logging and offline wire inspection, with field lists or
reflection, with or without exceptions:

```cpp
#include "xbuffer_dump.hpp"

std::string json = to_json(profile, XDumpOptions{.indent = 2, .max_elements = 16});
std::string hdr  = dump_wire_header_json(wire);   // safe 40-byte header summary without touching payload
```

`to_json` formats scalars, enums (underlying integer), `XString` (JSON-escaped), `XVector`, `XSet`,
`XMap`, `XOptional`, `XVariant`, fixed arrays and nested/derived records; non-finite floats serialize
as `null`. `dump_json_into` appends into a caller-owned `std::string`.

**Storage tuning.** Small messages with Explicit growth (the default) land on slots (section 3.4)
and need no system call per buffer. A VM-backed buffer (Automatic growth with a large limit)
reserves and releases its own mapping, which costs microseconds per message; such senders and
receivers share an `XBufferPool` so a destroyed mapping is reused by the next message:

```cpp
// At most 16 free mappings; each reserves cap_bytes rounded up to whole pages.
XBufferPool pool({16, 16 * (cap_bytes + (64u << 10)), 64u << 20});
const auto cap = maximum_capacity(cap_bytes).with_pool(pool);

auto in = XBuffer<Msg>::load(wire, cap);   // still fully validated
// ... use in; when it goes out of scope the mapping returns to the pool instead of the OS
```

The pool only reuses mappings (zeroed before being exposed again); it skips no validation and does
not change the wire. It matches on the exact `maximum_capacity`, so use the same limit for the same
kind of message. Free mappings still hold address space and touched pages: the three `Limits`
(block count, reserved bytes, accessible bytes) cap how much is kept, and `pool.clear()` releases
everything. A mapping reserves its maximum capacity rounded up to whole pages (`reserved_bytes()`),
so a reserved-bytes limit of exactly n x `cap_bytes` keeps only n - 1 mappings.
`trim_slot_storage()` and `slot_storage_stats()` manage the slots of section 3.4;
`with_storage(XStorage::Pinned)` asks for an address that never changes; `accessible_bytes()` and
`reclaim_tail_pages()` report and give back the committed pages of one buffer.

**Prefault before a latency-critical period.** The OS supplies a page of a buffer's storage on its
first write: a minor page fault. A long-running state service (an order book replica, a game world)
pays those faults during the session, on the updates that first write fresh pages (new pool records,
a pool or level array growing into unused space), and a takeover's copy pays one per page of its new
buffer. `buf.prefault()` makes every page of the buffer's current storage resident and writable
beforehand, without changing a byte, the size, the limit or the address. It covers the size `create`
and `grow()` gave (with the containers' reservations inside it), not the growth limit. On Linux it is
one `madvise(MADV_POPULATE_WRITE)` (kernel 5.14 and later); elsewhere, or when that call fails, an
atomic "or 0" on one byte of each page (one write fault each). It works on VM and slot storage (a
small slot buffer gains little) and can be called again (after a `grow()`, say); it takes
milliseconds and is not for a hot path. For a state service:

1. Before the open, create the buffer and reserve its containers to the sizes of the worst day (pools,
   level arrays, `XIdIndex::reserve`), then call `prefault()`.
2. On Linux, build the service with `XBUFFER_RETIRE_DISCARD_BYTES=0`. By default the library gives the
   whole pages of a retired block of 16 KiB or more (a vector that outgrew its block) back to the OS,
   and they fault again when the block is reused. The switch is part of the configuration check
   (section 5), so the whole program uses one value; its default does not change.
3. To promote a replica, create a standby buffer with the replica's size and limit before the open,
   `prefault()` it, and at the takeover call `replica.clone_into(standby)` instead of
   `replica.clone()`. [`examples/trading`](../examples/trading/trading_state.cpp) does all three but
   the build switch; [`demo/trading`](../demo/trading/README.md) does all three between processes.

What it saves depends on what a page fault costs on the platform. In the trading bench
(`bench/hft/README.md`, `--l6`: ten minutes of Nasdaq ITCH into a 64 MiB state), on a cloud x86_64
VM (4 KiB pages, about 2 us a fault) `prefault()` took the window's faults from 5,825 to 429 (0 with
the switch of item 2 at 0), 15 to 16 ms of faulted updates, and the takeover copy from 24.9 ms
(`clone()`) to 7.2 ms. On an Apple M4 (16 KiB pages; record only) it took the faults from 1,339 to 0,
about 2 ms over the ten minutes, and the takeover from 2.6 to 1.4 ms. Instructions per update are
unchanged. The price is the whole storage resident from the open (28 to 39 MiB more peak RSS there)
and the call itself (2 to 19 ms there). The longest stall left, up to about 0.1 ms on the M4, is a
pool's copy when it outgrows its reservation, which only a larger reservation per book removes.

**Sender options.** `XSaveOptions{.emission = XWireEmission::zero_runs}` (also for
`save_verified_into`) skips all-zero runs of at least 64 bytes (container slack, holes, zero
fields); the receiver fills zeros at the original offsets and the loaded payload is byte-identical
to a dense wire. The output string has the stored size, not the image's: a new string starts from
a sampled reservation, the encoder measures the whole image and reserves once more at the measured
size if the sample was short, and a reused string that holds the wire keeps its capacity. If the
reservation fails, the previous content of the output is left as it was. It costs one extra scan
when sending, falls back to dense under 4 KiB or when the
saving is less than max(256 B, 1/16 of the payload), and never compacts a churned buffer: after
churn, send plus trusted receive took 1.0–9.5 times zpp::bits's time where the default took
0.32–0.60, and its wire was up to 8 times the default's
([PERFORMANCE.md section 2](PERFORMANCE.md#2-where-the-lead-holds)). Use it only on an uncompressed
link where a buffer as filled holds much zeroed spare and bytes matter more than time.

The composing overload of `save_compact_into` writes one message from several pieces of existing
state without assigning them into the draft first:

```cpp
auto& msg = req.plain_root();               // req: XBuffer<BattleMsg> on storage that never moves; the draft
msg.battle_id = id;                         // scalars are set directly as usual
req.save_compact_into(out, {}, xassign(msg.attacker, att), xassign(msg.defender, def));
```

The wire equals the result of `msg.attacker = att; msg.defender = def;` followed by
`save_compact_into` (both tight and default slack), but the draft, `att` and `def` are unchanged and
nothing is allocated in the draft. Each target is a member subobject or array element of the root
object (any depth, scalars allowed), not an element inside a container; targets must not overlap; a
source has the same type as its target and may live in any buffer, or be another part of the draft
(all sources are read with their values from before the call); a source containing containers must
be a valid object in some buffer, which the sender does not validate. Implicit padding bytes of a
target are written as 0. An assignment needs both a source and a target. Breaking a rule or
exceeding the wire limit throws `XException` (`invalid_argument` for a rule) and leaves `out` empty.
The string object and its characters must not meet the draft, an assignment descriptor or a source;
builds with `XBUFFER_SAVE_SELF_CHECK` (part of `XBUFFER_HARDENED`) refuse such an output with
`invalid_state` and leave it as it was, other builds check it against the draft only.

**Compact wires into caller storage.** `save_compact_into(std::span<char>, options, assignments...)`
writes the compact wire into a caller's packet slot and returns its length: a wire longer than the
span leaves the span as it was and returns the length it needs (an empty span asks for it).
`save_compact_at(out, offset, options, assignments...)` writes it at `offset` of a string, after the
bytes already there (`offset == out.size()` appends), reads its inputs before the string grows,
and returns its length. Both write the bytes the string form writes after the same assignments,
under the same rules; an output that meets the draft, an assignment descriptor or a source is
refused (`invalid_state`) and left as it was, and a failed offset form keeps the bytes before
`offset` and leaves no partial wire after it. The `try_` forms return the error in every build. An
untyped buffer names the root (`save_compact_at<Msg>`). Usage: [BUFFER_REUSE.md](BUFFER_REUSE.md).

**Scoped checkpoints.** With `XBUFFER_HARDENED=1` or `XBUFFER_PIN_QUARANTINE=1` the save, delta and
clone calls refuse inside a pin scope (section 3.6). A checkpoint is allowed there: pass
`{.scoped_checkpoint = true}` in `XSaveOptions` to `save_verified`, `save_verified_into` or their
`try_` forms, or in `XDeltaOptions` to `save_delta` / `save_delta_into` (both overloads), or call
`try_checkpoint()` / `try_checkpoint_into(dst)` for an independent buffer. The output is the buffer
as the scope will leave it: the blocks the scope freed so far are free in it (exactly as they will
be after the scope closes), while the buffer itself keeps them untouched until then, and the edit
goes on. A dense or otherwise unchanged image whose free directory needs neither to move nor to grow
is written straight into a reused output that holds it; anything else (a new or larger directory, a
sparse or compact emission, an output too small) is saved from a temporary copy of the buffer, and a
delta encodes from such a copy whenever blocks are held (its cost: [DELTA_SYNC.md](DELTA_SYNC.md)
section 5). The
buffer is not changed by any of them. Every failure is returned by the `try_` forms, without
exceptions too: no room for the free directory the image needs (`capacity_exceeded`, as the same
save after the scope would report), the copy's storage or an owner record the save registers
(`out_of_storage`). In builds without pin
quarantine the option changes nothing and `try_checkpoint` / `try_checkpoint_into` copy as
`try_clone` / `try_clone_into`. `save_compact` needs no option: it walks the live objects.

**Id index.** `XIdIndex` maps 64-bit ids (an exchange's order numbers) to positions in a pool
the record keeps (an `XVector` of orders, or positions the program packs itself, such as
`book << 24 | slot`). It lives in the buffer next to the pool, so a replica, a late joiner and a
clone have it as they arrive, with no rebuild:

```cpp
struct Order { std::uint64_t id; std::int64_t price; std::uint32_t qty; std::uint32_t flags; };
struct Book  { XVector<Order> pool; XIdIndex index; };
XBUFFER_RECORD(Order, id, price, qty, flags)
XBUFFER_RECORD(Book, pool, index)

buf.edit([&](Book& b) {
    // The id stored at a position; any position must be safe (see below).
    auto key_of = [&](std::uint32_t pos) { return pos < b.pool.size() ? b.pool[pos].id : XIdIndex::no_id; };
    b.index.reserve(300'000, key_of);                // before the open: no growth during the day
    b.index.insert(id, pos, key_of);                 // the id must be absent
    std::uint32_t at = b.index.find(id, key_of);     // XIdIndex::npos when absent
    std::uint32_t was = b.index.erase(id, key_of);   // its position, or npos
});
```

Several books can share one index, with positions the program packs (`book << 24 | slot`). A
lookup that knows its book filters the others out: find's `key_of` returns `XIdIndex::no_id` (an
id the index never holds) for another book's position, and erase searches through `holds(pos, id)`.
Erase's own `key_of` still reads every book, since the entries it moves back can be any book's:

```cpp
struct Shelf { XVector<Order> pool; /* the book's levels */ };
struct Market { XVector<Shelf> books; XIdIndex index; };

buf.edit([&](Market& m) {
    auto key_of = [&](std::uint32_t r) {                 // any book (erase moves entries of all)
        return m.books[r >> 24].pool[r & 0xffffff].id;   // checks of r left out: see below
    };
    auto key_in = [&](std::uint32_t book) {              // one book: one comparison for the others
        return [&, book](std::uint32_t r) { return (r >> 24) == book ? key_of(r) : XIdIndex::no_id; };
    };
    std::uint32_t at = m.index.find(id, key_in(book));
    std::uint32_t was = m.index.erase(id, key_of, [&](std::uint32_t r, std::uint64_t x) {
        return (r >> 24) == book && key_of(r) == x;
    });
});
```

- **What it holds.** Positions only (4 bytes an entry): a probe compares the id through
  `key_of(pos)`, which reads it from the pool record. Open addressing with linear probing and
  backward-shift deletion (no tombstones): an insert writes one entry, an erase a run of them.
  `size()` is the ids held, `capacity()` the table length.
- **Size it before the busy hours.** `reserve(n, key_of)` makes the table at least
  `bit_ceil(ceil(n / 0.6))` entries, so n ids stay at or below 0.6 load (283,000 ids take 2^19
  entries, 2 MiB); the ids it holds are placed again (`key_of` is not called on an empty index).
  Past 7/8 load an `insert` doubles the table and places every id again, a stall of milliseconds
  for a large table; `try_insert` never grows and returns false instead.
- **`key_of` takes any position.** The index trusts nothing of its bytes: the table length comes
  from the vector (a length that is not a power of two uses the largest power of two below it, and
  a table of fewer than 2 entries holds nothing), a probe takes at most that many steps, and the
  counter is never used as an index. So any received bytes are safe to use, but an entry may name
  any position, and `key_of` must answer for it (`pos < b.pool.size() ? ... : XIdIndex::no_id`; a
  program whose content is its own may leave the checks out). Content from a link that is not
  trusted is rebuilt locally: `rebuild(pool_size, key_of, live)` places every position for which
  `live(pos)` holds.
- **`no_id`.** The id `~0ull` (`XIdIndex::no_id`) cannot be an id of yours (an order number): the
  index never holds it, `find` of it returns `npos`, and `insert` asserts (in debug builds) that the
  id is not it. That makes it the filter's answer for a position that cannot hold the id. Only
  `find`'s `key_of` and erase's `holds` may filter; erase's `key_of` must not, since it places the
  entries that move back by their ids (a filtered one corrupts the table).
- **Deltas.** The index touches what it writes (one entry and the counter for an insert, the run
  that moved for an erase, the whole table for a growth), so `touched_only` deltas
  ([DELTA_SYNC.md](DELTA_SYNC.md)) carry it without touches of yours; the pool records you change
  are yours to touch as always. Compact saves keep the whole table (its length is the table size).
- **The hash is part of the wire.** The home entry of an id is the top bits of
  `id * 0x9e3779b97f4a7c15`; both ends must use the same function or every lookup misses. The
  wire signature names it (`xidindex[h:fib64]`), so a record of the same layout is another type,
  and a later hash function will be another type (`XIdIndex2`), which the handshake refuses.
- **Not included.** Ids other than 64-bit integers, stored keys or values, and access from more
  than one thread (the buffer's rule, section 3.6). Use it from `edit()` or `plain_root()`: a
  field proxy (section 3.5) reaches its fields, not its operations.

**Shared memory publication.** `xbuffer_shm_publish.hpp` (not part of `xbuffer.hpp`) lets one
writer process publish a buffer's state to reader processes on the same machine, such as the
strategy, risk and monitoring processes that read the order book a replica keeps. The writer saves
the state's compact wire into one of K slots of a shared memory region and then points the
region's `latest` at it. A reader reads the latest complete publication in place, with no copy,
while it holds a lease on it, or copies it into a buffer of its own. Linux and Apple systems (POSIX
shared memory): `XBUFFER_SHM_PUBLISH` is 1 there, and 0 elsewhere (Windows, Android), where the
header declares nothing else. [`examples/trading`](../examples/trading/trading_state.cpp) runs it
with `XIdIndex` in a trading state service: a primary, a replica that publishes, a strategy that
reads under a lease and a late joiner. [`demo/trading`](../demo/trading/README.md) runs them as
processes, with the region's writer changing at each takeover.

```cpp
#include "xbuffer_shm_publish.hpp"

// The writer, one per region: a replica, after the deltas of each period (10 ms or more).
auto pub = XShmPublisher<Book>::create("book", XShmOptions{.slots = 3, .readers = 64,
                                                           .slot_capacity = 32u << 20});
XResult<XShmPublication> p = pub->publish(buf);  // p->published is false when skipped
pub->reap();                                     // on a timer (100 ms): readers that died

// A reader, in another process.
auto rd = XShmReader<Book>::open("book");        // refused if Book's type or schema differs
rd->read([&](const XView<Book>& v) { use(v->pool.size()); });  // in place, under a lease
rd->copy_into(mine);                             // the latest into an XBuffer<Book> of its own
```

- **The writer never waits.** A publication takes a slot that is not the latest and whose
  generation no reader leases. When readers lease every other slot, it is skipped
  (`published` false, counted by `skipped()`) and the next one tries again. With K slots, K - 1
  leases on older publications held at once make a skip, so a lease read should read what it
  needs and return; a reader that keeps a state for long copies it.
- **What each side costs.** A publication is one compact save of the whole state into the slot
  (`save_compact_into`), so it suits periods of 10 ms or more: bench/shm/README.md has the numbers
  for a 17 MB order book. A lease read checks the wire's framing (`XCheck::admit`, no walk of the
  object graph) and reads the bytes where they are; a copy read copies the whole wire, and copies
  again when the writer took the slot meanwhile (the slot's generation changed).
- **Checks.** Opening compares the region's magic, layout version, root type id and schema hash
  with T's, as the handshake does: a reader, or a writer that takes over, of another type or
  another schema of the same root is refused. The members of one add-only family
  ([SCHEMA_EVOLUTION.md](SCHEMA_EVOLUTION.md)) share the first version's schema hash, so they open
  each other's regions, as they pass each other's handshake; a newer field reads 0 in what an older
  writer published. Reads check the framing only, for the processes of one machine that trust the
  writer; the bytes a slot holds are clamped to its capacity.
- **Failures.** A writer that dies in the middle of a write leaves that slot's generation odd and
  `latest` on the previous complete publication, which readers go on reading. A new writer takes
  the region over with `XShmPublisher<T>::open(name)` once the old writer's process is gone
  (refused while it runs) and goes on from the publication count in the region; the state it
  publishes is its own (a replica's, or the latest publication copied with `copy_into`). A reader
  that dies holding a lease is cleared by `reap()`, which the writer also calls when it finds no
  slot; the next reader that opens reuses a dead reader's entry. A process is dead when
  `kill(pid, 0)` says so: a pid that another process takes within the check period counts as
  alive until that process exits. Only an entry's owner writes its lease, so a dead reader's
  lease keeps its slot until the entry is freed or taken.
- **One thread, one process, one PID namespace.** An `XShmReader` is used by one thread at a time,
  and only in the process that opened it: a child forked with it would write the parent's lease.
  The writer and its readers run in one PID namespace (one container), since a reader's life is
  judged by its pid.
- **Limits.** One writer per region; the slot capacity is fixed at `create` (a larger state is
  `capacity_exceeded`); a name is at most 30 characters on macOS; the region stays until
  `XShmPublisher<T>::remove(name)` (`shm_unlink`), and `create` refuses a name that exists.
  Each slot holds the whole state: a slot that takes only the deltas since its last publication
  is not done yet.

## 10. Performance numbers

Numbers, methods and limits are in [PERFORMANCE.md](PERFORMANCE.md). When quoting one, also state the
machine, the workload and the adapter style.

## 11. Low-level interface

`XBuffer<T>` is a typed layer over the untyped class `XUntypedBuffer` (which derives from
`XBufferCore`), with the same object layout and no data of its own. The library's own tests,
benchmarks and tools use the untyped class directly: `b.raw()` returns it (`XUntypedBuffer&`, const
and non-const), and `XBuffer<T>(std::move(u))` wraps one again (an explicit constructor). An
`XBuffer<T>` does not convert to either class otherwise.

Nothing reached this way is covered by section 8. Names, signatures and behaviour may change in any
release, including a patch release, and the documents other than this section do not describe it
except where they say so. What it holds, for orientation:

- Members that take the root type as a template argument: `make<T>()`, `root<T>()` (a plain
  reference), `ref<T>()` (a proxy), `save_verified<T>()`, `load_verified<T>()` /
  `try_load_verified<T>()`, `reload_verified<T>()` / `try_reload_verified<T>()`,
  `apply_delta_verified<T>()`, `relayout<T>()` and `build<T>(f)` (a pin scope for a root under
  construction).
- Unverified access for bytes the caller already trusts: `load_unverified(wire)`,
  `unsafe_root<T>()`, `unsafe_has_root<T>()`. Such a buffer refuses `root<T>()` and `ref<T>()`, and
  a clone of it stays unverified.
- Receiving straight into the final arena: `begin_verified_reload<T>(used, extents)` returns a
  token; the caller writes `image_bytes()` and `extent_bytes()` and `finish()` validates
  ([BUFFER_REUSE.md](BUFFER_REUSE.md)).
- The allocator, free-table, statistics and diagnostic members (`allocator<T>()`, `arena()`,
  `epoch()`, `storage_kind()`, `get_address()`, `free_block_count()`, ...).
- The `XReceiver` overloads that take an `XUntypedBuffer&`, and `XReceiver::load_untyped<T>`.

Application code uses `XBuffer<T>` and `XReceiver`.

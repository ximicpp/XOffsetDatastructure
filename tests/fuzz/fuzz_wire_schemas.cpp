// libFuzzer target over five more schemas (G5 multi-schema): fixed arrays,
// enums and std::byte blobs; nested maps with string keys and record values;
// three-level nested vectors with bool/float; optional values (XOptional of a
// scalar, a bool, a string, a record with containers and a vector, and a
// vector of optionals); one-of values (XVariant of records, scalars, an enum
// and a std::array with a reserve, in a vector and in an XOptional; a fuzzed
// index is empty, an alternative or unknown, and an unknown one is kept as
// opaque bytes). The first input byte picks the schema, the rest is the wire. There is no spec oracle for these schemas, so
// the check is differential: if the wire framing is valid, typed load, raw
// validation and verified receive must agree; if it is not, typed load must
// reject. An accepted wire must re-save byte-identically, and after an edit
// must re-save to a wire that loads again and re-saves identically.
//
// Built three times: as the fuzzer; with XOFFSET_FUZZ_SEED_MAIN as
// fuzz_wire_schemas_seeds, which writes a seed corpus; and without libFuzzer,
// linked with replay_main.cpp, as fuzz_wire_schemas_replay (any compiler).
#include "v2_fuzz_core.hpp"

#include <array>
#include <filesystem>

namespace ms {
enum class Color : std::uint8_t { red, green, blue };
struct Cell {
    Color color{};
    std::uint8_t reserved[3]{};
    std::int32_t value{};
};
struct Fixed {
    std::uint64_t arr[3]{};
    Cell cells[2]{};
    xo::XVector<Cell> grid;
    xo::XSet<std::int16_t> marks;
    xo::XVector<std::byte> blob;
};

struct Inner {
    xo::XString name;
    xo::XSet<std::uint32_t> tags;
    double score{};
};
struct Maps {
    xo::XMap<xo::XString, xo::XVector<xo::XString>> index;
    xo::XMap<std::uint64_t, Inner> by_id;
};

struct Deep {
    xo::XVector<xo::XVector<xo::XVector<std::uint16_t>>> cube;
    xo::XString text;
    bool flag{};
    float ratio{};
};

struct Opt {
    xo::XOptional<std::int64_t> level;
    xo::XOptional<bool> flag;
    xo::XOptional<xo::XString> name;
    xo::XOptional<Inner> inner;
    xo::XVector<xo::XOptional<std::int32_t>> marks;
    xo::XOptional<xo::XVector<std::uint16_t>> list;
    xo::XOptional<Cell> cell;
};

struct Hit {
    std::int32_t amount{};
    std::uint16_t source{};
    Color color{};
    std::uint8_t crit{};
};
// Four alternatives and a reserve: 16 bytes of storage, the index after them.
using Event = xo::XVariant<Hit, std::int64_t, Color, std::array<std::uint16_t, 3>, xo::XVariantSpare<16, 8>>;
struct Var {
    Event ev;
    xo::XVector<Event> log;
    xo::XVariant<std::uint8_t, double> small;
    xo::XOptional<xo::XVariant<std::int32_t, Cell>> last;
    xo::XVector<xo::XVariant<std::uint16_t, Hit>> marks;
    std::uint64_t tail{};
};
} // namespace ms
XOFFSET_RECORD_DERIVED(ms::Cell, (), color, reserved, value)
XOFFSET_RECORD_DERIVED(ms::Fixed, (), arr, cells, grid, marks, blob)
XOFFSET_RECORD_DERIVED(ms::Inner, (), name, tags, score)
XOFFSET_RECORD_DERIVED(ms::Maps, (), index, by_id)
XOFFSET_RECORD_DERIVED(ms::Deep, (), cube, text, flag, ratio)
XOFFSET_RECORD_DERIVED(ms::Opt, (), level, flag, name, inner, marks, list, cell)
XOFFSET_RECORD_DERIVED(ms::Hit, (), amount, source, color, crit)
XOFFSET_RECORD_DERIVED(ms::Var, (), ev, log, small, last, marks, tail)

XOFFSET_REGISTER_SCHEMA_NAME(ms::Fixed, "fuzz.schemas.fixed")
XOFFSET_REGISTER_SCHEMA_NAME(ms::Maps, "fuzz.schemas.maps")
XOFFSET_REGISTER_SCHEMA_NAME(ms::Deep, "fuzz.schemas.deep")
XOFFSET_REGISTER_SCHEMA_NAME(ms::Opt, "fuzz.schemas.optional")
XOFFSET_REGISTER_SCHEMA_NAME(ms::Var, "fuzz.schemas.variant")

namespace XOffsetDatastructure {
template<> struct wire_record_layout<ms::Cell> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Fixed> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Inner> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Maps> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Deep> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Opt> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Hit> { static constexpr bool ordinary_members = true; };
template<> struct wire_record_layout<ms::Var> { static constexpr bool ordinary_members = true; };
}

namespace {
// Header and framing rules of format 3.0, independent of the schema: the
// same checks as the oracle's header stage in v2_fuzz_core.hpp.
template <class Root>
bool framing_valid(const std::string& wire) {
    constexpr std::uint64_t begin = xo::XWIRE_PAYLOAD_BEGIN;
    if (wire.size() < kHeader) return false;
    xo::XWireHeader h;
    std::memcpy(&h, wire.data(), kHeader);
    if (h.magic != xo::XWIRE_MAGIC || h.header_bytes != kHeader) return false;
    if (h.root_type_id != xo::detail::wire_root_type_id<Root>() ||
        h.schema_hash != xo::detail::wire_schema_hash<Root>())
        return false;
    if (h.used_bytes <= begin || h.used_bytes > kMaxPayload || h.used_bytes % 8) return false;
    const std::uint64_t body = wire.size() - kHeader;
    if (h.extent_count > body / 8) return false;
    if (h.used_bytes > kLimit) return false;
    if (h.extent_count == 0) return wire.size() == h.used_bytes;
    const auto* table = reinterpret_cast<const unsigned char*>(wire.data()) + kHeader;
    std::uint64_t stored = 0, end = 0;
    bool gap = false;
    for (std::uint64_t i = 0; i < h.extent_count; ++i) {
        std::uint32_t off, b; std::memcpy(&off, table + i * 8, 4); std::memcpy(&b, table + i * 8 + 4, 4);
        if (b == 0 || off % 8 || b % 8 || (i == 0 ? off != begin : off <= end) || std::uint64_t(off) + b > h.used_bytes)
            return false;
        gap |= i != 0;
        end = std::uint64_t(off) + b; stored += b;
    }
    if (end < h.used_bytes) gap = true;
    return gap && stored == body - std::uint64_t(h.extent_count) * 8;
}

std::string text(std::mt19937_64& rng) { return random_text(rng, 40); }

void edit(ms::Fixed& r, std::mt19937_64& rng) {
    r.arr[rng() % 3] = rng();
    r.cells[rng() % 2].value = std::int32_t(rng());
    if (!r.grid.empty() && rng() % 2) r.grid.pop_back();
    auto& c = r.grid.emplace_back();
    c.color = ms::Color(rng() % 3);
    c.value = std::int32_t(rng());
    r.marks.insert(std::int16_t(rng()));
    r.blob.resize(rng() % 64);
}
void edit(ms::Maps& r, std::mt19937_64& rng) {
    auto& list = r.index[text(rng)];
    list.emplace_back(text(rng));
    auto& inner = r.by_id[rng() % 16];
    inner.name = text(rng);
    inner.tags.insert(std::uint32_t(rng() % 100));
    inner.score = double(rng() % 1000) / 7.0;
    if (rng() % 3 == 0 && !r.by_id.empty()) r.by_id.erase(r.by_id.begin()->first);
}
void edit(ms::Deep& r, std::mt19937_64& rng) {
    if (r.cube.empty() || rng() % 3 == 0) r.cube.emplace_back();
    auto& plane = r.cube[rng() % r.cube.size()];
    if (plane.empty() || rng() % 2) plane.emplace_back();
    auto& row = plane[rng() % plane.size()];
    for (int i = int(rng() % 8); i > 0; --i) row.push_back(std::uint16_t(rng()));
    if (rng() % 4 == 0) row.clear();
    r.text = text(rng);
    r.flag = rng() % 2;
    r.ratio = float(rng() % 100) / 3.0f;
}
// Every write, reset and re-write of an optional: resets free the blocks of
// a string, a record's containers and a vector; writes after them reuse them.
void edit(ms::Opt& r, std::mt19937_64& rng) {
    switch (rng() % 4) {
    case 0: r.level.reset(); break;
    default: r.level = std::int64_t(rng()); break;
    }
    if (rng() % 3 == 0) r.flag.reset(); else r.flag = rng() % 2 == 0;
    if (rng() % 3 == 0) r.name.reset(); else r.name = text(rng);
    if (rng() % 4 == 0) {
        r.inner.reset();
    } else {
        auto& inner = r.inner.has_value() ? *r.inner : r.inner.emplace();
        inner.name = text(rng);
        inner.tags.insert(std::uint32_t(rng() % 100));
        inner.score = double(rng() % 1000) / 7.0;
    }
    if (!r.marks.empty() && rng() % 3 == 0) r.marks.pop_back();
    xo::XOptional<std::int32_t> m;
    if (rng() % 2) m = std::int32_t(rng());
    r.marks.push_back(m);
    if (rng() % 4 == 0) {
        r.list.reset();
    } else {
        auto& list = r.list.has_value() ? *r.list : r.list.emplace();
        for (int i = int(rng() % 6); i > 0; --i) list.push_back(std::uint16_t(rng()));
    }
    if (rng() % 3 == 0) r.cell.reset();
    else r.cell = ms::Cell{ms::Color(rng() % 3), {}, std::int32_t(rng())};
}
// Every write of a one-of value: a change of alternative, the same one again,
// an edit in place and a reset. Each value is read through visit first, so
// a fuzzed index (empty, known or unknown) reaches the read side too.
ms::Hit hit(std::mt19937_64& rng) {
    return ms::Hit{std::int32_t(rng()), std::uint16_t(rng()), ms::Color(rng() % 3), std::uint8_t(rng() % 2)};
}
void set(ms::Event& e, std::mt19937_64& rng) {
    switch (rng() % 6) {
    case 0: e.reset(); break;
    case 1: e = hit(rng); break;
    case 2: e = std::int64_t(rng()); break;
    case 3: e = ms::Color(rng() % 3); break;
    case 4: {
        auto& a = e.emplace<std::array<std::uint16_t, 3>>();
        for (auto& x : a) x = std::uint16_t(rng());
        break;
    }
    default:
        if (auto* h = e.get_if<ms::Hit>()) h->amount += 1;
        break;
    }
}
template <class V>
std::uint64_t seen(const V& v) {
    std::uint64_t n = v.index();
    const bool called = v.visit([&](const auto&) { n += 1000; });
    if (called != (!v.empty() && !v.unknown())) fail("visit disagrees with index()");
    return n;
}
void edit(ms::Var& r, std::mt19937_64& rng) {
    std::uint64_t sum = seen(r.ev) + seen(r.small);
    for (const auto& e : r.log) sum += seen(e);
    for (const auto& m : r.marks) sum += seen(m);
    if (r.last.has_value()) sum += seen(*r.last);
    r.tail += sum;
    set(r.ev, rng);
    if (!r.log.empty() && rng() % 3 == 0) r.log.pop_back();
    set(r.log.emplace_back(), rng);
    if (!r.log.empty()) set(r.log[rng() % r.log.size()], rng);
    if (rng() % 2) r.small = std::uint8_t(rng()); else r.small = double(rng() % 1000) / 7.0;
    if (rng() % 4 == 0) {
        r.last.reset();
    } else {
        auto& last = r.last.has_value() ? *r.last : r.last.emplace();
        if (rng() % 2) last = std::int32_t(rng());
        else last = ms::Cell{ms::Color(rng() % 3), {}, std::int32_t(rng())};
    }
    auto& m = r.marks.emplace_back();
    if (rng() % 2) m = std::uint16_t(rng()); else m = hit(rng);
}

template <class Root>
void check(const std::string& w, std::mt19937_64& rng) {
    std::string terr;
    auto typed = typed_load<Root>(w, &terr);
    outcome_add("T", bool(typed), terr);
    if (!framing_valid<Root>(w)) {
        if (typed) fail("typed load accepted a wire with invalid framing");
        return;
    }
    if (!typed) return;
    // The image form re-saves byte for byte; the default (automatic) may
    // send a churned image compact instead.
    if (typed->save_verified(xo::XSaveOptions{xo::XWireEmission::free_runs}) != w)
        fail("accepted wire does not re-save byte-identically");
    edit(typed->plain_root(), rng);
    const auto saved = typed->save_verified();
    auto again = typed_load<Root>(saved);
    if (!again) fail("re-saved wire after editing an accepted input was rejected");
    if (again->save_verified() != saved) fail("write-read-write not byte stable after edit");
}

template <class Root>
std::string seed(std::mt19937_64& rng) {
    auto b = xo::TypedXBuffer<Root>::create(4096,
        xo::XBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic));
    for (int i = int(1 + rng() % 12); i > 0; --i) edit(b.plain_root(), rng);
    return b.save_verified();
}
// Seed corpus: 60 wires over the five schemas, each prefixed by its tag byte.
// Returns the number written.
int write_schema_seeds(const std::string& dir) {
    std::filesystem::create_directories(dir);
    std::mt19937_64 rng(20261021);
    int written = 0;
    for (int i = 0; i < 60; ++i) {
        const char tag = char(i % 5);
        const std::string w = tag == 0   ? seed<ms::Fixed>(rng)
                              : tag == 1 ? seed<ms::Maps>(rng)
                              : tag == 2 ? seed<ms::Deep>(rng)
                              : tag == 3 ? seed<ms::Opt>(rng)
                                         : seed<ms::Var>(rng);
        // Every seed must pass the check itself.
        std::mt19937_64 local(i);
        if (tag == 0) check<ms::Fixed>(w, local);
        else if (tag == 1) check<ms::Maps>(w, local);
        else if (tag == 2) check<ms::Deep>(w, local);
        else if (tag == 3) check<ms::Opt>(w, local);
        else check<ms::Var>(w, local);
        const auto path = dir + "/seed-" + std::to_string(i) + ".bin";
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (!f || std::fwrite(&tag, 1, 1, f) != 1 || std::fwrite(w.data(), 1, w.size(), f) != w.size() ||
            std::fclose(f) != 0)
            fail("cannot write " + path);
        ++written;
    }
    return written;
}
} // namespace

extern "C" int XOffsetFuzzWriteSeeds(const char* dir) {
    std::cout << "fuzz_wire_schemas: wrote " << write_schema_seeds(dir) << " seeds to " << dir << "\n";
    return 0;
}

#ifdef XOFFSET_FUZZ_SEED_MAIN
int main(int argc, char** argv) {
    if (argc != 2) { std::cerr << "usage: fuzz_wire_schemas_seeds <dir>\n"; return 2; }
    return XOffsetFuzzWriteSeeds(argv[1]);
}
#else
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    inject_crash_drill(data, size);
    outcome_begin(data, size);
    if (size == 0) { outcome_end(); return 0; }
    const std::string wire(reinterpret_cast<const char*>(data) + 1, size - 1);
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 0x100000001b3ull;
    std::mt19937_64 rng(h);
    switch (data[0] % 5) {
    case 0: check<ms::Fixed>(wire, rng); break;
    case 1: check<ms::Maps>(wire, rng); break;
    case 2: check<ms::Deep>(wire, rng); break;
    case 3: check<ms::Opt>(wire, rng); break;
    default: check<ms::Var>(wire, rng); break;
    }
    outcome_end();
    return 0;
}
#endif

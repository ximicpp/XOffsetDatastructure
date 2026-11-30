// E-2 (Linux): output prefetch with madvise(MADV_POPULATE_WRITE).
//   - a fresh output of at least 1 MiB is populated in 256 KiB chunks;
//   - a reused, resident output and an output below 1 MiB are not;
//   - a kernel without MADV_POPULATE_WRITE (EINVAL) gives the same bytes, is
//     asked once, and never again in the process.
// Simulate both kernel responses so the copy paths are covered on any kernel.
// Darwin advises at most once for a large stored wire. A resident destination
// or a sparse wire below the threshold takes a plain copy.
#if defined(__linux__)
#include <cerrno>
#include <malloc.h>
#include <sys/mman.h>
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#include <cstddef>
namespace populate_hook {
inline bool einval = false;           // simulate a kernel before 5.14
inline std::size_t calls = 0, bytes = 0;
inline int madvise(void* addr, std::size_t length, int advice) {
    if (advice == MADV_POPULATE_WRITE) {
        ++calls;
        bytes += length;
        if (einval) { errno = EINVAL; return -1; }
        return 0;
    }
    return ::madvise(addr, length, advice);
}
} // namespace populate_hook
#define XOFFSET_WIRE_MADVISE populate_hook::madvise
#elif defined(__APPLE__)
#include <cstddef>
#include <sys/mman.h>
namespace populate_hook {
inline std::size_t calls = 0;
inline int madvise(void* address, std::size_t length, int advice) {
    if (advice == MADV_WILLNEED) ++calls;
    return ::madvise(address, length, advice);
}
} // namespace populate_hook
#define XOFFSET_WIRE_MADVISE populate_hook::madvise
#endif

#include "xoffsetdatastructure.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace xo = XOffsetDatastructure;

#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
#define XOFFSET_TEST_FRESH_OUTPUT 1
#else
// A known dense C++20 output uses string::assign and requests no prefetch.
#define XOFFSET_TEST_FRESH_OUTPUT 0
#endif

namespace wp {
struct Root {
    xo::XVector<std::uint64_t> data;
};
} // namespace wp
XOFFSET_RECORD_DERIVED(wp::Root, (), data)

XOFFSET_REGISTER_SCHEMA_NAME(wp::Root, "test.wire_populate.root")
namespace XOffsetDatastructure {
template<> struct wire_record_layout<wp::Root> { static constexpr bool ordinary_members = true; };
}

namespace {
using Buffer = xo::TypedXBuffer<wp::Root>;

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "test_wire_populate FAILED: " << message << "\n";
    std::exit(1);
}
void need(bool ok, const std::string& what) { if (!ok) fail(what); }

Buffer make(std::size_t words) {
    auto b = Buffer::create(1u << 16, xo::XBuffer::maximum_capacity(1u << 26).with_growth(xo::XGrowPolicy::Automatic));
    auto& d = b.plain_root().data;
    d.reserve(words);
    for (std::size_t i = 0; i < words; ++i) d.push_back(0x9e3779b97f4a7c15ull * (i + 1));
    return b;
}

// The wire written into a resident output (no prefetch), as the reference.
std::string resident_copy(Buffer& b, std::size_t size_hint) {
    std::string out(size_hint + 4096, 'x'); // touches every page
    b.save_verified_into(out);
    return out;
}
// Exercise both owning overloads and both reusable-output overloads while a
// caller retains a previous snapshot of the same large, subsequently edited image.
void check_independent_outputs(Buffer& source) {
    const xo::XSaveOptions options{.emission = xo::XWireEmission::dense};
    auto& values = source.plain_root().data;
    const auto last = values.size() - 1;
    const auto original = values[last];
    const auto first = source.save_verified(options);
    auto checked = source.try_save_verified(options);
    need(checked && *checked == first, "owning dense outputs disagree");
    values[last] ^= 1u;
    std::string next;
    source.save_verified_into(next, options);
    auto capacity = next.capacity();
    auto result = source.try_save_verified_into(next, options);
    need(result && next.capacity() == capacity && next != first, "reused dense output differs");
    need(Buffer::load(first).plain_root().data[last] == original &&
         Buffer::load(next).plain_root().data[last] == values[last], "independent dense values changed");
    values[last] = original;
}
// Keep two independent wires from a large zero-filled array. Exercise both a
// stale destination table and more entries than fit in the encoder's local table.
void check_zero_outputs() {
    auto buffer = make(1u << 17);
    auto& values = buffer.plain_root().data;
    std::fill(values.begin(), values.end(), 0);
    const xo::XSaveOptions options{.emission = xo::XWireEmission::zero_runs};
    auto zero = buffer.save_verified(options);
    auto checked = buffer.try_save_verified(options);
    need(checked && *checked == zero && zero.size() < 256 && zero.capacity() < 4096 &&
         checked->capacity() < 4096, "tiny zero wire retained the full image");
    std::string reused, reference;
    reference.reserve(buffer.arena()->used_end);
    for (unsigned parity : {0u, 1u}) {
        for (std::size_t i = 0; i < values.size(); ++i)
            values[i] = (i / 16u) % 2u == parity ? i + 1u : 0u;
        buffer.save_verified_into(reference, options);
        auto written = buffer.try_save_verified_into(reused, options);
        need(written && reused == reference && buffer.save_verified(options) == reference,
             "changed zero-run table or owning output differs");
        const auto capacity = reused.capacity();
        buffer.save_verified_into(reused, options);
        need(reused == reference && reused.capacity() == capacity, "hot zero-run output changed");
    }
    auto old = Buffer::load(zero);
    const auto& cells = old.plain_root().data;
    need(cells.size() == values.size() && std::all_of(cells.begin(), cells.end(), [](auto v) { return v == 0; }),
         "subsequent edits changed the held zero snapshot");
}
// Reuse the same dense-capacity string as the extent table grows from a
// cleared string or a tiny wire, then moves without changing payload size.
void check_highwater_zero_outputs() {
    auto buffer = make(1u << 15);
    auto& values = buffer.plain_root().data;
    const xo::XSaveOptions options{.emission = xo::XWireEmission::zero_runs};
    auto out = buffer.save_verified({.emission = xo::XWireEmission::dense});
    const auto capacity = out.capacity();
    out.clear();
    std::string first;
    for (unsigned phase : {0u, 1u, 2u, 0u, 3u}) {
        for (std::size_t i = 0; i < values.size(); ++i)
            values[i] = phase != 0u && (i / 16u) % 4u == phase ? i + 1u : 0u;
        auto expected = buffer.save_verified(options);
        auto status = buffer.try_save_verified_into(out, options);
        need(status && out.size() >= sizeof(xo::XWireHeader) && out == expected &&
             out.capacity() == capacity && out.c_str()[out.size()] == '\0',
             "high-water zero-run output or capacity differs");
        xo::XWireHeader header{};
        std::memcpy(&header, out.data(), sizeof(header));
        need(phase == 0u ? out.size() < 256 : header.extent_count > 64u,
             "high-water fixture did not exercise a tiny wire or a large extent table");
        if (first.empty()) first = out;
    }
    auto received = Buffer::load(out);
    auto original = Buffer::load(first);
    const auto& current = received.plain_root().data;
    const auto& before = original.plain_root().data;
    need(std::equal(values.begin(), values.end(), current.begin(), current.end()) &&
         before.size() == values.size() && std::all_of(before.begin(), before.end(), [](auto v) { return v == 0; }),
         "high-water snapshots did not survive source edits");
}
} // namespace

int main() {
    auto big = make(3u << 17);  // 3 MiB of payload
    auto small = make(1u << 15); // 256 KiB
    check_independent_outputs(big);
    check_zero_outputs();
    check_highwater_zero_outputs();
#if defined(__linux__)
    // Every output of at least 1 MiB is a fresh mapping: glibc without its
    // dynamic threshold; sanitizer allocators map large blocks anyway (and
    // ignore mallopt).
#if defined(M_MMAP_THRESHOLD) // glibc; bionic has no such knob
    (void)mallopt(M_MMAP_THRESHOLD, 1 << 20);
#endif
    namespace h = populate_hook;
    const auto big_size = big.save_verified().size();
    h::calls = h::bytes = 0;
    const auto reference = resident_copy(big, big_size);
    need(h::calls == 0, "a resident output was populated");
#if XOFFSET_TEST_FRESH_OUTPUT
    {   // Fresh output: populated chunk by chunk, same bytes.
        h::calls = h::bytes = 0;
        const auto wire = big.save_verified();
        need(wire == reference, "populated output differs");
        need(h::calls >= big_size / (256u << 10) && h::bytes >= big_size - 2 * 4096u,
             "fresh output not populated (calls " + std::to_string(h::calls) + ", bytes " + std::to_string(h::bytes) + ")");
        need(!xo::detail::wire_populate_unsupported.load(), "supported kernel marked unsupported");
        auto loaded = Buffer::load(wire);
        need(loaded.save_verified() == wire, "populated wire does not round-trip");
    }
#else
    {   // C++20 copies dense source characters directly.
        h::calls = 0;
        const auto wire = big.save_verified();
        need(wire == reference && h::calls == 0, "direct string copy requested prefetch or differed");
        auto loaded = Buffer::load(wire);
        need(loaded.save_verified() == wire, "wire does not round-trip");
    }
#endif
    {   // Reused output with enough capacity: resident, not populated.
        std::string out = reference;
        h::calls = 0;
        big.save_verified_into(out);
        need(out == reference && h::calls == 0, "reused output populated or different");
    }
    {   // Below 1 MiB: never populated.
        h::calls = 0;
        const auto wire = small.save_verified();
        need(h::calls == 0 && wire == resident_copy(small, wire.size()), "small output populated or different");
    }
#if XOFFSET_TEST_FRESH_OUTPUT
    {   // Kernel without MADV_POPULATE_WRITE: one EINVAL, then plain copies.
        h::einval = true;
        h::calls = 0;
        const auto first = big.save_verified();
        need(first == reference, "fallback output differs");
        need(h::calls == 1, "EINVAL: expected exactly one call, got " + std::to_string(h::calls));
        need(xo::detail::wire_populate_unsupported.load(), "EINVAL did not mark the kernel unsupported");
        std::string into;
        big.save_verified_into(into);
        const auto again = big.save_verified();
        need(again == reference && into == reference && h::calls == 1, "unsupported kernel asked again");
        h::einval = false;
        xo::detail::wire_populate_unsupported.store(false);
    }
#endif
    std::cout << "test_wire_populate: " << (XOFFSET_TEST_FRESH_OUTPUT ? 4 : 3) << " groups passed (" << big_size << " B wire"
              << (XOFFSET_TEST_FRESH_OUTPUT ? "" : ", direct string copies") << ")\n";
#elif defined(__APPLE__)
    namespace h = populate_hook;
    const auto reference = big.save_verified();
    std::string resident(reference);
    h::calls = 0;
    big.save_verified_into(resident);
    need(resident == reference && h::calls == 0, "resident Darwin output requested prefetch");
    h::calls = 0;
    const auto fresh = big.save_verified();
    need(fresh == reference && h::calls <= 1, "large Darwin output prefetched more than once");

    // A large decoded arena can fit in a small wire once its zero runs are omitted.
    auto& data = big.plain_root().data;
    for (std::size_t i = 0; i < data.size(); ++i) {
        if (i % 32768u >= 4096u) data[i] = 0;
    }
    h::calls = 0;
    const auto sparse = big.save_verified({.emission = xo::XWireEmission::zero_runs});
    xo::XWireHeader header{};
    std::memcpy(&header, sparse.data(), sizeof(header));
    need(header.extent_count > 1 && header.used_bytes > (1u << 20) && sparse.size() < (1u << 20),
         "expected a large arena with a small stored wire");
    need(h::calls == 0, "small stored Darwin wire requested prefetch");
    auto decoded = Buffer::load(sparse);
    const auto& loaded = decoded.plain_root().data;
    need(loaded.size() == data.size() && std::equal(data.begin(), data.end(), loaded.begin()),
         "sparse values changed");
    h::calls = 0;
    const auto small_wire = small.save_verified();
    need(h::calls == 0 && small_wire == resident_copy(small, small_wire.size()), "small Darwin output differs");
    std::cout << "test_wire_populate: Darwin dense, resident and sparse outputs passed\n";
#else
    const auto wire = big.save_verified();
    need(wire == resident_copy(big, wire.size()), "output differs");
    need(small.save_verified() == resident_copy(small, small.save_verified().size()), "small output differs");
    std::cout << "test_wire_populate: not Linux, wire checks passed\n";
#endif
    return 0;
}

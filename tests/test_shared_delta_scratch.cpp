// A prepared receiver must accept its first message without growing its scratch.
#include "xoffset_receiver.hpp"
#include "validation_global_new_failure.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <tuple>

namespace xo = XOffsetDatastructure;
namespace xs = xo::xsync;

struct Sample { std::uint32_t value{}; };
XOFFSET_RECORD(Sample, value)

namespace {
constexpr unsigned slots = 512;
struct Target {
    using tables = std::tuple<Sample, Sample>;
    template <unsigned> static constexpr bool keyed = false;
    Sample head;
    std::array<Sample, slots> entries{};
    template <unsigned K> std::int64_t find(std::uint32_t id) const {
        if constexpr (K == 0) return id == 0 ? 0 : -1;
        return id < entries.size() ? std::int64_t(id) : -1;
    }
    template <unsigned K> Sample& record(std::int64_t h) {
        if constexpr (K == 0) return head;
        return entries[static_cast<std::size_t>(h)];
    }
};

void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "test_shared_delta_scratch: %s\n", what); std::abort(); }
}

template <bool shared>
void first_receive(unsigned n, unsigned per_section, bool inject) {
    xo::XReceiver<xo::XLink::from_server> rx(xo::XBuffer::maximum_capacity(1u << 20));
    xs::XSyncCursor cursor;
    xs::XSyncStreamState state;
    xs::XSyncScratch scratch;
    Target t;
    auto reserve = [&](std::size_t count) {
        if constexpr (shared) return scratch.try_reserve_operations(count);
        else return cursor.try_reserve_operations(count);
    };
    auto apply = [&](const xs::XSyncOut& out) {
        if constexpr (shared) return rx.apply_sync<xo::XCheck::full>(out.view(), state, t, scratch);
        else return rx.apply_sync<xo::XCheck::full>(out.view(), cursor, t);
    };
    xs::XSyncOut out;
    { xs::XSyncWriter key(out, Sample{4}, 4, 71); key.finish(); }
    check(bool(apply(out)), "establish stream");
    const auto initial_blocks = fail_new::live();
    if (inject) {
        // Fail each allocation in turn. Keep the partially prepared object and retry.
        for (long site = 0;; ++site) {
            if constexpr (shared) scratch.release(); else cursor.release_scratch();
            bool succeeded;
            {
                fail_new::Arm arm(site);
                auto status = reserve(n);
                succeeded = bool(status);
                if (!succeeded) check(status.code() == xo::XErrc::host_allocation_failed, "allocation error");
            }
            check((shared ? state.version() : cursor.version()) == 4 && t.head.value == 4, "reservation altered the stream");
            if (succeeded) break;
            check(bool(reserve(n)), "retry the failed reservation");
        }
    } else check(bool(reserve(n)), "prepare");
    check(reserve(std::numeric_limits<std::size_t>::max()).code() == xo::XErrc::length_error, "impossible count");
    {
        xs::XSyncWriter delta(out, Sample{5}, 5);
        for (unsigned i = 0; i < n; ++i) {
            if (i % per_section == 0) delta.begin(1, xs::change);
            const unsigned id = (173 * i) % slots;
            delta.change(id, Sample{i + 1}, 1);
            if ((i + 1) % per_section == 0 || i + 1 == n) delta.end();
        }
        delta.finish();
    }
    {
        fail_new::Arm arm(0);
        check(bool(reserve(n)) && bool(reserve(n / 2)), "repeat reservation");
        check(bool(apply(out)) && fail_new::attempts == 0, "first in-range receive allocated");
    }
    check((shared ? state.version() : cursor.version()) == 5 && t.head.value == 5, "receive state");
    for (unsigned i = 0; i < slots; ++i)
        check(t.entries[(173 * i) % slots].value == (i < n ? i + 1 : 0), "receive contents");
    if constexpr (shared) scratch.release(); else cursor.release_scratch();
    // Constructing the delta above can change the message capacity, but the writer owns one block throughout.
    check(fail_new::live() == initial_blocks, "release retained scratch allocations");
}
// Exercise both writer positions across storage growth and bound the cold
// receive cost for one large section with a known count.
void large_section() {
    auto encode = [](xs::XSyncOut& out) {
        xs::XSyncWriter writer(out, Sample{11}, 11, 93);
        writer.reserve(512);  // before the first section
        writer.begin(1, xs::enter);
        writer.end();         // an empty section leaves no bytes
        writer.begin(1, xs::enter);
        for (unsigned i = 0; i < slots; ++i) writer.whole((i * 173) % slots, Sample{i + 3});
        writer.end();
        writer.finish();
    };
    xs::XSyncOut grown, reserved;
    reserved.reserve(8192);
    encode(grown);
    encode(reserved);
    check(grown.view() == reserved.view(), "wire changed when writer storage moved");
    Target t;
    xs::XSyncCursor cursor;
    xo::XReceiver<xo::XLink::from_server> rx(xo::XBuffer::maximum_capacity(1u << 20));
    {
        fail_new::Arm arm(-1);
        auto result = rx.apply_sync<xo::XCheck::full>(grown.view(), cursor, t);
        check(bool(result) && fail_new::attempts <= 2, "large section grew scratch repeatedly");
    }
    check(cursor.version() == 11 && cursor.stream() == 93 && t.head.value == 11, "large section position");
    for (unsigned i = 0; i < slots; ++i)
        check(t.entries[(i * 173) % slots].value == i + 3, "large section contents");
}
} // namespace

int main() {
    large_section();
    for (unsigned n : {0u, 1u, 16u, 17u, 63u, 64u, 65u, 127u, 128u, 129u, 257u, 512u}) {
        for (unsigned per_section : {1u, 17u, slots}) {
            first_receive<false>(n, per_section, n == slots && per_section == slots);
            first_receive<true>(n, per_section, n == slots && per_section == slots);
        }
    }
}

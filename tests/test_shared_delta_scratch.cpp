// A prepared receiver must accept its first message without growing its scratch.
#include "xbuffer_receiver.hpp"
#include "validation_global_new_failure.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace xo = xbuffer;
namespace xs = xo::xsync;

struct Sample { std::uint32_t value{}; };
XBUFFER_RECORD(Sample, value)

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
    xo::XReceiver<xo::XLink::from_server> rx(xo::XUntypedBuffer::maximum_capacity(1u << 20));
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
    xo::XReceiver<xo::XLink::from_server> rx(xo::XUntypedBuffer::maximum_capacity(1u << 20));
    {
        fail_new::Arm arm(-1);
        auto result = rx.apply_sync<xo::XCheck::full>(grown.view(), cursor, t);
        check(bool(result) && fail_new::attempts <= 2, "large section grew scratch repeatedly");
    }
    check(cursor.version() == 11 && cursor.stream() == 93 && t.head.value == 11, "large section position");
    for (unsigned i = 0; i < slots; ++i)
        check(t.entries[(i * 173) % slots].value == i + 3, "large section contents");
}

// A section that declares more ops than its bytes hold: 65 checked ops, then
// zero bytes up to the message's end, rejected at the first repeated id. The
// scratch this message takes is sized by what its bytes can hold, at most six
// times the message (an op's storage per four message bytes).
void hostile_section_count() {
    xo::XReceiver<xo::XLink::from_server> rx(xo::XUntypedBuffer::maximum_capacity(1u << 20));
    for (const unsigned kind : {unsigned(xs::change), unsigned(xs::enter)}) {
        for (const std::size_t total : {std::size_t(1) << 16, std::size_t(1) << 20}) {
            Target t;
            xs::XSyncCursor cursor;
            xs::XSyncOut out;
            { xs::XSyncWriter key(out, Sample{1}, 1, 9); key.finish(); }
            check(bool(rx.apply_sync<xo::XCheck::full>(out.view(), cursor, t)), "hostile count: key");
            std::string m("XS", 2);
            m += char(xs::kFormat);
            m += char(0);
            const std::uint32_t version = 2;
            m.append(reinterpret_cast<const char*>(&version), 4);
            const std::uint32_t root = 2;
            m.append(reinterpret_cast<const char*>(&root), 4);
            const std::size_t section = m.size();
            m.append(4, '\0');
            for (std::uint32_t id = 0; id < 65; ++id) {
                m.append(reinterpret_cast<const char*>(&id), 4);
                if (kind == xs::change) m += char(1);
                m.append(reinterpret_cast<const char*>(&id), 4);
            }
            m.resize(total, '\0');
            const std::uint32_t head = std::uint32_t((total - section - 4) / 4) << 8 | 1u << 2 | kind;
            std::memcpy(&m[section], &head, 4);
            std::size_t requested = 0;
            {
                fail_new::Arm arm(-1);
                const auto status = rx.apply_sync<xo::XCheck::full>(std::string_view(m), cursor, t);
                check(status.code() == xo::XErrc::invalid_payload, "hostile count: not rejected");
                check(!fail_new::overflow, "hostile count: allocation trace overflow");
                for (std::size_t i = 0; i < fail_new::attempts; ++i) requested += fail_new::requests[i];
            }
            check(requested <= 6 * total, "hostile count: scratch beyond six times the message");
            check(cursor.version() == 1 && t.head.value == 1, "hostile count: rejected message changed the stream");
        }
    }
}

// The shape that keeps the most scratch is a message of only leaves (four
// bytes each): a 24-byte checked op plus up to 32 bytes of duplicate index per
// leave, at most 14 times the message (10 times when the count is a power of
// two). Accepted or rejected alike: the same leaves with one byte appended
// are checked as far as that byte, then rejected, and keep as much.
struct KeyedTarget {
    using tables = std::tuple<Sample, Sample>;
    template <unsigned K> static constexpr bool keyed = K == 1;
    Sample head;
    std::vector<Sample> entries;
    std::vector<std::int64_t> slot_of;   // id -> slot, -1 when not held
    template <unsigned K> std::int64_t find(std::uint32_t id) const {
        if constexpr (K == 0) return id == 0 ? 0 : -1;
        return id < slot_of.size() ? slot_of[id] : -1;
    }
    template <unsigned K> Sample& record(std::int64_t h) {
        if constexpr (K == 0) return head;
        return entries[static_cast<std::size_t>(h)];
    }
    template <unsigned K> std::int64_t enter(std::uint32_t id) {
        if (id >= slot_of.size() || slot_of[id] >= 0) return -1;
        slot_of[id] = std::int64_t(entries.size());
        entries.emplace_back();
        return slot_of[id];
    }
    template <unsigned K> void leave(std::uint32_t id, std::int64_t) { slot_of[id] = -1; }
};
void accepted_leaves() {
    xo::XReceiver<xo::XLink::from_server> rx(xo::XUntypedBuffer::maximum_capacity(1u << 20));
    for (const unsigned n : {64u, 65u, 1024u, 1025u, 4096u, 4097u}) {
        KeyedTarget t;
        t.slot_of.assign(n, -1);
        t.entries.reserve(n);
        xs::XSyncCursor cursor;
        xs::XSyncOut out;
        {
            xs::XSyncWriter key(out, Sample{1}, 1, 5);
            key.begin(1, xs::enter);
            for (unsigned i = 0; i < n; ++i) key.whole(i, Sample{i});
            key.end();
            key.finish();
        }
        check(bool(rx.apply_sync<xo::XCheck::full>(out.view(), cursor, t)), "leaves: key");
        {
            xs::XSyncWriter delta(out, Sample{2}, 2);
            delta.begin(1, xs::leave);
            for (unsigned i = 0; i < n; ++i) delta.leave(i);
            delta.end();
            delta.finish();
        }
        // Each scratch vector keeps its last (largest) block: the duplicate
        // index takes power-of-two blocks, the op list blocks of 24-byte ops.
        auto retained = [&](std::string_view msg, xo::XErrc code) {
            cursor.release_scratch();
            std::size_t index = 0, ops = 0;
            fail_new::Arm arm(-1);
            check(rx.apply_sync<xo::XCheck::full>(msg, cursor, t).code() == code, "leaves: accepted or rejected wrongly");
            check(!fail_new::overflow, "leaves: allocation trace overflow");
            for (std::size_t i = 0; i < fail_new::attempts; ++i) {
                const std::size_t b = fail_new::requests[i];
                std::size_t& kept = std::has_single_bit(b) ? index : ops;
                kept = std::max(kept, b);
            }
            check(index + ops <= 14 * msg.size(), "leaves: scratch beyond fourteen times the message");
            if (std::has_single_bit(n)) check(index + ops <= 10 * msg.size(), "leaves: scratch beyond ten times the message");
        };
        const std::string cut = std::string(out.view()) + '\0';
        retained(cut, xo::XErrc::truncated);
        check(cursor.version() == 1 && t.head.value == 1, "leaves: a rejected message changed the stream");
        for (unsigned i = 0; i < n; ++i) check(t.slot_of[i] >= 0, "leaves: a rejected message let an entry leave");
        retained(out.view(), xo::XErrc::ok);
        check(cursor.version() == 2 && t.head.value == 2, "leaves: position");
        for (unsigned i = 0; i < n; ++i) check(t.slot_of[i] < 0, "leaves: an entry stayed");
    }
}
} // namespace

int main() {
    large_section();
    hostile_section_count();
    accepted_leaves();
    for (unsigned n : {0u, 1u, 16u, 17u, 63u, 64u, 65u, 127u, 128u, 129u, 257u, 512u}) {
        for (unsigned per_section : {1u, 17u, slots}) {
            first_receive<false>(n, per_section, n == slots && per_section == slots);
            first_receive<true>(n, per_section, n == slots && per_section == slots);
        }
    }
}

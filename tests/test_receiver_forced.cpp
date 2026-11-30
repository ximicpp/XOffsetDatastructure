// XBUFFER_FORCE_FULL_CHECK=1 (the default without NDEBUG and under ASan or
// TSan): every admit runs the full check, so a sender's bad graph is
// rejected instead of used, and every delta is checked. No exception of its
// own: also built as test_receiver_forced_noexc.
#define XBUFFER_FORCE_FULL_CHECK 1
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "../xbuffer_receiver.hpp"
using namespace xbuffer;

struct ForcedRoot {
    std::uint64_t id{};
    XVector<std::uint32_t> values;
};
XBUFFER_RECORD_DERIVED(ForcedRoot, (), id, values)
XBUFFER_REGISTER_SCHEMA_NAME(ForcedRoot, "test.ReceiverForcedRoot")

static_assert(detail::force_full_check);

int main() {
    auto cap = XUntypedBuffer::maximum_capacity(std::size_t(1) << 22).with_growth(XGrowPolicy::Automatic);
    auto src = XUntypedBuffer::create<ForcedRoot>(4096, cap);
    auto& r = src.root<ForcedRoot>();
    r.id = 3;
    for (std::uint32_t i = 0; i < 40; ++i) r.values.push_back(i);
    const auto head = std::size_t(reinterpret_cast<const char*>(&r.values) - reinterpret_cast<const char*>(&r));
    const auto wire = src.save_verified<ForcedRoot>(XSaveOptions{XWireEmission::dense});
    std::string bad = wire;
    const std::int32_t outside = 0x40000000;  // not "far": a macro on Windows
    // A dense wire is the image; the root is at XWIRE_PAYLOAD_BEGIN.
    std::memcpy(bad.data() + XWIRE_PAYLOAD_BEGIN + head, &outside, sizeof(outside));

    int failures = 0;
    XReceiver<XLink::server_peer> rx(cap);
    auto dst = XUntypedBuffer::create<ForcedRoot>(4096, cap);
    if (!rx.reload<ForcedRoot>(dst, wire)) { std::fputs("FAIL: forced admit of a valid wire\n", stderr); ++failures; }
    if (rx.reload<ForcedRoot>(dst, bad)) { std::fputs("FAIL: forced admit accepted a bad graph\n", stderr); ++failures; }
    if (rx.load_untyped<ForcedRoot>(bad)) { std::fputs("FAIL: forced admit load accepted a bad graph\n", stderr); ++failures; }
    // Deltas: a forced admit is apply_delta_verified (key, then a checked delta).
    XDeltaBaseline base(5);
    auto replica = XUntypedBuffer::create<ForcedRoot>(4096, cap);
    XDeltaCursor cur;
    if (!rx.apply_delta<ForcedRoot>(replica, src.save_delta<ForcedRoot>(base), cur) ||
        cur.last_check() != XDeltaCheck::key) {
        std::fputs("FAIL: forced admit of a key delta\n", stderr);
        ++failures;
    }
    src.root<ForcedRoot>().id = 4;
    if (!rx.apply_delta<ForcedRoot>(replica, src.save_delta<ForcedRoot>(base), cur) ||
        cur.last_check() == XDeltaCheck::admit) {
        std::fputs("FAIL: forced admit of a delta was not checked\n", stderr);
        ++failures;
    }
    if (failures) return 1;
    std::puts("test_receiver_forced: ok");
    return 0;
}

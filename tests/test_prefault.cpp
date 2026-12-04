// XBuffer<T>::prefault() (storage tuning, docs/USER_GUIDE.md section 9):
// every page of a buffer's current storage made resident and writable before
// a latency-critical period, without changing a byte.
//
//   kinds:    VM (automatic growth, a large limit), pinned VM, movable slot,
//             pinned slot: the bytes, the size, the reservation, the
//             accessible bytes, the limit, the storage kind and the address
//             are the same after one call and after three; a buffer that
//             grew is prefaulted over its new size; a buffer with no storage
//             takes the call as a no-op;
//   fallback: the per-page atomic "or 0" (what prefault() does where one
//             system call cannot) keeps every byte, also at the first and
//             last byte of a span that starts and ends inside a page;
//   faults:   (Linux) a fresh 32 MiB buffer whose every page is then written
//             takes about one fault per page without prefault() and almost
//             none after it, whether the pages came from madvise or from the
//             fallback. Where madvise(MADV_POPULATE_WRITE) succeeds without
//             populating (qemu user mode, which runs the Android and arm64
//             columns), prefault() has nothing to fault in and the prefault
//             row is report-only; the fallback row still counts.
#include "../xbuffer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#if defined(__linux__)
#include <sys/mman.h>
#include <sys/resource.h>
#endif

namespace xo = xbuffer;

namespace pf_test {
struct Blob {
    std::uint64_t seq;
    xo::XVector<std::uint64_t> data;
};
} // namespace pf_test
XBUFFER_RECORD(pf_test::Blob, seq, data)

namespace {
using pf_test::Blob;

void need(bool ok, const std::string& what) {
    if (ok) return;
    std::cerr << "FAIL: " << what << "\n";
    std::exit(1);
}

struct Shape {
    std::size_t size, reserved, accessible, limit;
    xo::XStorageKind kind;
    const void* address;
    bool operator==(const Shape&) const = default;
};
Shape shape(const xo::XBuffer<Blob>& b) {
    return {b.get_size(), b.reserved_bytes(), b.accessible_bytes(), b.maximum_capacity(), b.raw().storage_kind(),
            b.raw().get_address()};
}

void fill(xo::XBuffer<Blob>& b, std::size_t n, std::uint64_t salt) {
    auto& r = b.plain_root();
    r.seq = salt;
    r.data.reserve(n);
    for (std::size_t i = 0; i < n; ++i) r.data.push_back(i * 0x9e3779b97f4a7c15ull ^ salt);
}

void prefault_keeps(xo::XBuffer<Blob>& b, xo::XStorageKind kind, const char* name) {
    need(b.raw().storage_kind() == kind, std::string(name) + ": storage kind");
    const std::string before = b.raw().copy_bytes();
    const Shape s = shape(b);
    for (int round = 1; round <= 3; ++round) {
        b.prefault();
        need(shape(b) == s, std::string(name) + ": size, reservation, limit, kind or address changed (round " +
                                std::to_string(round) + ")");
        need(b.raw().copy_bytes() == before,
             std::string(name) + ": bytes changed (round " + std::to_string(round) + ")");
    }
    std::printf("  %-12s %zu bytes, kind %d: same bytes and shape after 3 calls\n", name, s.size, int(s.kind));
}

void kinds_case() {
    std::printf("kinds\n");
    const auto big = xo::maximum_capacity(std::size_t(64) << 20);
    {
        auto b = xo::XBuffer<Blob>::create(std::size_t(4) << 20, big.with_growth(xo::XGrowPolicy::Automatic));
        fill(b, 100'000, 1);
        prefault_keeps(b, xo::XStorageKind::Vm, "vm");
        // Grown past its initial size: the new size is covered, the bytes kept.
        fill(b, 600'000, 2);
        need(b.get_size() > (std::size_t(4) << 20), "vm: grew");
        prefault_keeps(b, xo::XStorageKind::Vm, "vm grown");
    }
    {
        auto b = xo::XBuffer<Blob>::create(std::size_t(1) << 20, big.with_storage(xo::XStorage::Pinned));
        fill(b, 20'000, 3);
        prefault_keeps(b, xo::XStorageKind::Vm, "vm pinned");
    }
    {
        auto b = xo::XBuffer<Blob>::create(std::size_t(16) << 10);
        fill(b, 1'000, 4);
        prefault_keeps(b, xo::XStorageKind::MovableSlot, "slot");
    }
    {
        auto b = xo::XBuffer<Blob>::create(std::size_t(8) << 10, xo::maximum_capacity(std::size_t(64) << 10));
        fill(b, 500, 5);
        prefault_keeps(b, xo::XStorageKind::PinnedSlot, "slot pinned");
    }
    {
        xo::XBuffer<Blob> none;
        none.prefault();
        none.prefault();
        need(none.get_size() == 0, "no storage: still none");
        auto b = xo::XBuffer<Blob>::create();
        auto moved = std::move(b);
        b.prefault();  // moved-from: no storage
        fill(moved, 100, 6);
        prefault_keeps(moved, xo::XStorageKind::MovableSlot, "moved");
    }
}

void fallback_case() {
    std::printf("fallback\n");
    auto b = xo::XBuffer<Blob>::create(std::size_t(1) << 20,
                                      xo::maximum_capacity(std::size_t(64) << 20).with_growth(xo::XGrowPolicy::Automatic));
    fill(b, 60'000, 7);
    const std::string before = b.raw().copy_bytes();
    auto span = b.raw().get_buffer();
    // Spans that start and end inside a page, one byte, and the whole buffer.
    xo::detail::touch_pages(span.data() + 1, span.size() - 2);
    xo::detail::touch_pages(span.data() + 4095, 4099);
    xo::detail::touch_pages(span.data() + span.size() - 1, 1);
    xo::detail::touch_pages(span.data(), span.size());
    xo::detail::touch_pages(span.data(), 0);
    xo::detail::touch_pages(nullptr, 0);
    need(b.raw().copy_bytes() == before, "fallback: bytes changed");
    std::printf("  %zu bytes: same bytes\n", span.size());
}

#if defined(__linux__)
long minor_faults() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    return ru.ru_minflt;
}

// Writes one byte of each page with the value it holds; returns the faults.
// Not instrumented under AddressSanitizer or ThreadSanitizer: their shadow
// accesses fault on pages of their own (ASan: one per 8 of the buffer's;
// TSan: about two per page of the buffer), which are not the buffer's.
__attribute__((no_sanitize("address", "thread"))) long write_every_page(xo::XBuffer<Blob>& b, std::size_t page) {
    auto span = b.raw().get_buffer();
    volatile char* p = span.data();
    const long f0 = minor_faults();
    for (std::size_t o = 0; o < span.size(); o += page) p[o] = p[o];
    p[span.size() - 1] = p[span.size() - 1];
    return minor_faults() - f0;
}

// Whether madvise(MADV_POPULATE_WRITE), the call prefault() makes first,
// succeeds here without making the page resident. qemu user mode answers 0
// for every advice it does not emulate and populates nothing; a kernel either
// populates the page or fails the call (before Linux 5.14), and prefault()
// then touches the pages itself.
bool populate_write_ignored(std::size_t page) {
    void* m = ::mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return false;
    unsigned char resident = 0;
    const bool ignored = xo::detail::populate_write_pages(m, page) && ::mincore(m, page, &resident) == 0 &&
                         (resident & 1) == 0;
    ::munmap(m, page);
    return ignored;
}

enum class How { none, prefault, touch };

void faults_case() {
    std::printf("faults\n");
    const std::size_t page = xo::detail::SlotSlab::page_size();
    const bool ignored = populate_write_ignored(page);
    if (ignored)
        std::printf("  madvise(MADV_POPULATE_WRITE) succeeds without populating (an emulator): "
                    "the prefault row is report-only\n");
    const std::size_t bytes = std::size_t(32) << 20;
    const std::size_t pages = bytes / page;
    for (How how : {How::none, How::prefault, How::touch}) {
        auto b = xo::XBuffer<Blob>::create(bytes, xo::maximum_capacity(std::size_t(64) << 20)
                                                      .with_growth(xo::XGrowPolicy::Automatic));
        need(b.raw().storage_kind() == xo::XStorageKind::Vm, "faults: VM storage");
        const long f0 = minor_faults();
        if (how == How::prefault) b.prefault();
        if (how == How::touch) {
            auto span = b.raw().get_buffer();
            xo::detail::touch_pages(span.data(), span.size());
        }
        const long before = minor_faults() - f0;
        const long after = write_every_page(b, page);
        const char* name = how == How::none ? "none" : how == How::prefault ? "prefault" : "touch";
        std::printf("  %-8s %zu pages: %ld faults while prefaulting, %ld while writing every page\n", name, pages,
                    before, after);
        if (how == How::none) {
            // The control: the measurement sees the faults it should.
            need(after >= long(pages / 2), "faults: an untouched buffer should fault on writes");
        } else if (how == How::prefault && ignored) {
            // Nothing to check: the platform did not populate what it acknowledged.
        } else {
            need(after <= long(pages / 256) + 8, std::string("faults: ") + name + " left page faults");
        }
    }
}
#endif
} // namespace

int main() {
    std::printf("test_prefault\n");
    kinds_case();
    fallback_case();
#if defined(__linux__)
    faults_case();
#endif
    std::printf("all passed\n");
    return 0;
}

// HFT demo (trading plan L6): prefaulting a buffer's pages before the open.
//
// A buffer's storage is reserved and enabled up front (create's initial
// size), but the OS supplies each page only on its first touch: a minor page
// fault, zero-filled, microseconds on a VM. Without a prefault the state
// service pays those faults during the session, on the update that first
// writes a page (a new order slot, a level array or pool that grows into
// fresh memory), and a takeover's clone() pays one per page of its new
// buffer.
//
// pretouch(buf) times the library's XBuffer<T>::prefault() (storage tuning,
// docs/USER_GUIDE.md section 9), which makes every page of the buffer's
// current storage resident and writable without changing a byte: on Linux
// one madvise(MADV_POPULATE_WRITE) (kernel 5.14+), elsewhere, or when that
// fails, an atomic "or 0" on one byte per page. The experiment's first run
// (PR #434) did the same here with the low-level interface; this is the
// library helper it led to.
//
// Prefaulted pages can still fault again: on Linux the library gives the
// whole pages of a retired block of XBUFFER_RETIRE_DISCARD_BYTES or more
// (16 KiB by default; a vector that outgrew its block) back to the OS, and
// they fault when the block is reused. `retire_discard_bytes` is that
// threshold as built (0: off, and always 0 off Linux); run.sh --l6 also
// builds the program with it at 0, on Linux.
//
// Usage counters (getrusage) for the rows: minor faults and involuntary
// context switches of this process so far, and its peak resident size.
#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>

#include "xbuffer.hpp"

#include <sys/resource.h>
#include <unistd.h>

namespace hft {

#if defined(__linux__)
inline constexpr std::size_t retire_discard_bytes = XBUFFER_RETIRE_DISCARD_BYTES;
#else
inline constexpr std::size_t retire_discard_bytes = 0;
#endif

struct Usage {
    long minflt = 0;  // minor page faults
    long nivcsw = 0;  // involuntary context switches (preemption)
    long maxrss = 0;  // peak resident size (KiB on Linux, bytes on macOS)
    static Usage now() noexcept {
        rusage ru{};
        ::getrusage(RUSAGE_SELF, &ru);
        return {ru.ru_minflt, ru.ru_nivcsw, ru.ru_maxrss};
    }
};

inline long peak_rss_bytes() noexcept {
#if defined(__APPLE__)
    return Usage::now().maxrss;
#else
    return Usage::now().maxrss * 1024;
#endif
}

struct PretouchResult {
    std::size_t bytes = 0, pages = 0, page = 0;
    double ns = 0;
    long faults = 0;
    const char* method = "none";
};

template <class Buf>
PretouchResult pretouch(Buf& buf) {
    PretouchResult r;
    const auto span = buf.raw().get_buffer();
    r.page = std::size_t(::sysconf(_SC_PAGESIZE));
    r.bytes = span.size();
    // Whole pages: the payload starts after the region's host header, in the
    // same read/write mapping.
    const auto first = reinterpret_cast<std::uintptr_t>(span.data()) & ~std::uintptr_t(r.page - 1);
    const auto end = (reinterpret_cast<std::uintptr_t>(span.data()) + span.size() + r.page - 1) & ~std::uintptr_t(r.page - 1);
    r.pages = (end - first) / r.page;
    const Usage u0 = Usage::now();
    const auto t0 = std::chrono::steady_clock::now();
    buf.prefault();
    r.ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    r.faults = Usage::now().minflt - u0.minflt;
    r.method = "prefault";
    return r;
}

}  // namespace hft

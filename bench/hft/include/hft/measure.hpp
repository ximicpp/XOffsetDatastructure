// HFT demo: measured regions. Built with HFT_IR, a region toggles callgrind
// collection (run one phase per process with --ir PHASE; --ir all counts
// every region and dumps each one on its own, for regions that run once);
// otherwise it reads the steady clock. Only the regions are measured: decoding the exchange
// feed, building the inputs and checking digests are outside them.
//
// LatHist: the latency of each operation (one update applied, for --lat 1),
// read from the CPU's counter around the operation: the time-stamp counter
// on x86-64 (fenced, so the operation cannot move across the reads), the
// virtual counter on arm64 (on an Apple M4 it reports 1 GHz but advances in
// steps of about 41.7 ns, so an operation shorter than that reads 0 or one
// step and only the tail is resolved there). Ticks go into a histogram
// (exact below 8192 ticks, then 64 buckets per power of two, 1.6% wide) and
// are turned into ns at the end, from the counter's frequency (arm64) or
// from the steady clock over the run (x86-64).
// The reads add their own cost to every sample; `overhead_ns` is the median
// of an empty pair of reads, not subtracted.
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#if defined(HFT_IR)
#include <valgrind/callgrind.h>
#endif
#if defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace hft {

struct Region {
    std::string phase;       // this region's name
    const std::string* ir;   // the phase callgrind counts (HFT_IR builds), empty: none
    double ns = 0;
    std::uint64_t runs = 0;
    std::chrono::steady_clock::time_point t0{};

    void begin() {
#if defined(HFT_IR)
        if (*ir == phase || *ir == "all") CALLGRIND_TOGGLE_COLLECT;
#else
        t0 = std::chrono::steady_clock::now();
#endif
    }
    void end() {
#if defined(HFT_IR)
        if (*ir == phase) CALLGRIND_TOGGLE_COLLECT;
        if (*ir == "all") {
            CALLGRIND_TOGGLE_COLLECT;
            CALLGRIND_DUMP_STATS_AT(phase.c_str());
        }
#else
        ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
#endif
        ++runs;
    }
    template <class F>
    void time(F&& f) {
        begin();
        f();
        end();
    }
};

inline std::uint64_t ticks() noexcept {
#if defined(__x86_64__)
    _mm_lfence();
    const std::uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
#elif defined(__aarch64__)
    std::uint64_t t;
    asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)::"memory");
    return t;
#else
    return std::uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

struct LatHist {
    static constexpr std::size_t kExact = 8192;
    std::vector<std::uint64_t> exact = std::vector<std::uint64_t>(kExact);
    // Above kExact: 64 buckets per power of two, [(k - 13) * 64 + sub] for
    // ticks in [(64 + sub) << (k - 6), (65 + sub) << (k - 6)), k >= 13.
    std::vector<std::uint64_t> log2 = std::vector<std::uint64_t>(51 * 64);
    std::uint64_t n = 0, sum = 0, max = 0;
    std::uint64_t t_begin = 0, t_end = 0;
    std::chrono::steady_clock::time_point c_begin{}, c_end{};

    void start() {
        c_begin = std::chrono::steady_clock::now();
        t_begin = ticks();
    }
    void stop() {
        t_end = ticks();
        c_end = std::chrono::steady_clock::now();
    }
    void add(std::uint64_t d) noexcept {
        ++n;
        sum += d;
        if (d > max) max = d;
        if (d < kExact) {
            ++exact[d];
        } else {
            const int k = 63 - __builtin_clzll(d);
            ++log2[std::size_t(k - 13) * 64 + std::size_t((d >> (k - 6)) & 63)];
        }
    }
    double ns_per_tick() const {
#if defined(__aarch64__)
        std::uint64_t f;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
        return 1e9 / double(f);
#else
        const double ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(c_end - c_begin).count());
        return t_end > t_begin ? ns / double(t_end - t_begin) : 1.0;
#endif
    }
    // The smallest tick count at or below which a fraction q of the samples lies
    // (a bucket above kExact reports its upper bound).
    std::uint64_t quantile(double q) const {
        const auto want = std::uint64_t(q * double(n) + 0.5);
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kExact; ++i)
            if ((seen += exact[i]) >= want && want) return i;
        for (std::size_t i = 0; i < log2.size(); ++i)
            if ((seen += log2[i]) >= want) {
                const std::size_t k = i / 64 + 13, sub = i % 64;
                return std::min(max, ((std::uint64_t(65) + sub) << (k - 6)) - 1);
            }
        return max;
    }
    static double overhead_ticks() {
        std::vector<std::uint64_t> d(1 << 16);
        for (auto& x : d) {
            const std::uint64_t a = ticks();
            x = ticks() - a;
        }
        std::nth_element(d.begin(), d.begin() + std::ptrdiff_t(d.size() / 2), d.end());
        return double(d[d.size() / 2]);
    }
    // {"n":..,"mean_ns":..,"p50_ns":..,...}
    std::string json() const {
        const double k = ns_per_tick();
        char b[512];
        std::snprintf(b, sizeof b,
                      "{\"n\":%llu,\"ns_per_tick\":%.4f,\"overhead_ns\":%.1f,\"mean_ns\":%.1f,\"p50_ns\":%.1f,"
                      "\"p90_ns\":%.1f,\"p99_ns\":%.1f,\"p999_ns\":%.1f,\"p9999_ns\":%.1f,\"max_ns\":%.1f}",
                      (unsigned long long)n, k, overhead_ticks() * k, n ? double(sum) / double(n) * k : 0.0,
                      double(quantile(0.5)) * k, double(quantile(0.9)) * k, double(quantile(0.99)) * k,
                      double(quantile(0.999)) * k, double(quantile(0.9999)) * k, double(max) * k);
        return b;
    }
};

// Percentiles of a few samples (repeated regions): nearest rank.
inline double sample_quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const auto i = std::size_t(std::max(0.0, q * double(v.size()) - 1e-9));
    return v[std::min(v.size() - 1, i)];
}

}  // namespace hft

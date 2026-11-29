// Game server demo: counters, gauges, a latency histogram, and the
// Prometheus text format the admin port serves (GET /metrics).
#ifndef GS_METRICS_HPP
#define GS_METRICS_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace gs {

// Counters several threads add to.
struct Counter {
    std::atomic<std::uint64_t> v{0};
    void add(std::uint64_t n = 1) { v.fetch_add(n, std::memory_order_relaxed); }
    std::uint64_t get() const { return v.load(std::memory_order_relaxed); }
};

// A counter one thread adds to and any thread reads: a plain load and store,
// no locked instruction (the hot counters of a shard thread).
struct LocalCounter {
    std::atomic<std::uint64_t> v{0};
    void add(std::uint64_t n = 1) { v.store(v.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    std::uint64_t get() const { return v.load(std::memory_order_relaxed); }
};

// A value one thread sets and any thread reads.
struct Gauge {
    std::atomic<std::int64_t> v{0};
    void set(std::int64_t x) { v.store(x, std::memory_order_relaxed); }
    void add(std::int64_t n) { v.fetch_add(n, std::memory_order_relaxed); }
    std::int64_t get() const { return v.load(std::memory_order_relaxed); }
};

// The largest value seen so far.
struct MaxGauge {
    std::atomic<std::uint64_t> v{0};
    void observe(std::uint64_t x) {
        std::uint64_t cur = v.load(std::memory_order_relaxed);
        while (x > cur && !v.compare_exchange_weak(cur, x, std::memory_order_relaxed)) {
        }
    }
    std::uint64_t get() const { return v.load(std::memory_order_relaxed); }
};

// The Prometheus text exposition format (version 0.0.4): a HELP and a TYPE
// line once per metric name, then one sample per line.
class PromText {
public:
    void counter(std::string_view name, std::string_view help, double value, std::string_view labels = {}) {
        sample(name, help, "counter", value, labels);
    }
    void gauge(std::string_view name, std::string_view help, double value, std::string_view labels = {}) {
        sample(name, help, "gauge", value, labels);
    }
    const std::string& str() const { return out_; }

    // name="value", with \, " and newlines escaped.
    static std::string label(std::string_view name, std::string_view value) {
        std::string s(name);
        s += "=\"";
        for (char ch : value) {
            if (ch == '\\') s += "\\\\";
            else if (ch == '"') s += "\\\"";
            else if (ch == '\n') s += "\\n";
            else s += ch;
        }
        s += '"';
        return s;
    }

private:
    void sample(std::string_view name, std::string_view help, const char* type, double value, std::string_view labels) {
        if (std::find(seen_.begin(), seen_.end(), name) == seen_.end()) {
            seen_.emplace_back(name);
            out_ += "# HELP ";
            out_ += name;
            out_ += ' ';
            out_ += help;
            out_ += "\n# TYPE ";
            out_ += name;
            out_ += ' ';
            out_ += type;
            out_ += '\n';
        }
        out_ += name;
        if (!labels.empty()) {
            out_ += '{';
            out_ += labels;
            out_ += '}';
        }
        char buf[40];
        std::snprintf(buf, sizeof buf, " %.15g\n", value);
        out_ += buf;
    }
    std::string out_;
    std::vector<std::string> seen_;
};

// This process, from the operating system (Linux /proc; 0 where unknown).
double process_cpu_seconds();       // user + system
std::uint64_t process_rss_bytes();  // resident set
std::uint64_t process_maps();       // memory mappings (vm.max_map_count limits them)
std::uint64_t process_open_fds();
// The samples every process serves.
void process_metrics(PromText& m);

// Log-linear buckets: 8 per power of two, from 1 us to about 70 s. One
// thread records; percentiles are within 1/8 of a power of two (about 9%).
class Histogram {
public:
    void record(std::uint64_t us) {
        ++count_;
        sum_ += us;
        max_ = std::max(max_, us);
        min_ = count_ == 1 ? us : std::min(min_, us);
        ++buckets_[index(us)];
    }
    void merge(const Histogram& o) {
        for (std::size_t i = 0; i < kBuckets; ++i) buckets_[i] += o.buckets_[i];
        if (o.count_) {
            min_ = count_ ? std::min(min_, o.min_) : o.min_;
            max_ = std::max(max_, o.max_);
        }
        count_ += o.count_;
        sum_ += o.sum_;
    }
    std::uint64_t count() const { return count_; }
    std::uint64_t max() const { return max_; }
    std::uint64_t min() const { return min_; }
    double mean() const { return count_ ? double(sum_) / double(count_) : 0.0; }
    // The upper edge of the bucket that holds quantile q.
    std::uint64_t percentile(double q) const {
        if (!count_) return 0;
        const std::uint64_t rank = std::uint64_t(std::ceil(q * double(count_)));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            seen += buckets_[i];
            if (seen >= rank) return std::min(upper(i), max_);
        }
        return max_;
    }

private:
    static constexpr std::size_t kSub = 8;
    static constexpr std::size_t kBuckets = 27 * kSub;
    static std::size_t index(std::uint64_t us) {
        if (us < kSub) return std::size_t(us);
        const int msb = 63 - __builtin_clzll(us);
        const std::size_t sub = std::size_t((us >> (msb - 3)) & (kSub - 1));
        const std::size_t i = std::size_t(msb - 2) * kSub + sub;
        return std::min(i, kBuckets - 1);
    }
    static std::uint64_t upper(std::size_t i) {
        if (i < kSub) return i;
        const std::size_t msb = i / kSub + 2;
        const std::uint64_t sub = i % kSub;
        return ((kSub + sub + 1) << (msb - 3)) - 1;
    }
    std::array<std::uint64_t, kBuckets> buckets_{};
    std::uint64_t count_ = 0;
    std::uint64_t sum_ = 0;
    std::uint64_t max_ = 0;
    std::uint64_t min_ = 0;
};

}  // namespace gs

#endif

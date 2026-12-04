// td_strategy: a reader on the same machine (README section 2).
//
// Every --interval-us it reads the latest publication of the shard state in
// shared memory under a lease (XShmReader::read: in place, no copy; the
// writer leaves that slot alone until the read returns). It reads what a
// strategy reads (top of book, an order found by its number through the
// order-id index in the publication) and checks that the state it holds is
// consistent (td::consistent: a torn read would break it).
//
// The writer changes when a replica takes over: the old one gives the region
// up, the next replica takes it over, and the reader keeps its lease entry
// and reads on; until then it reads the last publication. On SIGTERM it reads
// once more and writes the digest of what it read last (run_demo.sh compares
// it with the session's end).
#include "td/book.hpp"
#include "td/net.hpp"
#include "xbuffer_shm_publish.hpp"

#include <cstdio>
#include <optional>

using namespace td;

int main(int argc, char** argv) {
    const Args args(argc, argv);
    const std::string name = args.str("shm");
    const std::uint64_t interval_ns = args.num("interval-us", 1000) * 1000u;
    StatsFile stats(args.str("stats"));
    install_signals();
#if XBUFFER_SHM_PUBLISH
    std::optional<XShmReader<ShardState>> reader;
    Samples read_us;
    std::uint64_t reads = 0, inconsistent = 0, generations = 0, last_generation = 0, last_seq = 0, last_digest = 0;
    std::uint64_t last_change_ns = 0, max_stale_ns = 0, failed = 0;
    std::uint64_t next_report = now_ns() + 1000000000u;
    bool final_read = false;
    std::string open_error;  // why the region did not open (it may not exist yet)

    auto read_once = [&](bool with_digest) {
        const std::uint64_t t0 = now_ns();
        bool ok = true;
        std::uint64_t seq = 0, d = 0;
        Quote best{};
        const XStatus r = reader->read([&](const XView<ShardState>& v) {
            const ShardState& s = *v;
            ok = consistent(s);
            seq = s.seq;
            if (!s.quotes.empty()) best = s.quotes[0];
            if (with_digest) d = digest(s);
        });
        const std::uint64_t t1 = now_ns();
        if (!r) {
            if (r.code() != XErrc::no_root) ++failed;
            return;
        }
        read_us.add(double(t1 - t0) / 1000.0);
        ++reads;
        if (!ok) ++inconsistent;
        if (reader->generation() != last_generation) {
            if (last_change_ns) max_stale_ns = (std::max)(max_stale_ns, t1 - last_change_ns);
            last_change_ns = t1;
            last_generation = reader->generation();
            ++generations;
        }
        last_seq = seq;
        if (with_digest) last_digest = d;
        if (t1 >= next_report) {
            next_report = t1 + 1000000000u;
            std::printf("strategy: seq %llu, %.4s bid %lld x %llu ask %lld x %llu; %llu reads, read p50 %.2f us\n",
                        static_cast<unsigned long long>(seq), best.symbol, static_cast<long long>(best.bid_price),
                        static_cast<unsigned long long>(best.bid_qty), static_cast<long long>(best.ask_price),
                        static_cast<unsigned long long>(best.ask_qty), static_cast<unsigned long long>(reads),
                        read_us.percentile(0.5));
            std::fflush(stdout);
        }
    };

    for (;;) {
        if (term_requested()) {
            if (reader) read_once(true);
            final_read = reader.has_value();
            break;
        }
        if (!reader) {
            if (auto opened = XShmReader<ShardState>::open(name)) {
                reader.emplace(std::move(*opened));
                std::printf("strategy: reading %s (schema version %d)\n", name.c_str(), kSchemaVersion);
                std::fflush(stdout);
            } else if (opened.error().message != open_error) {
                open_error = opened.error().message;
                std::printf("strategy: %s does not open: %s\n", name.c_str(), open_error.c_str());
                std::fflush(stdout);
            }
        }
        if (reader) read_once(false);
        sleep_ns(reader ? interval_ns : 50000000u);
    }
    stats.put("schema", std::uint64_t(kSchemaVersion));
    stats.put("reads", reads);
    stats.put("inconsistent", inconsistent);
    stats.put("failed", failed);
    stats.put("generations", generations);
    stats.put("read_us_p50", read_us.percentile(0.5));
    stats.put("read_us_p99", read_us.percentile(0.99));
    stats.put("max_stale_ms", double(max_stale_ns) / 1e6);
    stats.put("last_seq", last_seq);
    stats.put("last_digest", final_read ? hex64(last_digest) : std::string("none"));
    stats.write();
    std::printf("strategy: %llu lease reads (p50 %.2f us, p99 %.2f us), %llu inconsistent, %llu publications seen, "
                "longest without a new one %.1f ms\n",
                static_cast<unsigned long long>(reads), read_us.percentile(0.5), read_us.percentile(0.99),
                static_cast<unsigned long long>(inconsistent), static_cast<unsigned long long>(generations),
                double(max_stale_ns) / 1e6);
    return inconsistent == 0 && failed == 0 ? 0 : 1;
#else
    (void)name;
    (void)interval_ns;
    std::printf("strategy: shared memory publication is not available on this platform\n");
    stats.put("reads", std::uint64_t(0));
    stats.write();
    return 0;
#endif
}

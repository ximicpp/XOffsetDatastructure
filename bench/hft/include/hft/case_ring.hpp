// HFT demo, case "ring" (trading plan V5): the hot path's tail latency. A
// feed handler process publishes packets into a ring in shared memory; reader
// processes (strategies) read every field of every update of every packet.
// Each packet is timed on its own, from the publisher's counter read before
// it encodes to the reader's after it has read the last field (end to end),
// from the reader seeing the packet to the end of its read (read), and on
// the publisher's counter alone, from before it encodes to its seeing the
// reader's "done" for that packet (round trip: end to end plus the way back
// of one cache line; needs no agreement between the cores' counters).
//
//   --format raw|fixed|sbe|xo_view   the formats of case hot
//   --packets N     the first N packets of the window (default 2,000,000)
//   --gap-ns G      the publisher starts a packet every G ns (default 2000):
//                   paced, so that the readers keep up and the latency is the
//                   path's, not a queue's
//   --readers R     reader processes (default 2)
//   --cpu C         Linux: the publisher on CPU C, reader r on C + 1 + r
//
// The ring has 1024 slots of 4 KiB; the publisher reuses a slot only once
// every reader is past it, so a reader never sees a slot being rewritten.
// The counters are the time-stamp counter (x86-64, invariant and shared by
// the cores) or the virtual counter (arm64; 41.7 ns steps on Apple M4, so
// only the tail is resolved there). A sample read below zero (cores whose
// counters disagree) counts as zero and is reported: on Apple M4 every
// one-way sample did (the reader's counter behind the publisher's), so there
// the round trip is the measure.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif

#include "hft/args.hpp"
#include "hft/case_hot.hpp"
#include "hft/itch.hpp"
#include "hft/measure.hpp"

namespace hft {

struct RingSlot {
    alignas(64) std::atomic<std::uint64_t> seq;  // packet number + 1 once written
    std::uint64_t t_pub;                         // publisher's counter before it encoded
    Slot slot;
};
struct alignas(64) ReaderState {
    std::atomic<std::uint64_t> done;  // packets this reader has finished
    char pad[56];
};
struct RingShared {
    static constexpr std::size_t kSlots = 1024;
    std::atomic<std::uint32_t> ready;  // readers attached
    std::atomic<std::uint32_t> go;
    ReaderState readers[8];
    char result[8][1024];  // each reader's JSON
    RingSlot slots[kSlots];
};

inline void pin_cpu(int cpu) {
#if defined(__linux__)
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof set, &set);
#else
    (void)cpu;
#endif
}

inline void spin_pause() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

template <class Fmt>
int ring_run(const Args& a, const Feed& feed) {
    const std::size_t packets = std::min<std::size_t>(feed.packets(), std::size_t(a.num("--packets", 2000000)));
    const auto gap = std::chrono::nanoseconds(std::int64_t(a.num("--gap-ns", 2000)));
    const int readers = std::max(1, std::min(8, int(a.num("--readers", 2))));
    const int cpu = int(a.num("--cpu", 1));
    void* mem = mmap(nullptr, sizeof(RingShared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) std::abort();
    auto* sh = new (mem) RingShared{};
    const Update* up = feed.updates.data();

    std::vector<pid_t> kids;
    for (int r = 0; r < readers; ++r) {
        const pid_t pid = fork();
        if (pid < 0) std::abort();
        if (pid == 0) {
            pin_cpu(cpu < 0 ? -1 : cpu + 1 + r);
            Fmt fmt;
            LatHist e2e, rd;
            std::uint64_t digest = 0, negative = 0;
            sh->ready.fetch_add(1);
            while (!sh->go.load(std::memory_order_acquire)) spin_pause();
            e2e.start();
            rd.start();
            for (std::size_t p = 0; p < packets; ++p) {
                const RingSlot& s = sh->slots[p % RingShared::kSlots];
                while (s.seq.load(std::memory_order_acquire) != p + 1) spin_pause();
                const std::uint64_t seen = ticks();
                digest += fmt.read(r, s.slot);
                const std::uint64_t t = ticks();
                if (t >= s.t_pub) e2e.add(t - s.t_pub);
                else {
                    e2e.add(0);
                    ++negative;
                }
                rd.add(t - seen);
                sh->readers[r].done.store(p + 1, std::memory_order_release);
            }
            e2e.stop();
            rd.stop();
            std::snprintf(sh->result[r], sizeof sh->result[r],
                          "{\"reader\":%d,\"digest\":\"%016llx\",\"negative\":%llu,\"e2e\":%s,\"read\":%s}", r,
                          (unsigned long long)digest, (unsigned long long)negative, e2e.json().c_str(),
                          rd.json().c_str());
            _exit(0);
        }
        kids.push_back(pid);
    }
    pin_cpu(cpu);
    Fmt fmt;
    // Round trips: the publisher's own counter at publication, by slot, and
    // the readers' progress it has seen.
    std::vector<std::uint64_t> t_pub(RingShared::kSlots);
    std::vector<LatHist> rtt(static_cast<std::size_t>(readers));
    std::uint64_t seen[8] = {};
    auto poll = [&] {
        for (int r = 0; r < readers; ++r) {
            const std::uint64_t d = sh->readers[r].done.load(std::memory_order_acquire);
            if (d == seen[r]) continue;
            const std::uint64_t now = ticks();
            for (std::uint64_t q = seen[r]; q < d; ++q) rtt[std::size_t(r)].add(now - t_pub[q % RingShared::kSlots]);
            seen[r] = d;
        }
    };
    while (sh->ready.load() != std::uint32_t(readers)) spin_pause();
    for (auto& h : rtt) h.start();
    sh->go.store(1, std::memory_order_release);
    std::uint64_t bytes = 0, waited = 0;
    auto next = std::chrono::steady_clock::now();
    for (std::size_t p = 0; p < packets; ++p) {
        RingSlot& s = sh->slots[p % RingShared::kSlots];
        // The slot is free once every reader is past its previous packet.
        if (p >= RingShared::kSlots) {
            for (int r = 0; r < readers; ++r)
                while (sh->readers[r].done.load(std::memory_order_acquire) + RingShared::kSlots <= p) {
                    ++waited;
                    spin_pause();
                }
        }
        poll();  // before t_pub of this slot is reused
        // Paced; a packet that is late (a wait above) goes at once, without
        // bunching the next ones behind it.
        next += gap;
        if (const auto now = std::chrono::steady_clock::now(); next < now) next = now;
        while (std::chrono::steady_clock::now() < next) {
            poll();
            spin_pause();
        }
        const std::uint64_t t0 = ticks();
        t_pub[p % RingShared::kSlots] = t0;
        s.t_pub = t0;
        fmt.encode(s.slot, {up + feed.packet_begin[p], up + feed.packet_begin[p + 1]});
        s.seq.store(p + 1, std::memory_order_release);
        bytes += s.slot.size;
    }
    for (bool more = true; more;) {
        poll();
        more = false;
        for (int r = 0; r < readers; ++r) more |= seen[r] < packets;
    }
    for (auto& h : rtt) h.stop();
    bool ok = true;
    for (pid_t k : kids) {
        int st = 0;
        waitpid(k, &st, 0);
        ok &= WIFEXITED(st) && WEXITSTATUS(st) == 0;
    }
    std::string rs;
    for (int r = 0; r < readers; ++r) {
        std::string one(sh->result[r]);
        one.insert(one.size() - 1, ",\"rtt\":" + rtt[std::size_t(r)].json());
        rs += (r ? "," : "") + one;
    }
    // The digest: reader 0's (every reader reads the same packets).
    const std::string d0 = std::string(sh->result[0]).substr(std::string(sh->result[0]).find("\"digest\":\"") + 10, 16);
    std::printf("{\"case\":\"ring\",\"format\":\"%s\",\"packets\":%zu,\"gap_ns\":%lld,\"readers\":%d,"
                "\"bytes_per_packet\":%.2f,\"publisher_waits\":%llu,\"digest\":\"%s\",\"by_reader\":[%s]}\n",
                Fmt::name, packets, (long long)gap.count(), readers, double(bytes) / double(packets),
                (unsigned long long)waited, d0.c_str(), rs.c_str());
    munmap(mem, sizeof(RingShared));
    return ok ? 0 : 1;
}

inline int run_ring(const Args& a, const Feed& feed) {
    const std::string f = a.get("--format", "fixed");
    if (f == "raw") return ring_run<RawFormat>(a, feed);
    if (f == "fixed") return ring_run<FixedFormat>(a, feed);
#if HFT_WITH_SBE
    if (f == "sbe") return ring_run<SbeFormat>(a, feed);
#endif
    if (f == "xo_view") return ring_run<XoViewFormat>(a, feed);
    std::fprintf(stderr, "unknown format %s\n", f.c_str());
    return 2;
}

}  // namespace hft

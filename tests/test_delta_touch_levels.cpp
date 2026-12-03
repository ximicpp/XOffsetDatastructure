// The touch log's levels above its block stamps (xbuffer_arena.hpp,
// DeltaTouchLog: groups of 16 blocks, regions of 64 groups, spans of 64
// regions, each with its latest stamp and the bits of what carries it).
//
// levels_case: random stamps over a log of a 9 MiB image (three spans),
// ranges of one byte to several regions, near and across group, region and
// span edges, period after period; for_each_stamped for every period since
// which a baseline could ask (since + 1 == now, the bits' exact case, and
// older ones) and for cut ends must give the runs a scan of every stamp
// gives.
//
// stream_case: a source of about 9 MiB, period after period of edits that
// touch from none to thousands of places (single fields, clusters, ranges
// across regions, a vector that grows and moves), so that the list
// overflows and the stamps decide. A touched_only copy baseline of it must
// write exactly the delta a whole comparison writes for an identical source
// (same stream), alone (the bits' case) and with a second touched_only
// baseline that sends now and then (the log is shared and older periods are
// asked for); a touches baseline (alone, and shared) must keep its replica
// equal to the source.
#include "../xbuffer.hpp"
#include "../xbuffer_receiver.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace xo = xbuffer;

struct LvRec {
    std::uint64_t id;
    std::int64_t price;
    std::uint32_t qty;
    std::uint32_t flags;
    std::uint64_t ts;
};
XBUFFER_RECORD(LvRec, id, price, qty, flags, ts)

struct LvPool {
    std::uint64_t seq;
    xo::XVector<LvRec> recs;
    xo::XVector<std::uint64_t> tail;
};
XBUFFER_RECORD(LvPool, seq, recs, tail)
XBUFFER_REGISTER_SCHEMA_NAME(LvRec, "test.delta_touch_levels.Rec")
XBUFFER_REGISTER_SCHEMA_NAME(LvPool, "test.delta_touch_levels.Pool")

namespace {

using Log = xo::detail::DeltaTouchLog;
using Runs = std::vector<std::pair<std::size_t, std::size_t>>;

void need(bool ok, const std::string& what) {
    if (ok) return;
    std::cerr << "test_delta_touch_levels: FAILED: " << what << "\n";
    std::exit(1);
}

Runs scan_runs(const std::vector<std::uint32_t>& stamps, std::size_t end, std::uint32_t since) {
    Runs out;
    for (std::size_t i = 0; i < end;) {
        if (stamps[i] <= since) {
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < end && stamps[j] > since) ++j;
        out.emplace_back(i, j);
        i = j;
    }
    return out;
}

Runs level_runs(const Log& log, std::size_t end, std::uint32_t since) {
    Runs out;
    log.for_each_stamped(end, since, [&](std::size_t first, std::size_t last) { out.emplace_back(first, last); });
    return out;
}

void levels_case(std::uint64_t seed) {
    constexpr std::size_t image = std::size_t(9) << 20;
    constexpr std::size_t region_bytes = Log::block * Log::group * Log::region;
    constexpr std::size_t span_bytes = region_bytes * Log::span;
    std::mt19937_64 rng(seed);
    Log log;
    need(log.reserve(image / Log::block - 1u), "levels: reserve");
    std::size_t asked = 0, exact = 0;
    for (std::uint32_t period = 1; period <= 60; ++period) {
        log.now = period;
        const std::size_t touches = std::size_t(1) << (rng() % 12);  // 1 .. 2048
        for (std::size_t t = 0; t < touches; ++t) {
            std::size_t at = 0, bytes = 1;
            switch (rng() % 6) {
            case 0:  // a field anywhere
                at = rng() % image;
                bytes = 1 + rng() % 16;
                break;
            case 1:  // near a region or span edge, often across it
                at = (rng() % 2 ? span_bytes * (1 + rng() % 2) : region_bytes * (1 + rng() % 143)) - rng() % 200;
                bytes = 1 + rng() % 400;
                break;
            case 2:  // a range over groups and regions
                at = rng() % image;
                bytes = 1 + rng() % (3 * region_bytes);
                break;
            case 3:  // the first and the last blocks
                at = rng() % 2 ? rng() % 128 : image - 1 - rng() % 128;
                bytes = 1;
                break;
            default:  // clustered: a few groups
                at = (rng() % 4) * (image / 4) + rng() % 4096;
                bytes = 1 + rng() % 128;
                break;
            }
            if (at >= image) at = image - 1;
            if (bytes > image - at) bytes = image - at;
            log.stamp(static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(bytes));
        }
        need(log.stamps.size() == image / Log::block, "levels: the stamps grew");
        // Every since a baseline could hold, and cut ends.
        for (int q = 0; q < 6; ++q) {
            const std::uint32_t since = q == 0 ? period - 1u : q == 1 ? 0u : std::uint32_t(rng() % period);
            std::size_t end = log.stamps.size();
            if (q >= 3) end = rng() % 2 ? rng() % (end + 1) : end - rng() % 2000;
            const Runs want = scan_runs(log.stamps, end, since), got = level_runs(log, end, since);
            need(got == want, "levels: seed " + std::to_string(seed) + " period " + std::to_string(period) + " since " +
                                  std::to_string(since) + " end " + std::to_string(end) + ": " +
                                  std::to_string(got.size()) + " runs, a scan finds " + std::to_string(want.size()));
            ++asked;
            exact += since + 1u == period;
        }
    }
    need(asked > 0 && exact > 0, "levels: a case was never asked");
    // After restart the levels are empty: nothing is stamped since 0.
    log.restart(1, 2);
    need(log.reserve(image / Log::block - 1u), "levels: reserve after restart");
    need(level_runs(log, log.stamps.size(), 0).empty(), "levels: stamps after restart");
}

std::string payload_of(const xo::XUntypedBuffer& b) {
    const auto* sm = b.arena();
    return std::string(static_cast<const char*>(b.get_address()), static_cast<std::size_t>(sm->used_end));
}
template <class T> std::string payload_of(const xo::XBuffer<T>& b) { return payload_of(b.raw()); }

struct StreamTotals {
    std::size_t deltas = 0, many = 0, second = 0, grown = 0;
} totals;

// mode: bit 0 = a second touched_only baseline sends now and then (shared
// log); bit 1 = the first baseline is a touches one (else a copy one).
void stream_case(std::uint64_t seed, int mode, int periods) {
    const std::string name = "stream seed " + std::to_string(seed) + " mode " + std::to_string(mode);
    const bool shared = (mode & 1) != 0, touches = (mode & 2) != 0;
    const auto cap = xo::maximum_capacity(std::size_t(1) << 30).with_growth(xo::XGrowPolicy::Automatic);
    constexpr std::size_t n = (std::size_t(9) << 20) / sizeof(LvRec);
    // Two sources edited identically: a gets the touched_only (or touches)
    // deltas, w the whole comparison.
    auto a = xo::XBuffer<LvPool>::create(std::size_t(10) << 20, cap);
    auto w = xo::XBuffer<LvPool>::create(std::size_t(10) << 20, cap);
    for (auto* src : {&a, &w}) {
        need(bool(src->edit([&](LvPool& p) {
                 p.recs.reserve(n);
                 for (std::size_t i = 0; i < n; ++i) p.recs.push_back(LvRec{i + 1, std::int64_t(i * 7), 1, 0, 0});
             })),
             name + ": fill");
    }
    xo::XDeltaBaseline ab(touches ? xo::XDeltaRecord::touches : xo::XDeltaRecord::copy, seed * 2 + 1);
    xo::XDeltaBaseline wb(seed * 2 + 1), sb(seed * 4 + 3);
    xo::XDeltaOptions touched;
    touched.touched_only = true;
    xo::XReceiver<xo::XLink::server_peer> rx(cap);
    xo::XBuffer<LvPool> ra, rs;
    xo::XDeltaCursor ca, cs;
    std::string da, dw, ds;
    const auto apply = [&](xo::XBuffer<LvPool>& rep, xo::XDeltaCursor& cur, const std::string& d, const std::string& at) {
        if (d.empty()) return;
        const xo::XStatus r = rx.apply_delta(rep, d, cur);
        need(bool(r), at + ": delta rejected: " + (r ? std::string() : r.error().message));
    };
    std::mt19937_64 ea(seed), ew(seed), pick(seed ^ 0x9e3779b97f4a7c15ull);
    const auto edit = [&](xo::XBuffer<LvPool>& buf, std::mt19937_64& rng, std::size_t count) {
        need(bool(buf.edit([&](LvPool& p) {
                 p.seq += 1;
                 buf.touch(&p.seq, sizeof p.seq);
                 const std::size_t size = p.recs.size();
                 for (std::size_t t = 0; t < count; ++t) {
                     switch (rng() % 8) {
                     case 0: {  // a cluster of records
                         const std::size_t at = rng() % size, k = 1 + rng() % 64;
                         for (std::size_t i = at; i < at + k && i < size; ++i) p.recs[i].price += 1;
                         buf.touch(&p.recs[at], sizeof(LvRec) * (std::min)(k, size - at));
                     } break;
                     case 1: {  // a range of a few regions, every byte of it rewritten
                         const std::size_t at = rng() % size, k = (std::min)(size - at, std::size_t(1 + rng() % 6000));
                         for (std::size_t i = at; i < at + k; ++i) p.recs[i].ts += 3;
                         buf.touch(&p.recs[at], sizeof(LvRec) * k);
                     } break;
                     case 2: {  // a touch of a record that does not change it
                         buf.touch(p.recs[rng() % size]);
                     } break;
                     default: {  // one field
                         LvRec& r = p.recs[rng() % size];
                         buf.touch_set(r.qty, r.qty + 1u + std::uint32_t(rng() % 5));
                     } break;
                     }
                 }
                 if (rng() % 4 == 0) {  // the tail grows (and moves past its capacity)
                     p.tail.push_back(rng());
                     buf.touch(p.tail);
                 }
             })),
             name + ": edit");
    };
    const auto send = [&](const std::string& at) {
        const auto sa = a.save_delta_into(da, ab, touched);
        if (!touches) {
            const auto sw = w.save_delta_into(dw, wb);
            need(da == dw && sa.empty == sw.empty && sa.key == sw.key && sa.blocks == sw.blocks,
                 at + ": the touched_only delta differs from the whole comparison");
        }
        apply(ra, ca, da, at);
        need(payload_of(ra) == payload_of(a), at + ": the replica differs");
        ++totals.deltas;
    };
    send(name + " key");
    if (shared) {
        a.save_delta_into(ds, sb, touched);
        apply(rs, cs, ds, name + " second key");
    }
    const std::size_t counts[] = {0, 3, 24, 30, 200, 1500, 4000};
    for (int period = 0; period < periods; ++period) {
        const std::string at = name + " period " + std::to_string(period);
        const std::size_t count = counts[pick() % std::size(counts)];
        const std::size_t tail = a.read([](const LvPool& p) { return p.tail.capacity(); });
        edit(a, ea, count);
        if (!touches) edit(w, ew, count);
        totals.grown += a.read([](const LvPool& p) { return p.tail.capacity(); }) != tail;
        totals.many += count > Log::run_capacity;
        send(at);
        if (shared && pick() % 3 == 0) {
            a.save_delta_into(ds, sb, touched);
            apply(rs, cs, ds, at + " (second)");
            need(payload_of(rs) == payload_of(a), at + ": the second replica differs");
            ++totals.second;
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    const int seeds = argc > 1 ? std::atoi(argv[1]) : 3;
    const int periods = argc > 2 ? std::atoi(argv[2]) : 24;
    for (int s = 0; s < seeds; ++s) levels_case(20261203u + std::uint64_t(s));
    for (int s = 0; s < seeds; ++s)
        for (int mode = 0; mode < 4; ++mode) stream_case(20261204u + std::uint64_t(s), mode, periods);
    need(totals.many > 0 && totals.second > 0 && totals.grown > 0, "stream: a path was never taken");
    std::cout << "test_delta_touch_levels: " << seeds << " seeds; " << totals.deltas << " deltas (" << totals.many
              << " past the list), " << totals.second << " from a second baseline, " << totals.grown
              << " with the tail moved\n";
    return 0;
}

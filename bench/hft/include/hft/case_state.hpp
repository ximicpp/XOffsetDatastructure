// HFT demo, case "state" (claim C): the state service keeps the order books of
// the busiest instruments and the metrics row of every instrument, and
// applies every update of the window in place.
//
//   xo     hft::State in one XBuffer<State>, updated inside one edit() scope
//   std    hft::StdState (std::vector), the form the encoding formats decode into
//   cista  hft::cm::State (cista offset vectors)
//   pool   hft::PoolState: the hand-written fixed-capacity pool
//   xo_pool_kv20, xo_pool_kv19, xo_pool_s20, xo_pool_s19, xo_pool_ext
//          the pool's layout in one XBuffer (xpool.hpp), with the order index
//          in the buffer (key and slot, or slot alone; 2^20 or 2^19 entries
//          reserved) or outside it (ext)
//
// Phases: "seed" (the orders resting when the window opens) and "apply" (the
// window). Only "apply" is the result; both are measured. With --lat 1 every
// update of the window is timed on its own (LatHist, measure.hpp) and the
// line carries the latency percentiles; the total is then not comparable with
// a run without --lat (the counter reads cost about as much as an update).
//
// Trading plan L6 (the xo_pool forms only): --pretouch 1 prefaults the
// buffer (XBuffer<T>::prefault(), timed by pretouch.hpp) after the state is
// sized and before the seed, as a process would before the open. The line then carries the window's
// page faults and preemptions, the buffer's size and the peak resident size,
// and with --lat the slowest updates (StallTrace). --faults 1 (implies --lat)
// also reads the fault count around every update, outside the timed reads,
// and notes whether the update changed a capacity of the state (a pool or
// level array, or the index, grew or moved): it says what each stall was.
// The extra reads slow the run down, so its percentiles are not the result.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "hft/apply.hpp"
#include "hft/args.hpp"
#include "hft/itch.hpp"
#include "hft/measure.hpp"
#include "hft/model.hpp"
#include "hft/pool.hpp"
#include "hft/pretouch.hpp"
#include "hft/xpool.hpp"
#if __has_include(<cista/serialization.h>)
#include <cista/serialization.h>
#include "hft/cista_model.hpp"
#define HFT_WITH_CISTA 1
#endif

namespace hft {

struct BookStats {
    std::size_t levels = 0, orders = 0, max_queue = 0;
};

template <class S>
BookStats book_stats(const S& s) {
    BookStats st;
    for (std::size_t bi = 0; bi < s.books.size(); ++bi)
        for (const auto* lv : {&s.books[bi].bids, &s.books[bi].asks})
            for (std::size_t i = 0; i < lv->size(); ++i) {
                const std::size_t n = (*lv)[i].orders.size();
                ++st.levels;
                st.orders += n;
                st.max_queue = std::max(st.max_queue, n);
            }
    return st;
}
inline BookStats book_stats(const PoolState& p) {
    BookStats st;
    for (const PoolBook& b : p.books)
        for (int s = 0; s < 2; ++s)
            for (const PoolLevel& L : b.lv[s]) {
                ++st.levels;
                st.orders += L.count;
                st.max_queue = std::max<std::size_t>(st.max_queue, L.count);
            }
    return st;
}

template <class S>
BookStats book_stats_xpool(const S& s) {
    BookStats st;
    for (std::size_t bi = 0; bi < s.books.size(); ++bi)
        for (const auto* lv : {&s.books[bi].bids, &s.books[bi].asks})
            for (std::size_t i = 0; i < lv->size(); ++i) {
                const std::size_t n = (*lv)[i].count;
                ++st.levels;
                st.orders += n;
                st.max_queue = std::max(st.max_queue, n);
            }
    return st;
}

// "xo_pool_kv20" -> index "kv", 2^20 entries; "xo_pool_ext" -> "ext".
struct XPoolKind {
    std::string ix;
    std::size_t slots = 0;
};
inline bool xpool_kind(const std::string& m, XPoolKind& k) {
    const std::string pre = "xo_pool_";
    if (m.compare(0, pre.size(), pre) != 0) return false;
    const std::string rest = m.substr(pre.size());
    if (rest == "ext") {
        k = {"ext", 0};
        return true;
    }
    const auto d = rest.find_first_of("0123456789");
    if (d == std::string::npos) return false;
    k.ix = rest.substr(0, d);
    k.slots = std::size_t(1) << std::atoi(rest.c_str() + d);
    return k.ix == "kv" || k.ix == "s" || k.ix == "x";
}
// Calls f.template operator()<State, Index>() for the kind.
template <class F>
bool with_xpool(const XPoolKind& k, F&& f) {
    if (k.ix == "kv") f.template operator()<XPoolStateK, KeyIx>();
    else if (k.ix == "s") f.template operator()<XPoolStateS, SlotIx>();
    else if (k.ix == "x") f.template operator()<XPoolStateX, XIx>();
    else if (k.ix == "ext") f.template operator()<XPoolStateE, ExtIx>();
    else return false;
    return true;
}

// The window's slowest updates and what they cost the process (trading plan
// L6). `per_update` (--faults 1) reads the fault count and the state's
// capacity signature around every update, outside the timed reads.
struct Stall {
    std::uint64_t ticks = 0;
    std::size_t index = 0;  // the update's number in the window
    char action = 0;
    long faults = -1;  // -1: not traced
    bool grew = false;  // a capacity of the state changed (traced only)
};
struct StallTrace {
    static constexpr std::size_t kTop = 16;
    bool per_update = false;
    std::function<std::uint64_t(const Update&)> capacity;  // per_update: the capacities the update can change
    std::vector<Stall> top;  // the kTop slowest
    std::uint64_t floor = 0;  // the smallest in `top` once it is full
    Usage window;  // during the window: faults, preemptions
    std::uint64_t faulted = 0, grown = 0;  // per_update: updates that faulted, that changed a capacity
    std::uint64_t faulted_grown = 0;      // per_update: updates that did both
    long faults_grown = 0;                // per_update: the faults of the updates that changed a capacity
    LatHist clean, faulty, grown_lat;  // per_update: updates without a fault, with one, that changed a capacity

    void note(std::uint64_t d, std::size_t i, char action, long faults = -1, bool grew = false) {
        if (top.size() == kTop && d <= floor) return;
        const Stall st{d, i, action, faults, grew};
        if (top.size() < kTop) {
            top.push_back(st);
        } else {
            *std::min_element(top.begin(), top.end(), [](const Stall& x, const Stall& y) { return x.ticks < y.ticks; }) = st;
        }
        if (top.size() == kTop)
            floor = std::min_element(top.begin(), top.end(), [](const Stall& x, const Stall& y) { return x.ticks < y.ticks; })->ticks;
    }
    std::string json(double ns_per_tick) const {
        std::vector<Stall> s = top;
        std::sort(s.begin(), s.end(), [](const Stall& x, const Stall& y) { return x.ticks > y.ticks; });
        std::string out = "[";
        char b[160];
        for (const Stall& st : s) {
            std::snprintf(b, sizeof b, "%s{\"ns\":%.0f,\"i\":%zu,\"action\":\"%c\",\"faults\":%ld,\"grew\":%s}",
                          out.size() > 1 ? "," : "", double(st.ticks) * ns_per_tick, st.index, st.action, st.faults,
                          st.grew ? "true" : "false");
            out += b;
        }
        return out + "]";
    }
};

// Seed, then the window; `apply` is the model's whole per-update path. With
// `lat`, each update of the window is timed on its own; with `tr`, the
// slowest are kept and the window's usage counted.
template <class F>
void drive(const Feed& feed, Region& seed, Region& win, LatHist* lat, F&& apply, StallTrace* tr = nullptr) {
    const Update* u = feed.updates.data();
    const std::size_t w0 = feed.seed_end;
    seed.begin();
    for (std::size_t i = 0; i < feed.seed_end; ++i) apply(u[i]);
    seed.end();
    const Usage u0 = tr ? Usage::now() : Usage{};
    win.begin();
    if (lat && tr && tr->per_update) {
        lat->start();
        tr->clean.start();
        tr->faulty.start();
        tr->grown_lat.start();
        long f0 = Usage::now().minflt;
        for (std::size_t i = w0; i < feed.updates.size(); ++i) {
            const std::uint64_t c0 = tr->capacity(u[i]);
            const std::uint64_t t0 = ticks();
            apply(u[i]);
            const std::uint64_t d = ticks() - t0;
            const long f1 = Usage::now().minflt;
            const bool grew = tr->capacity(u[i]) != c0;
            lat->add(d);
            (f1 != f0 ? tr->faulty : tr->clean).add(d);
            if (grew) tr->grown_lat.add(d);
            tr->faulted += f1 != f0;
            tr->grown += grew;
            tr->faulted_grown += grew && f1 != f0;
            if (grew) tr->faults_grown += f1 - f0;
            tr->note(d, i - w0, u[i].action, f1 - f0, grew);
            f0 = f1;
        }
        tr->grown_lat.stop();
        tr->faulty.stop();
        tr->clean.stop();
        lat->stop();
    } else if (lat && tr) {
        lat->start();
        for (std::size_t i = w0; i < feed.updates.size(); ++i) {
            const std::uint64_t t0 = ticks();
            apply(u[i]);
            const std::uint64_t d = ticks() - t0;
            lat->add(d);
            tr->note(d, i - w0, u[i].action);
        }
        lat->stop();
    } else if (lat) {
        lat->start();
        for (std::size_t i = w0; i < feed.updates.size(); ++i) {
            const std::uint64_t t0 = ticks();
            apply(u[i]);
            lat->add(ticks() - t0);
        }
        lat->stop();
    } else {
        for (std::size_t i = w0; i < feed.updates.size(); ++i) apply(u[i]);
    }
    win.end();
    if (tr) {
        const Usage u1 = Usage::now();
        tr->window = {u1.minflt - u0.minflt, u1.nivcsw - u0.nivcsw, u1.maxrss};
    }
}

// What an update of the pool forms can grow or move: its book's pool and
// level arrays, the books array, the index (--faults 1).
template <class S, class Ix>
std::uint64_t xpool_capacity_sig(const S& s, const XPoolApplier<S, Ix>& ap, const Update& u) {
    auto addr = [](const void* p) { return std::uint64_t(reinterpret_cast<std::uintptr_t>(p)); };
    std::uint64_t h = mix(1469598103934665603ull, addr(s.books.data()));
    if constexpr (requires { s.index.mask; }) h = mix(h, s.index.mask);
    const std::int32_t bi = ap.book_of[u.instrument];
    if (bi >= 0) {
        const XPoolBook& b = s.books[std::size_t(bi)];
        h = mix(mix(h, addr(b.pool.data())), b.pool.capacity());
        h = mix(mix(h, addr(b.bids.data())), b.bids.capacity());
        h = mix(mix(h, addr(b.asks.data())), b.asks.capacity());
    }
    return h;
}

// The state's limit: 1 GiB, growing on demand (VM storage: the payload never moves).
inline MaximumCapacity state_capacity() {
    return maximum_capacity(std::size_t(1) << 30).with_growth(XGrowPolicy::Automatic);
}

inline int run_state(const Args& a, const Feed& feed) {
    const std::string model = a.get("--model", "xo");
    const std::string ir = a.get("--ir", "apply");
    const auto books = busiest_instruments(feed, std::size_t(a.num("--books", 64)));
    Region seed{"seed", &ir}, win{"apply", &ir};
    LatHist hist;
    LatHist* lat = a.num("--lat", 0) != 0 ? &hist : nullptr;
    std::uint64_t digest = 0;
    std::size_t snapshot_bytes = 0;
    BookStats st;
    XPoolKind xk;
    std::string l6;  // the L6 fields (pool forms)
    if (xpool_kind(model, xk)) {
        const bool pre = a.num("--pretouch", 0) != 0;
        StallTrace tr;
        tr.per_update = a.num("--faults", 0) != 0;
        if (tr.per_update) lat = &hist;
        PretouchResult pt;
        std::size_t buffer_bytes = 0;
        with_xpool(xk, [&]<class S, class Ix>() {
            auto buf = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
            XPoolApplier<S, Ix> ap;
            if (!buf.edit([&](S& s) {
                    ap.init(s, feed.symbol, books, xk.slots);
                    if (pre) pt = pretouch(buf);  // before the open: the state is sized, the seed not loaded
                    if (tr.per_update) tr.capacity = [&](const Update& u) { return xpool_capacity_sig(s, ap, u); };
                    drive(feed, seed, win, lat, [&](const Update& u) { ap.apply(s, u); }, &tr);
                }))
                std::abort();
            buffer_bytes = buf.raw().get_size();
            buf.read([&](const S& s) {
                digest = digest_xpool(s);
                st = book_stats_xpool(s);
            });
            std::string wire;
            buf.save_compact_into(wire);  // what a late joiner gets (case join)
            snapshot_bytes = wire.size();
        });
        const double k = lat ? lat->ns_per_tick() : 1.0;
        char b[512];
        std::snprintf(b, sizeof b,
                      ",\"pretouch\":%s,\"pretouch_method\":\"%s\",\"pretouch_bytes\":%zu,\"pretouch_pages\":%zu,\"page_bytes\":%zu,"
                      "\"pretouch_ns\":%.0f,\"pretouch_faults\":%ld,\"window_faults\":%ld,\"window_preemptions\":%ld,"
                      "\"buffer_bytes\":%zu,\"peak_rss_bytes\":%ld,\"retire_discard_bytes\":%zu,\"traced\":%s",
                      pre ? "true" : "false", pt.method, pt.bytes, pt.pages, pt.page, pt.ns, pt.faults, tr.window.minflt,
                      tr.window.nivcsw, buffer_bytes, peak_rss_bytes(), retire_discard_bytes,
                      tr.per_update ? "true" : "false");
        l6 = b;
        if (lat) l6 += ",\"stalls\":" + tr.json(k);
        if (tr.per_update) {
            std::snprintf(b, sizeof b,
                          ",\"faulted_updates\":%llu,\"grown_updates\":%llu,\"faulted_grown_updates\":%llu,"
                          "\"faults_in_grown\":%ld",
                          (unsigned long long)tr.faulted, (unsigned long long)tr.grown,
                          (unsigned long long)tr.faulted_grown, tr.faults_grown);
            l6 += b;
            l6 += ",\"lat_clean\":" + tr.clean.json() + ",\"lat_faulted\":" + tr.faulty.json() +
                  ",\"lat_grown\":" + tr.grown_lat.json();
        }
    } else if (model == "xo") {
        auto buf = XBuffer<State>::create(std::size_t(16) << 20, state_capacity());
        Applier<State> ap;
        // One pin scope for the whole run: its plain reference cannot dangle.
        const bool ok = buf.edit([&](State& s) {
            init_state(s, feed.symbol, books);
            ap.index(s);
            drive(feed, seed, win, lat, [&](const Update& u) { ap.apply(s, u); });
        });
        if (!ok) std::abort();
        buf.read([&](const State& s) {
            digest = digest_state(s);
            st = book_stats(s);
        });
        std::string wire;
        buf.save_verified_into(wire);  // what a late joiner gets (case join)
        snapshot_bytes = wire.size();
    } else if (model == "std") {
        StdState s;
        init_state(s, feed.symbol, books);
        Applier<StdState> ap;
        ap.index(s);
        drive(feed, seed, win, lat, [&](const Update& u) { ap.apply(s, u); });
        digest = digest_state(s);
        st = book_stats(s);
    } else if (model == "pool") {
        PoolState p;
        p.init(feed.symbol, books, kPoolOrders, kPoolLevels);
        drive(feed, seed, win, lat, [&](const Update& u) { p.apply(u); });
        digest = p.digest();
        st = book_stats(p);
        std::string snap;
        p.snapshot(snap);
        snapshot_bytes = snap.size();
#if HFT_WITH_CISTA
    } else if (model == "cista") {
        cm::State s{};
        init_state(s, feed.symbol, books);
        Applier<cm::State> ap;
        ap.index(s);
        drive(feed, seed, win, lat, [&](const Update& u) { ap.apply(s, u); });
        digest = digest_state(s);
        st = book_stats(s);
        snapshot_bytes = cista::serialize<cista::mode::NONE>(s).size();
#endif
    } else {
        std::fprintf(stderr, "unknown model %s\n", model.c_str());
        return 2;
    }
    const std::size_t n = feed.updates.size() - feed.seed_end;
    std::printf("{\"case\":\"state\",\"model\":\"%s\",\"books\":%zu,\"seed\":%zu,\"updates\":%zu,"
                "\"seed_ns\":%.0f,\"apply_ns\":%.0f,\"ns_per_update\":%.2f,\"levels\":%zu,\"orders\":%zu,"
                "\"max_queue\":%zu,\"snapshot_bytes\":%zu,\"digest\":\"%016llx\",\"lat\":%s%s}\n",
                model.c_str(), books.size(), feed.seed_end, n, seed.ns, win.ns, win.ns / double(n), st.levels,
                st.orders, st.max_queue, snapshot_bytes, (unsigned long long)digest, lat ? lat->json().c_str() : "null",
                l6.c_str());
    return 0;
}

}  // namespace hft

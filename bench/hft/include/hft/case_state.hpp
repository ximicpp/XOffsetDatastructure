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
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "hft/apply.hpp"
#include "hft/args.hpp"
#include "hft/itch.hpp"
#include "hft/measure.hpp"
#include "hft/model.hpp"
#include "hft/pool.hpp"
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

// Seed, then the window; `apply` is the model's whole per-update path. With
// `lat`, each update of the window is timed on its own.
template <class F>
void drive(const Feed& feed, Region& seed, Region& win, LatHist* lat, F&& apply) {
    const Update* u = feed.updates.data();
    seed.begin();
    for (std::size_t i = 0; i < feed.seed_end; ++i) apply(u[i]);
    seed.end();
    win.begin();
    if (lat) {
        lat->start();
        for (std::size_t i = feed.seed_end; i < feed.updates.size(); ++i) {
            const std::uint64_t t0 = ticks();
            apply(u[i]);
            lat->add(ticks() - t0);
        }
        lat->stop();
    } else {
        for (std::size_t i = feed.seed_end; i < feed.updates.size(); ++i) apply(u[i]);
    }
    win.end();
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
    if (xpool_kind(model, xk)) {
        with_xpool(xk, [&]<class S, class Ix>() {
            auto buf = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
            XPoolApplier<S, Ix> ap;
            if (!buf.edit([&](S& s) {
                    ap.init(s, feed.symbol, books, xk.slots);
                    drive(feed, seed, win, lat, [&](const Update& u) { ap.apply(s, u); });
                }))
                std::abort();
            buf.read([&](const S& s) {
                digest = digest_xpool(s);
                st = book_stats_xpool(s);
            });
            std::string wire;
            buf.save_compact_into(wire);  // what a late joiner gets (case join)
            snapshot_bytes = wire.size();
        });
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
                "\"max_queue\":%zu,\"snapshot_bytes\":%zu,\"digest\":\"%016llx\",\"lat\":%s}\n",
                model.c_str(), books.size(), feed.seed_end, n, seed.ns, win.ns, win.ns / double(n), st.levels,
                st.orders, st.max_queue, snapshot_bytes, (unsigned long long)digest, lat ? lat->json().c_str() : "null");
    return 0;
}

}  // namespace hft

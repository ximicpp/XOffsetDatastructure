// HFT demo, case "replica" (trading plan V2): a primary state service keeps
// a replica byte for byte equal to it, so that late joiners, checkpoints and
// a takeover can come from the replica and the primary never stalls for a
// snapshot.
//
//   --form F       the state: one of the XBuffer pool forms of case state
//                  (xpool.hpp; default xo_pool_kv20)
//   --period-ms P  every P ms of feed time the primary writes one delta of
//                  what its updates touched (XDeltaOptions::touched_only, a
//                  copy baseline) and the replica applies it (XReceiver on a
//                  server_peer link: admit)
//   --record R     the baseline: copy (default; the delta carries the touched
//                  bytes that differ from a copy of the payload) or touches
//                  (no copy: the delta carries every touched byte, compared
//                  with nothing)
//   --digest-every N  every Nth delta also carries the payload's digest,
//                  which the replica checks (one hash pass on each side);
//                  those deltas are reported apart
//   --promote-at X the primary stops after the period that holds fraction X
//                  of the window (0: never): the replica is cloned into a
//                  writable buffer, the new primary, which sends a key delta
//                  to a new replica and goes on; the new primary's digest must
//                  equal the old primary's last
//   --standby 1    (trading plan L6) the takeover copies the replica into a
//                  standby buffer created at the open, with the primary's size
//                  and limit (clone_into), instead of a new one (clone())
//   --pretouch 1   (L6) the primary is prefaulted once it is sized, before
//                  the seed, and so is the standby (prefault(), pretouch.hpp)
//
// The L6 fields: the minor page faults of the takeover's copy and of the
// primary's own updates (read around each period's edit, outside the timed
// part) before and after the takeover, and the primary's period time after
// it apart.
//
// The alternative is to replicate the event stream: the replica receives the
// period's updates (48-byte fixed messages) and applies them itself. Both are
// measured on the same periods: bytes (and zstd level 3, not timed, when
// built with zstd), the primary's encode time, the replica's apply time.
//
//   --replay-only 1  the replica of the default replication alone, on a core
//                  of its own: it applies the stream's updates in the same
//                  periods (one edit each, prefaulted when --pretouch 1),
//                  with no primary and no delta beside it to share its
//                  caches; prints a "replay" row (the trading scorecard's
//                  cell 3 time; its instruction count is "event_apply")
//
// Built with HFT_IR, --ir PHASE counts one phase over every period:
// "primary" (the primary's updates, with their touches), "encode" (the
// primary's delta), "apply" (the replica applying it), "event_apply" (the
// event-stream replica applying the period's updates). The trading scorecard
// runs it with --digest-every 0.
// The seed (orders resting at the open) is applied before the first period
// and sent as the first, key delta; it is reported apart.
#pragma once
#include <chrono>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "hft/apply.hpp"
#include "hft/args.hpp"
#include "hft/case_state.hpp"
#include "hft/itch.hpp"
#include "hft/measure.hpp"
#include "hft/model.hpp"
#include "hft/pretouch.hpp"
#include "hft/xpool.hpp"
#if __has_include(<zstd.h>) && !defined(HFT_NO_ZSTD)
#include <zstd.h>
#define HFT_WITH_ZSTD 1
#endif

namespace hft {

// zstd level 3 size of `n` bytes (0 without zstd).
struct Zstd3 {
#if HFT_WITH_ZSTD
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
    std::string out;
    ~Zstd3() { ZSTD_freeCCtx(cctx); }
    std::size_t size(const void* p, std::size_t n) {
        if (n == 0) return 0;
        out.resize(ZSTD_compressBound(n));
        const std::size_t r = ZSTD_compressCCtx(cctx, out.data(), out.size(), p, n, 3);
        return ZSTD_isError(r) ? 0 : r;
    }
#else
    std::size_t size(const void*, std::size_t) { return 0; }
#endif
};

struct Pcts {
    std::vector<double> v;
    void add(double x) { v.push_back(x); }
    std::string json() const {
        double sum = 0, mx = 0;
        for (double x : v) {
            sum += x;
            mx = std::max(mx, x);
        }
        char b[256];
        std::snprintf(b, sizeof b, "{\"n\":%zu,\"mean\":%.0f,\"p50\":%.0f,\"p90\":%.0f,\"p99\":%.0f,\"p999\":%.0f,\"max\":%.0f}",
                      v.size(), v.empty() ? 0.0 : sum / double(v.size()), sample_quantile(v, 0.5), sample_quantile(v, 0.9),
                      sample_quantile(v, 0.99), sample_quantile(v, 0.999), mx);
        return b;
    }
};

inline void must(const XStatus& r, const char* what) {
    if (r) return;
    std::fprintf(stderr, "%s: %s\n", what, std::string(r.error().message).c_str());
    std::abort();
}

inline double ns_since(std::chrono::steady_clock::time_point t0) {
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

template <class S, class Ix>
int replica_run(const Args& a, const Feed& feed, const std::vector<std::uint32_t>& books, const std::string& form,
                std::size_t slots) {
    using clock = std::chrono::steady_clock;
    const double period_ms = a.num("--period-ms", 1);
    const auto period_ns = std::uint64_t(period_ms * 1e6);
    const auto digest_every = std::size_t(a.num("--digest-every", 1000));
    const double promote_at = a.num("--promote-at", 0.5);
    const std::string record_name = a.get("--record", "copy");
    const XDeltaRecord record = record_name == "touches" ? XDeltaRecord::touches : XDeltaRecord::copy;
    const Update* up = feed.updates.data();
    const std::size_t n = feed.updates.size();
#if defined(HFT_IR)
    const std::string ir = a.get("--ir", "");
    Region ir_primary{"primary", &ir}, ir_encode{"encode", &ir}, ir_apply{"apply", &ir}, ir_event{"event_apply", &ir};
#define HFT_IR_REGION(r, ...) (r).time([&] { __VA_ARGS__; })
#else
#define HFT_IR_REGION(r, ...) __VA_ARGS__
#endif

    const bool pre = a.num("--pretouch", 0) != 0;
    const bool use_standby = a.num("--standby", 0) != 0;
    // The primary and its applier; the event-stream replica applies the same
    // updates to its own state.
    auto primary = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
    XPoolApplier<S, Ix> ap;
    auto evrep = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
    XPoolApplier<S, Ix> evap;
    PretouchResult pt_primary, pt_standby;
    for (auto* p : {&primary, &evrep}) {
        auto& apx = p == &primary ? ap : evap;
        if (!p->edit([&](S& s) {
                apx.init(s, feed.symbol, books, slots);
                if (pre && p == &primary) pt_primary = pretouch(primary);
                for (std::size_t i = 0; i < feed.seed_end; ++i) apx.apply(s, up[i]);
            }))
            std::abort();
    }
    // L6: the takeover's target, made (and touched) before the open.
    std::optional<XBuffer<S>> standby;
    if (use_standby) {
        standby.emplace(XBuffer<S>::create(std::size_t(64) << 20, state_capacity()));
        if (pre) pt_standby = pretouch(*standby);
    }
    XReceiver<XLink::server_peer> rx(state_capacity());
    XBuffer<S> replica;
    XDeltaCursor cursor;
    XDeltaBaseline base{record};
    std::string d;
    Zstd3 z;

    // Key delta: the state at the open.
    auto t0 = clock::now();
    primary.save_delta_into(d, base);
    const double key_encode_ns = ns_since(t0);
    const std::size_t key_bytes = d.size(), key_zstd = z.size(d.data(), d.size());
    t0 = clock::now();
    must(rx.apply_delta(replica, d, cursor), "key delta");
    const double key_apply_ns = ns_since(t0);

    Pcts enc, app, ev_app, dbytes, prim;  // per delta (deltas without digest)
    Pcts prim_before, prim_after;          // the primary's period time before and after the takeover
    long prim_faults_before = 0, prim_faults_after = 0, clone_faults = 0;
    std::size_t clone_target_bytes = 0;
    Pcts enc_dig, app_dig;                // deltas with digest
    std::uint64_t delta_total = 0, delta_zstd = 0, ev_total = 0, ev_zstd = 0, prim_ns = 0, updates = 0, deltas = 0;
    std::vector<std::uint64_t> delta_per_s, ev_per_s;  // bytes by second of feed time
    const std::size_t promote_i =
        promote_at > 0 ? feed.seed_end + std::size_t(double(n - feed.seed_end) * promote_at) : std::size_t(-1);
    bool promoted = false;
    double clone_ns = 0, promote_key_encode_ns = 0, promote_key_apply_ns = 0, promote_index_ns = 0;
    std::size_t promote_key_bytes = 0;
    std::uint64_t promote_old = 0, promote_new = 0;  // the old primary's last digest, the new primary's first
    XDeltaOptions opt;
    opt.touched_only = true;

    std::size_t i = feed.seed_end;
    while (i < n) {
        // One period: the updates whose feed time falls in it.
        const std::uint64_t p = (up[i].order.ts - feed.window_start_ns) / period_ns;
        const std::uint64_t end_ts = feed.window_start_ns + (p + 1) * period_ns;
        std::size_t e = i;
        while (e < n && up[e].order.ts < end_ts) ++e;
        const std::size_t sec = std::size_t((up[i].order.ts - feed.window_start_ns) / 1000000000ull);
        if (delta_per_s.size() <= sec) {
            delta_per_s.resize(sec + 1);
            ev_per_s.resize(sec + 1);
        }
        // Primary: apply and touch.
        const long f0 = Usage::now().minflt;
        t0 = clock::now();
        bool edited = false;
        HFT_IR_REGION(ir_primary, edited = bool(primary.edit([&](S& s) {
                          const BufTouch<XBuffer<S>> touch{&primary};
                          for (std::size_t k = i; k < e; ++k) ap.apply(s, up[k], touch);
                      })));
        if (!edited) {
            std::fprintf(stderr, "primary edit failed\n");
            std::abort();
        }
        const double pn = ns_since(t0);
        (promoted ? prim_faults_after : prim_faults_before) += Usage::now().minflt - f0;
        prim_ns += std::uint64_t(pn);
        prim.add(pn);
        (promoted ? prim_after : prim_before).add(pn);
        // Primary: the delta. Replica: apply it.
        ++deltas;
        opt.digest = digest_every && deltas % digest_every == 0;
        t0 = clock::now();
        HFT_IR_REGION(ir_encode, primary.save_delta_into(d, base, opt));
        const double en = ns_since(t0);
        t0 = clock::now();
        HFT_IR_REGION(ir_apply, if (!d.empty()) must(rx.apply_delta(replica, d, cursor), "delta"));
        const double an = ns_since(t0);
        (opt.digest ? enc_dig : enc).add(en);
        (opt.digest ? app_dig : app).add(an);
        if (!opt.digest) dbytes.add(double(d.size()));
        delta_total += d.size();
        delta_zstd += z.size(d.data(), d.size());
        delta_per_s[sec] += d.size();
        // Event stream: the same updates, applied by the replica.
        const std::size_t eb = (e - i) * sizeof(Update);
        ev_total += eb;
        ev_zstd += z.size(up + i, eb);
        ev_per_s[sec] += eb;
        t0 = clock::now();
        edited = false;
        HFT_IR_REGION(ir_event, edited = bool(evrep.edit([&](S& s) {
                          for (std::size_t k = i; k < e; ++k) evap.apply(s, up[k]);
                      })));
        if (!edited) std::abort();
        ev_app.add(ns_since(t0));
        updates += e - i;
        i = e;

        if (!promoted && i > promote_i) {
            // The primary is gone. The replica (read-only) is copied into a
            // writable buffer, which becomes the primary; it sends a key delta
            // to a new replica.
            promoted = true;
            primary.read([&](const S& s) { promote_old = digest_xpool(s); });
            const long c0 = Usage::now().minflt;
            t0 = clock::now();
            XBuffer<S> np = standby ? (replica.clone_into(*standby), std::move(*standby)) : replica.clone();
            clone_ns = ns_since(t0);
            clone_faults = Usage::now().minflt - c0;
            clone_target_bytes = np.raw().get_size();
            standby.reset();
            np.read([&](const S& s) { promote_new = digest_xpool(s); });
            t0 = clock::now();
            XPoolApplier<S, Ix> nap;
            np.read([&](const S& s) { nap.ready(s); });
            promote_index_ns = ns_since(t0);
            primary = std::move(np);
            ap = std::move(nap);
            base = XDeltaBaseline{record};
            t0 = clock::now();
            primary.save_delta_into(d, base);
            promote_key_encode_ns = ns_since(t0);
            promote_key_bytes = d.size();
            replica = XBuffer<S>{};
            cursor = XDeltaCursor{};
            t0 = clock::now();
            must(rx.apply_delta(replica, d, cursor), "key delta after the takeover");
            promote_key_apply_ns = ns_since(t0);
        }
    }
#undef HFT_IR_REGION
    std::uint64_t dp = 0, dr = 0, de = 0;
    primary.read([&](const S& s) { dp = digest_xpool(s); });
    replica.read([&](const S& s) { dr = digest_xpool(s); });
    evrep.read([&](const S& s) { de = digest_xpool(s); });
    if (dp != dr || dp != de) std::fprintf(stderr, "replica digests differ: %016llx %016llx %016llx\n",
                                           (unsigned long long)dp, (unsigned long long)dr, (unsigned long long)de);
    if (promote_old != promote_new)
        std::fprintf(stderr, "takeover digests differ: %016llx %016llx\n", (unsigned long long)promote_old,
                     (unsigned long long)promote_new);
    const double secs = double(up[n - 1].order.ts - feed.window_start_ns) / 1e9;
    std::uint64_t dmax = 0, emax = 0;
    for (auto v : delta_per_s) dmax = std::max(dmax, v);
    for (auto v : ev_per_s) emax = std::max(emax, v);
    std::printf("{\"case\":\"replica\",\"form\":\"%s\",\"record\":\"%s\",\"period_ms\":%g,\"window_s\":%.3f,\"updates\":%llu,\"deltas\":%llu,"
                "\"key_bytes\":%zu,\"key_zstd\":%zu,\"key_encode_ns\":%.0f,\"key_apply_ns\":%.0f,"
                "\"delta_bytes\":%llu,\"delta_zstd\":%llu,\"delta_bytes_per_s\":%.0f,\"delta_peak_bytes_per_s\":%llu,"
                "\"event_bytes\":%llu,\"event_zstd\":%llu,\"event_bytes_per_s\":%.0f,\"event_peak_bytes_per_s\":%llu,"
                "\"primary_ns_per_update\":%.2f,\"primary_period_ns\":%s,\"encode_ns\":%s,\"apply_ns\":%s,"
                "\"event_apply_ns\":%s,\"delta_size\":%s,\"digest_every\":%zu,\"encode_digest_ns\":%s,\"apply_digest_ns\":%s,"
                "\"promoted\":%s,\"clone_ns\":%.0f,\"promote_index_ns\":%.0f,\"promote_key_bytes\":%zu,"
                "\"promote_key_encode_ns\":%.0f,\"promote_key_apply_ns\":%.0f,"
                "\"promote_digest_old\":\"%016llx\",\"promote_digest_new\":\"%016llx\","
                "\"digest\":\"%016llx\",\"replica_digest\":\"%016llx\",\"event_digest\":\"%016llx\","
                "\"pretouch\":%s,\"pretouch_method\":\"%s\",\"standby\":%s,\"page_bytes\":%zu,\"pretouch_primary_ns\":%.0f,"
                "\"pretouch_primary_faults\":%ld,\"pretouch_standby_ns\":%.0f,\"pretouch_standby_faults\":%ld,"
                "\"clone_faults\":%ld,\"clone_target_bytes\":%zu,\"primary_faults_before\":%ld,"
                "\"primary_faults_after\":%ld,\"primary_period_before_ns\":%s,\"primary_period_after_ns\":%s,"
                "\"peak_rss_bytes\":%ld,\"retire_discard_bytes\":%zu}\n",
                form.c_str(), record == XDeltaRecord::touches ? "touches" : "copy", period_ms, secs, (unsigned long long)updates, (unsigned long long)deltas, key_bytes, key_zstd,
                key_encode_ns, key_apply_ns, (unsigned long long)delta_total, (unsigned long long)delta_zstd,
                double(delta_total) / secs, (unsigned long long)dmax, (unsigned long long)ev_total,
                (unsigned long long)ev_zstd, double(ev_total) / secs, (unsigned long long)emax,
                double(prim_ns) / double(updates), prim.json().c_str(), enc.json().c_str(), app.json().c_str(),
                ev_app.json().c_str(), dbytes.json().c_str(), digest_every, enc_dig.json().c_str(), app_dig.json().c_str(),
                promoted ? "true" : "false", clone_ns, promote_index_ns, promote_key_bytes, promote_key_encode_ns,
                promote_key_apply_ns, (unsigned long long)promote_old, (unsigned long long)promote_new,
                (unsigned long long)dp, (unsigned long long)dr, (unsigned long long)de, pre ? "true" : "false",
                pt_primary.method, use_standby ? "true" : "false", std::size_t(::sysconf(_SC_PAGESIZE)), pt_primary.ns, pt_primary.faults,
                pt_standby.ns, pt_standby.faults, clone_faults, clone_target_bytes, prim_faults_before,
                prim_faults_after, prim_before.json().c_str(), prim_after.json().c_str(), peak_rss_bytes(),
                retire_discard_bytes);
    return dp == dr && dp == de && promote_old == promote_new ? 0 : 1;
}

template <class S, class Ix>
int replay_run(const Args& a, const Feed& feed, const std::vector<std::uint32_t>& books, const std::string& form,
               std::size_t slots) {
    const double period_ms = a.num("--period-ms", 1);
    const auto period_ns = std::uint64_t(period_ms * 1e6);
    const Update* up = feed.updates.data();
    const std::size_t n = feed.updates.size();
    auto rep = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
    if (a.num("--pretouch", 0) != 0) (void)pretouch(rep);
    XPoolApplier<S, Ix> ap;
    if (!rep.edit([&](S& s) {
            ap.init(s, feed.symbol, books, slots);
            for (std::size_t i = 0; i < feed.seed_end; ++i) ap.apply(s, up[i]);
        }))
        std::abort();
    Pcts period;
    double total_ns = 0;
    std::size_t updates = 0;
    for (std::size_t i = feed.seed_end; i < n;) {
        const std::uint64_t p = (up[i].order.ts - feed.window_start_ns) / period_ns;
        const std::uint64_t end_ts = feed.window_start_ns + (p + 1) * period_ns;
        std::size_t e = i;
        while (e < n && up[e].order.ts < end_ts) ++e;
        const auto t0 = std::chrono::steady_clock::now();
        if (!rep.edit([&](S& s) {
                for (std::size_t k = i; k < e; ++k) ap.apply(s, up[k]);
            }))
            std::abort();
        const double ns = ns_since(t0);
        period.add(ns);
        total_ns += ns;
        updates += e - i;
        i = e;
    }
    std::uint64_t dg = 0;
    rep.read([&](const S& s) { dg = digest_xpool(s); });
    std::printf("{\"case\":\"replay\",\"form\":\"%s\",\"period_ms\":%g,\"updates\":%zu,\"periods\":%zu,"
                "\"ns_per_update\":%.2f,\"period_ns\":%s,\"digest\":\"%016llx\"}\n",
                form.c_str(), period_ms, updates, period.v.size(), updates ? total_ns / double(updates) : 0.0,
                period.json().c_str(), (unsigned long long)dg);
    return 0;
}

inline int run_replica(const Args& a, const Feed& feed) {
    const std::string form = a.get("--form", "xo_pool_kv20");
    const auto books = busiest_instruments(feed, std::size_t(a.num("--books", 64)));
    XPoolKind k;
    if (!xpool_kind(form, k)) {
        std::fprintf(stderr, "unknown form %s\n", form.c_str());
        return 2;
    }
    int rc = 2;
    const bool replay_only = a.num("--replay-only", 0) != 0;
    with_xpool(k, [&]<class S, class Ix>() {
        rc = replay_only ? replay_run<S, Ix>(a, feed, books, form, k.slots) : replica_run<S, Ix>(a, feed, books, form, k.slots);
    });
    return rc;
}

}  // namespace hft

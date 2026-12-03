// HFT demo, case "ckpt" (trading plan V3): replay checkpoints. The state
// service saves its state every second of feed time; jumping to a moment t
// loads the latest checkpoint at or before t and replays the updates from it
// to t. With checkpoints every N seconds (N a multiple of 1), the disk holds
// 600 / N of them and a jump replays at most N seconds.
//
//   --form F    xo (hft::State, nested queues) or an XBuffer pool form of
//               case state (xpool.hpp)
//   --kind K    what a checkpoint holds: compact (save_compact_into) or
//               image (save_verified_into with XWireEmission::dense: one copy
//               of the whole payload). The size of the default emission
//               (automatic) is recorded too.
//   --every L   the N to report, comma separated (default 1,5,10,30,60,600)
//   --jumps J   jump targets, drawn at random (fixed seed) over the window
//   --dir D     where the checkpoint files of the jumps go (deleted after)
//
// Pass: the window is applied once; at each second the three emissions are
// taken (their sizes, zstd level 3 when built with zstd, the time of the
// one kept) and, for the checkpoints some jump needs, the kept one is
// written to D. At each jump target the state's digest is taken. Jumps: for
// each N and target, read the file (it is in the page cache: a read from
// the device adds its size over the device's bandwidth), reload it into a
// buffer that held a state before (XReceiver<XLink::from_server>, the full
// check: a file is not a trusted peer), rebuild the process-local indexes,
// replay to t, and compare the digest with the pass's.
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "hft/apply.hpp"
#include "hft/args.hpp"
#include "hft/case_replica.hpp"
#include "hft/case_state.hpp"
#include "hft/itch.hpp"
#include "hft/measure.hpp"
#include "hft/model.hpp"
#include "hft/xpool.hpp"

namespace hft {

// The nested state and the pool forms behind one interface.
struct NestedModel {
    using State = hft::State;
    Applier<State> ap;
    void init(State& s, const Feed& feed, const std::vector<std::uint32_t>& books) {
        init_state(s, feed.symbol, books);
        ap.index(s);
    }
    void apply(State& s, const Update& u) { ap.apply(s, u); }
    void ready(const State& s) { ap.index(s); }
    static std::uint64_t digest(const State& s) { return digest_state(s); }
};
template <class S, class Ix>
struct XPoolModel {
    using State = S;
    XPoolApplier<S, Ix> ap;
    std::size_t slots = 0;
    void init(S& s, const Feed& feed, const std::vector<std::uint32_t>& books) {
        ap.init(s, feed.symbol, books, slots);
    }
    void apply(S& s, const Update& u) { ap.apply(s, u); }
    void ready(const S& s) { ap.ready(s); }
    static std::uint64_t digest(const S& s) { return digest_xpool(s); }
};

inline std::vector<int> parse_ints(const std::string& s) {
    std::vector<int> v;
    std::size_t p = 0;
    while (p < s.size()) {
        const std::size_t c = s.find(',', p);
        v.push_back(std::atoi(s.substr(p, c - p).c_str()));
        if (c == std::string::npos) break;
        p = c + 1;
    }
    return v;
}

template <class M>
int ckpt_run(const Args& a, const Feed& feed, const std::vector<std::uint32_t>& books, const std::string& form, M model) {
    using S = typename M::State;
    using clock = std::chrono::steady_clock;
    const std::string kind = a.get("--kind", "compact");
    const std::vector<int> every = parse_ints(a.get("--every", "1,5,10,30,60,600"));
    const int jumps = int(a.num("--jumps", 20));
    const std::string dir = a.get("--dir", "/tmp");
    const Update* up = feed.updates.data();
    const std::size_t n = feed.updates.size();
    const std::uint64_t t0ns = feed.window_start_ns;
    // First update at or after feed time t0 + sec seconds.
    auto index_at = [&](double sec) {
        const auto ts = t0ns + std::uint64_t(sec * 1e9);
        return std::size_t(std::lower_bound(up + feed.seed_end, up + n, ts,
                                            [](const Update& u, std::uint64_t v) { return u.order.ts < v; }) - up);
    };
    const int seconds = int((up[n - 1].order.ts - t0ns) / 1000000000ull) + 1;

    // Jump targets and the checkpoints they need.
    std::mt19937_64 rng(20190130);
    std::vector<double> target;
    for (int k = 0; k < jumps; ++k) target.push_back(std::uniform_real_distribution<double>(0, double(seconds))(rng));
    std::sort(target.begin(), target.end());
    std::set<int> needed;
    for (double t : target)
        for (int e : every) needed.insert(int(t) / e * e);

    // Pass.
    auto buf = XBuffer<S>::create(std::size_t(64) << 20, state_capacity());
    if (!buf.edit([&](S& s) {
            model.init(s, feed, books);
            for (std::size_t i = 0; i < feed.seed_end; ++i) model.apply(s, up[i]);
        }))
        std::abort();
    std::vector<std::size_t> sz_compact, sz_image, sz_auto, z_compact, z_image;
    Pcts save_ns;
    std::vector<std::uint64_t> target_digest(target.size());
    std::string compact, image, autow;
    Zstd3 z;
    XSaveOptions dense;
    dense.emission = XWireEmission::dense;
    std::size_t i = feed.seed_end, tk = 0;
    for (int sec = 0; sec < seconds; ++sec) {
        // Checkpoint `sec`: every update before t0 + sec.
        const std::size_t e = index_at(sec);
        if (!buf.edit([&](S& s) {
                for (; i < e; ++i) model.apply(s, up[i]);
            }))
            std::abort();
        auto c0 = clock::now();
        buf.save_compact_into(compact);
        const double cns = ns_since(c0);
        c0 = clock::now();
        buf.save_verified_into(image, dense);
        const double ins = ns_since(c0);
        buf.save_verified_into(autow);
        save_ns.add(kind == "image" ? ins : cns);
        sz_compact.push_back(compact.size());
        sz_image.push_back(image.size());
        sz_auto.push_back(autow.size());
        z_compact.push_back(z.size(compact.data(), compact.size()));
        z_image.push_back(z.size(image.data(), image.size()));
        if (needed.count(sec)) {
            const std::string& keep = kind == "image" ? image : compact;
            const std::string path = dir + "/hft_ckpt_" + std::to_string(sec) + ".bin";
            std::FILE* f = std::fopen(path.c_str(), "wb");
            if (!f || std::fwrite(keep.data(), 1, keep.size(), f) != keep.size()) std::abort();
            std::fclose(f);
        }
        // Targets in [sec, sec + 1): the digest at each.
        for (; tk < target.size() && target[tk] < sec + 1; ++tk) {
            const std::size_t te = index_at(target[tk]);
            auto copy = buf.clone();  // the pass goes on from buf and model
            M mc = model;
            if (!copy.edit([&](S& s) {
                    for (std::size_t k = i; k < te; ++k) mc.apply(s, up[k]);
                }))
                std::abort();
            copy.read([&](const S& s) { target_digest[tk] = M::digest(s); });
        }
    }
    if (!buf.edit([&](S& s) {
            for (; i < n; ++i) model.apply(s, up[i]);
        }))
        std::abort();
    std::uint64_t digest = 0;
    buf.read([&](const S& s) { digest = M::digest(s); });

    // Jumps, for each N. The client buffer is reused (a tool that jumps
    // around keeps its memory).
    XReceiver<XLink::from_server> rx(state_capacity());
    XBuffer<S> client;
    M cm = model;
    std::string blob;
    bool all_equal = true;
    std::string per_n;
    for (int e : every) {
        Pcts read_ns, load_ns, replay_ns, jump_ns;
        std::uint64_t disk = 0, disk_z = 0;
        for (int sec = 0; sec < seconds; sec += e) {
            disk += kind == "image" ? sz_image[std::size_t(sec)] : sz_compact[std::size_t(sec)];
            disk_z += kind == "image" ? z_image[std::size_t(sec)] : z_compact[std::size_t(sec)];
        }
        for (std::size_t k = 0; k < target.size(); ++k) {
            const int c = int(target[k]) / e * e;
            const std::string path = dir + "/hft_ckpt_" + std::to_string(c) + ".bin";
            auto j0 = clock::now();
            std::FILE* f = std::fopen(path.c_str(), "rb");
            if (!f) std::abort();
            std::fseek(f, 0, SEEK_END);
            blob.resize(std::size_t(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            if (std::fread(blob.data(), 1, blob.size(), f) != blob.size()) std::abort();
            std::fclose(f);
            const double rn = ns_since(j0);
            auto j1 = clock::now();
            must(rx.reload<XCheck::full>(client, blob), "checkpoint");
            client.read([&](const S& s) { cm.ready(s); });
            const double ln = ns_since(j1);
            auto j2 = clock::now();
            const std::size_t from = index_at(c), to = index_at(target[k]);
            if (!client.edit([&](S& s) {
                    for (std::size_t q = from; q < to; ++q) cm.apply(s, up[q]);
                }))
                std::abort();
            const double pn = ns_since(j2);
            read_ns.add(rn);
            load_ns.add(ln);
            replay_ns.add(pn);
            jump_ns.add(rn + ln + pn);
            std::uint64_t dg = 0;
            client.read([&](const S& s) { dg = M::digest(s); });
            all_equal &= dg == target_digest[k];
        }
        char b[160];
        std::snprintf(b, sizeof b, "{\"every_s\":%d,\"checkpoints\":%d,\"disk_bytes\":%llu,\"disk_zstd\":%llu,", e,
                      (seconds + e - 1) / e, (unsigned long long)disk, (unsigned long long)disk_z);
        per_n += (per_n.empty() ? "" : ",") + std::string(b) + "\"read_ns\":" + read_ns.json() + ",\"load_ns\":" +
                 load_ns.json() + ",\"replay_ns\":" + replay_ns.json() + ",\"jump_ns\":" + jump_ns.json() + "}";
    }
    for (int sec : needed) std::remove((dir + "/hft_ckpt_" + std::to_string(sec) + ".bin").c_str());
    auto mean = [](const std::vector<std::size_t>& v) {
        double s = 0;
        for (auto x : v) s += double(x);
        return v.empty() ? 0.0 : s / double(v.size());
    };
    std::printf("{\"case\":\"ckpt\",\"form\":\"%s\",\"kind\":\"%s\",\"seconds\":%d,\"jumps\":%d,"
                "\"mean_compact_bytes\":%.0f,\"mean_image_bytes\":%.0f,\"mean_auto_bytes\":%.0f,"
                "\"mean_compact_zstd\":%.0f,\"mean_image_zstd\":%.0f,\"save_ns\":%s,\"jump_digests_equal\":%s,"
                "\"by_every\":[%s],\"digest\":\"%016llx\"}\n",
                form.c_str(), kind.c_str(), seconds, jumps, mean(sz_compact), mean(sz_image), mean(sz_auto),
                mean(z_compact), mean(z_image), save_ns.json().c_str(), all_equal ? "true" : "false", per_n.c_str(),
                (unsigned long long)digest);
    return all_equal ? 0 : 1;
}

inline int run_ckpt(const Args& a, const Feed& feed) {
    const std::string form = a.get("--form", "xo_pool_kv20");
    const auto books = busiest_instruments(feed, std::size_t(a.num("--books", 64)));
    if (form == "xo") return ckpt_run(a, feed, books, form, NestedModel{});
    XPoolKind k;
    if (!xpool_kind(form, k)) {
        std::fprintf(stderr, "unknown form %s\n", form.c_str());
        return 2;
    }
    int rc = 2;
    with_xpool(k, [&]<class S, class Ix>() {
        XPoolModel<S, Ix> m;
        m.slots = k.slots;
        rc = ckpt_run(a, feed, books, form, m);
    });
    return rc;
}

}  // namespace hft

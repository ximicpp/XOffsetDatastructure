// touched_only delta encode cost against buffer size and touches per period
// (docs/DELTA_SYNC.md, "Touched changes only"). Record only; not a gate.
//
// A sender's buffer holds a pool of 32-byte records, --mb MiB of them. Every
// period sets one field of --touches records picked at random (touch_set:
// one run of a few bytes each) and then writes one touched_only delta to a
// copy baseline (or a touches baseline, --record touches). The delta and the
// period's edit are timed (steady clock), or, with --ir, counted under
// callgrind (CALLGRIND_TOGGLE_COLLECT around each one after the warm-up
// periods).
//
// While the touch log's list holds a period's touches (up to 25 runs), a
// delta reads the list; past it the log stamps 64-byte blocks, and the delta
// finds the blocks stamped since the baseline's last one. The cost of that
// search is what this measures: it should follow the touches, not the size
// of the buffer.
//
//   --mb M          payload size in MiB (default 18)
//   --touches N     records touched per period (default 48)
//   --periods P     timed periods (default 20000; the first 200 are warm-up)
//   --record R      copy (default) or touches
//   --second K      a second touched_only baseline writes a delta every K
//                   periods (0: none, default): the log is shared and the
//                   first baseline's search runs over stamps of older periods
//   --seed S        random seed (default 1)
//   --verify        apply every delta to a replica (XReceiver, server_peer)
//                   and compare the payloads at the end
//   --ir W          callgrind mode (build with -DTOUCH_SCAN_IR): W = encode
//                   counts the deltas, edit the periods' sets and touches
//
// Output: one JSON line: the settings, encode ns (or nothing with --ir)
// p50 / p90 / p99 / max, the period's edit (its sets and touches) ns p50 /
// p99, mean delta bytes, and an FNV-1a hash of every delta's bytes, which a
// change of the search must leave as it is.
#include "../../xbuffer.hpp"
#include "../../xbuffer_receiver.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#if defined(TOUCH_SCAN_IR)
#include <valgrind/callgrind.h>
#endif

using namespace xbuffer;

struct Rec {
    std::uint64_t id;
    std::int64_t price;
    std::uint32_t qty;
    std::uint32_t flags;
    std::uint64_t ts;
};
XBUFFER_RECORD(Rec, id, price, qty, flags, ts)

struct Pool {
    std::uint64_t seq;
    XVector<Rec> recs;
};
XBUFFER_RECORD(Pool, seq, recs)
XBUFFER_REGISTER_SCHEMA_NAME(Rec, "bench.touch_scan.Rec")
XBUFFER_REGISTER_SCHEMA_NAME(Pool, "bench.touch_scan.Pool")

namespace {

double arg_num(int argc, char** argv, const char* name, double dflt) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return std::atof(argv[i + 1]);
    return dflt;
}
std::string arg_str(int argc, char** argv, const char* name, const char* dflt) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return dflt;
}
bool arg_flag(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return true;
    return false;
}

double quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, std::size_t(q * double(v.size())))];
}

std::uint64_t fnv(std::uint64_t h, const std::string& s) {
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return h;
}

}  // namespace

int main(int argc, char** argv) {
    const double mb = arg_num(argc, argv, "--mb", 18);
    const auto touches = std::size_t(arg_num(argc, argv, "--touches", 48));
    const auto periods = std::size_t(arg_num(argc, argv, "--periods", 20000));
    const auto second_every = std::size_t(arg_num(argc, argv, "--second", 0));
    const auto seed = std::uint64_t(arg_num(argc, argv, "--seed", 1));
    const std::string record_name = arg_str(argc, argv, "--record", "copy");
    const bool verify = arg_flag(argc, argv, "--verify");
    const std::string ir_what = arg_str(argc, argv, "--ir", "");
    const bool ir = !ir_what.empty(), ir_encode = ir_what == "encode", ir_edit = ir_what == "edit";
    const XDeltaRecord record = record_name == "touches" ? XDeltaRecord::touches : XDeltaRecord::copy;
    constexpr std::size_t warmup = 200;

    const auto cap = maximum_capacity(std::size_t(1) << 30).with_growth(XGrowPolicy::Automatic);
    const auto bytes = std::size_t(mb * double(1u << 20));
    const std::size_t n = bytes / sizeof(Rec);
    auto buf = XBuffer<Pool>::create(bytes + (std::size_t(1) << 20), cap);
    std::mt19937_64 rng(seed);
    if (!buf.edit([&](Pool& p) {
            p.recs.reserve(n);
            for (std::size_t i = 0; i < n; ++i) p.recs.push_back(Rec{i + 1, std::int64_t(rng() % 1000000), 1, 0, 0});
        })) {
        std::fprintf(stderr, "fill failed\n");
        return 1;
    }

    XDeltaBaseline base{record, 0x5eed0001u}, second{XDeltaRecord::copy, 0x5eed0002u};  // fixed streams: the hash repeats
    XDeltaOptions opt;
    opt.touched_only = true;
    std::string d;
    XReceiver<XLink::server_peer> rx(cap);
    XBuffer<Pool> replica;
    XDeltaCursor cursor;
    const auto apply = [&](const std::string& delta) {
        if (!verify || delta.empty()) return;
        const XStatus r = rx.apply_delta(replica, delta, cursor);
        if (!r) {
            std::fprintf(stderr, "apply: %s\n", r.error().message.c_str());
            std::exit(1);
        }
    };
    // The key delta pairs the baseline with the buffer's touch log.
    buf.save_delta_into(d, base, opt);
    apply(d);
    if (second_every) {
        std::string d2;
        buf.save_delta_into(d2, second, opt);
    }

    std::vector<double> enc, edit;
    enc.reserve(periods);
    edit.reserve(periods);
    std::uint64_t hash = 0xcbf29ce484222325ull, delta_bytes = 0, compared = 0;
    std::string d2;
    for (std::size_t period = 0; period < warmup + periods; ++period) {
        const bool timed = period >= warmup;
#if defined(TOUCH_SCAN_IR)
        if (ir_edit && timed) CALLGRIND_TOGGLE_COLLECT;
#endif
        const auto e0 = std::chrono::steady_clock::now();
        if (!buf.edit([&](Pool& p) {
                p.seq += 1;
                buf.touch(&p.seq, sizeof p.seq);
                for (std::size_t k = 0; k < touches; ++k) {
                    Rec& r = p.recs[std::size_t(rng() % n)];
                    buf.touch_set(r.qty, r.qty + 1u + std::uint32_t(rng() % 7));
                }
            })) {
            std::fprintf(stderr, "edit failed\n");
            return 1;
        }
        const auto e1 = std::chrono::steady_clock::now();
#if defined(TOUCH_SCAN_IR)
        if (ir_edit && timed) CALLGRIND_TOGGLE_COLLECT;
        if (ir_encode && timed) CALLGRIND_TOGGLE_COLLECT;
#endif
        const auto t0 = std::chrono::steady_clock::now();
        const XDeltaStats st = buf.save_delta_into(d, base, opt);
        const auto t1 = std::chrono::steady_clock::now();
#if defined(TOUCH_SCAN_IR)
        if (ir_encode && timed) CALLGRIND_TOGGLE_COLLECT;
#endif
        if (timed) {
            enc.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
            edit.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(e1 - e0).count()));
            delta_bytes += d.size();
            compared += st.compared_bytes;
        }
        hash = fnv(hash, d);
        apply(d);
        if (second_every && period % second_every == second_every - 1) {
            buf.save_delta_into(d2, second, opt);
            hash = fnv(hash, d2);
        }
    }
    bool same = true;
    if (verify) {
        const std::string a = buf.save_compact(), b = replica.save_compact();
        same = a == b;
    }
    std::printf("{\"mb\":%.1f,\"touches\":%zu,\"record\":\"%s\",\"second\":%zu,\"periods\":%zu,\"used\":%zu,"
                "\"encode_ns\":{\"p50\":%.0f,\"p90\":%.0f,\"p99\":%.0f,\"max\":%.0f},\"edit_ns\":{\"p50\":%.0f,\"p99\":%.0f},"
                "\"delta_bytes\":%.1f,\"compared_bytes\":%.1f,\"hash\":\"%016llx\"%s}\n",
                mb, touches, record_name.c_str(), second_every, periods, std::size_t(buf.save_compact().size()),
                ir ? 0.0 : quantile(enc, 0.5), ir ? 0.0 : quantile(enc, 0.9), ir ? 0.0 : quantile(enc, 0.99),
                ir ? 0.0 : (enc.empty() ? 0.0 : *std::max_element(enc.begin(), enc.end())), quantile(edit, 0.5),
                quantile(edit, 0.99),
                double(delta_bytes) / double(periods), double(compared) / double(periods),
                static_cast<unsigned long long>(hash), verify ? (same ? ",\"verify\":\"same\"" : ",\"verify\":\"DIFFERENT\"") : "");
    return same ? 0 : 1;
}

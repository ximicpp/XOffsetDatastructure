// td_replay: jump to any point of the session from the replicas' checkpoints
// and the gateway's recording (README section 2; the trading plan's V3).
//
// A jump loads the nearest checkpoint at or before the target (a compact
// wire, XReceiver::reload into a buffer) and applies the recorded feed from
// there with the primary's own code (td::StateWriter), stopping at the
// target's message.
//
//   td_replay --checkpoints DIR --feed FILE --verify
//       every checkpoint but the last: jump from it to the next checkpoint's
//       sequence number; the state's digest must equal the next checkpoint's
//       (manifest.tsv), and its order set the exchange's at that packet
//   td_replay --checkpoints DIR --feed FILE --to SEQ
//       one jump; prints its time and the top of book
//   td_replay --checkpoints DIR --feed FILE --promotion --as MODE
//           [--warm N] [--periods M]
//       a takeover's cost to the new primary, on the same packets for every
//       MODE: from the first checkpoint, N packets (2,000) build the state as
//       MODE holds it, then M packets (2,000) are applied as by a primary and
//       timed one by one. MODE: fresh (a primary's buffer: no touches, no
//       deltas), handed (a replaying replica's buffer handed over: it touched
//       what it replayed and encoded a touched_only delta per packet for its
//       subscribers; then touches stop), handed-stopped (the same, and the
//       new primary calls stop_delta_tracking(), as td_state does), cloned
//       (that replica's state cloned into a new buffer). The timed applies run in td_measured_apply, so
//       callgrind --toggle-collect=td_measured_apply counts their
//       instructions alone.
#include "td/book.hpp"
#include "td/checkpoints.hpp"
#include "td/net.hpp"

#include <cstdio>
#include <fstream>
#include <map>
#include <optional>

using namespace td;

namespace {

struct Recording {
    std::vector<std::uint64_t> words;  // the feed log, 8-byte aligned
    struct Packet {
        FeedHead head;
        std::size_t at, bytes;  // the batches, in bytes from the start of words
    };
    std::vector<Packet> packets;

    bool load(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        const std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        words.assign((all.size() + 7) / 8, 0);
        std::memcpy(words.data(), all.data(), all.size());
        const auto* base = reinterpret_cast<const std::byte*>(words.data());
        for (std::size_t pos = 0; pos + 8 <= all.size();) {
            std::uint32_t len;
            std::memcpy(&len, base + pos, 4);
            const auto pad = std::uint8_t(base[pos + 5]);
            if (len < 4 || (std::size_t(len) + 4) % 8 != 0 || pos + 4 + len > all.size()) break;
            Packet p{};
            std::memcpy(&p.head, base + pos + 8, sizeof p.head);
            p.at = pos + 8 + sizeof(FeedHead);
            p.bytes = len - 4 - pad - sizeof(FeedHead);
            packets.push_back(p);
            pos += 4 + len;
        }
        return !packets.empty();
    }
    std::span<const std::byte> batches(const Packet& p) const {
        return {reinterpret_cast<const std::byte*>(words.data()) + p.at, p.bytes};
    }
};

struct Jump {
    bool ok = false;
    double load_ms = 0, replay_ms = 0;
    std::uint64_t messages = 0;
    std::uint64_t seq = 0, digest = 0, order_set = 0;
};

// The state at `target`: checkpoint `from`, then the recording up to target.
Jump jump(const std::string& dir, const Checkpoint& from, const Recording& rec, std::uint64_t target) {
    Jump j;
    const std::uint64_t t0 = now_ns();
    XBuffer<ShardState> buf;
    if (!load_checkpoint(dir, from, buf)) return j;
    const std::uint64_t t1 = now_ns();
    StateWriter w(std::move(buf));
    for (const auto& p : rec.packets) {
        if (p.head.last_seq <= from.seq) continue;
        if (p.head.first_seq > target) break;
        if (!w.apply(rec.batches(p), target)) return j;
        j.messages += (std::min)(p.head.last_seq, target) - (std::max)(p.head.first_seq, from.seq + 1) + 1;
    }
    const std::uint64_t t2 = now_ns();
    j.load_ms = double(t1 - t0) / 1e6;
    j.replay_ms = double(t2 - t1) / 1e6;
    w.state().read([&](const ShardState& s) {
        j.seq = s.seq;
        j.digest = digest(s);
        j.order_set = order_set(s);
    });
    j.ok = w.unknown_orders() == 0 && w.refused() == 0;
    return j;
}

}  // namespace

// The applies --promotion times (a function of its own for callgrind).
extern "C" [[gnu::noinline]] bool td_measured_apply(StateWriter& w, std::span<const std::byte> batches) {
    return w.apply(batches);
}

namespace {

int promotion(const std::string& dir, const Checkpoint& from, const Recording& rec, const Args& args,
              StatsFile& stats) {
    const std::string mode = args.str("as", "fresh");
    if (mode != "fresh" && mode != "handed" && mode != "handed-stopped" && mode != "cloned") {
        std::fprintf(stderr, "td_replay: --as fresh, handed, handed-stopped or cloned\n");
        return 2;
    }
    const std::uint64_t warm = args.num("warm", 2000), periods = args.num("periods", 2000);
    XBuffer<ShardState> buf;
    if (!load_checkpoint(dir, from, buf)) return 2;
    (void)buf.edit([](ShardState& s) { StateWriter::reserve_worst_day(s); });
    buf.prefault();
    StateWriter w(std::move(buf));
    const bool replica = mode != "fresh";
    w.set_touching(replica);
    XDeltaBaseline base;  // the subscribers' stream of a replica
    std::string scratch;
    XDeltaOptions o;
    o.touched_only = true;
    std::optional<StateWriter> clone;
    StateWriter* primary = &w;
    Samples us;
    std::uint64_t n = 0, messages = 0;
    for (const auto& p : rec.packets) {
        if (p.head.last_seq <= from.seq) continue;
        if (n == warm) {  // the takeover
            w.set_touching(false);
            if (mode == "handed-stopped") w.state().stop_delta_tracking();
            if (mode == "cloned") {
                XBuffer<ShardState> standby = XBuffer<ShardState>::create(w.state().get_size(), state_capacity());
                standby.prefault();
                if (!w.state().try_clone_into(standby)) return 1;
                clone.emplace(std::move(standby));
                primary = &*clone;
            }
        }
        if (n < warm) {
            if (!w.apply(rec.batches(p))) return 1;
            if (replica) (void)w.state().save_delta_into(scratch, base, o);
        } else {
            const std::uint64_t t0 = now_ns();
            if (!td_measured_apply(*primary, rec.batches(p))) return 1;
            us.add(double(now_ns() - t0) / 1000.0);
            messages += p.head.last_seq - p.head.first_seq + 1;
        }
        if (++n == warm + periods) break;
    }
    if (n < warm + periods) {
        std::fprintf(stderr, "td_replay: the recording has %llu packets after the checkpoint, %llu asked\n",
                     static_cast<unsigned long long>(n), static_cast<unsigned long long>(warm + periods));
        return 2;
    }
    std::uint64_t d = 0, seq = 0;
    primary->state().read([&](const ShardState& s) {
        d = digest(s);
        seq = s.seq;
    });
    std::printf("promotion (%s): from checkpoint %llu, %llu packets to build, %llu packets (%llu messages) "
                "applied as a primary: p50/p99 %.3f/%.3f us per packet; seq %llu, digest %s\n",
                mode.c_str(), static_cast<unsigned long long>(from.seq), static_cast<unsigned long long>(warm),
                static_cast<unsigned long long>(periods), static_cast<unsigned long long>(messages),
                us.percentile(0.5), us.percentile(0.99), static_cast<unsigned long long>(seq), hex64(d).c_str());
    stats.put("mode", mode);
    stats.put("packets", periods);
    stats.put("messages", messages);
    stats.put("apply_us_p50", us.percentile(0.5));
    stats.put("apply_us_p99", us.percentile(0.99));
    stats.put("digest", hex64(d));
    stats.write();
    return primary->unknown_orders() == 0 && primary->refused() == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const Args args(argc, argv);
    const std::string dir = args.str("checkpoints");
    Recording rec;
    if (!rec.load(args.str("feed"))) {
        std::fprintf(stderr, "td_replay: no feed recording (--feed)\n");
        return 2;
    }
    const auto checkpoints = read_manifest(dir);
    if (checkpoints.empty()) {
        std::fprintf(stderr, "td_replay: no checkpoints in %s\n", dir.c_str());
        return 2;
    }
    StatsFile stats(args.str("stats"));
    // The exchange's order set after each packet's last message.
    std::map<std::uint64_t, std::uint64_t> ref_at;
    for (const auto& p : rec.packets) ref_at[p.head.last_seq] = p.head.ref;

    if (args.has("promotion")) return promotion(dir, checkpoints.begin()->second, rec, args, stats);

    if (args.has("to")) {
        const std::uint64_t target = args.num("to", 0);
        auto it = checkpoints.upper_bound(target);
        if (it == checkpoints.begin()) {
            std::fprintf(stderr, "td_replay: no checkpoint at or before seq %llu\n",
                         static_cast<unsigned long long>(target));
            return 2;
        }
        const Checkpoint& from = std::prev(it)->second;
        const Jump j = jump(dir, from, rec, target);
        std::printf("jump to seq %llu: checkpoint %llu loaded in %.2f ms, %llu messages replayed in %.2f ms; "
                    "digest %s\n",
                    static_cast<unsigned long long>(j.seq), static_cast<unsigned long long>(from.seq), j.load_ms,
                    static_cast<unsigned long long>(j.messages), j.replay_ms, hex64(j.digest).c_str());
        return j.ok && j.seq == target ? 0 : 1;
    }

    std::size_t pairs = 0, failures = 0;
    Samples total_ms;
    for (auto it = checkpoints.begin(); std::next(it) != checkpoints.end(); ++it) {
        const Checkpoint& from = it->second;
        const Checkpoint& to = std::next(it)->second;
        const Jump j = jump(dir, from, rec, to.seq);
        const auto ref = ref_at.find(to.seq);
        const bool same = j.ok && j.seq == to.seq && j.digest == to.digest &&
                          (ref == ref_at.end() || ref->second == j.order_set);
        ++pairs;
        if (!same) ++failures;
        total_ms.add((j.load_ms + j.replay_ms) * 1000.0);
        std::printf("checkpoint %llu -> %llu: loaded in %.2f ms, %llu messages replayed in %.2f ms: %s\n",
                    static_cast<unsigned long long>(from.seq), static_cast<unsigned long long>(to.seq), j.load_ms,
                    static_cast<unsigned long long>(j.messages), j.replay_ms,
                    same ? "digest equals the checkpoint's" : "MISMATCH");
    }
    std::printf("replay: %zu checkpoints, %zu jumps checked, %zu mismatches; jump p50 %.2f ms, max %.2f ms\n",
                checkpoints.size(), pairs, failures, total_ms.percentile(0.5) / 1000.0, total_ms.max() / 1000.0);
    stats.put("checkpoints", std::uint64_t(checkpoints.size()));
    stats.put("jumps", std::uint64_t(pairs));
    stats.put("mismatches", std::uint64_t(failures));
    stats.put("jump_ms_p50", total_ms.percentile(0.5) / 1000.0);
    stats.put("jump_ms_max", total_ms.max() / 1000.0);
    stats.write();
    return failures == 0 && pairs > 0 ? 0 : 1;
}

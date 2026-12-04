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
#include "td/book.hpp"
#include "td/checkpoints.hpp"
#include "td/net.hpp"

#include <cstdio>
#include <fstream>
#include <map>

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

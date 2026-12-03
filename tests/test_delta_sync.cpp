// Delta sync (xbuffer_delta.hpp, docs/DELTA_SYNC.md).
//
// Random streams over the fuzz model (inline/heap strings, nested vectors,
// set, map, holes from erasure, growth, a sender reset that shrinks the
// payload, baseline resets): after every applied delta the replica holds the
// sender's payload byte for byte, the same hole set and the same contents,
// and the cursor follows the baseline. Corrupted deltas (flipped, truncated,
// extended) either reject, leaving the replica and cursor exactly as they
// were, or are accepted only as a payload that verifies (with a digest: only
// as the sender's exact result). Fixed cases: empty deltas, base mismatch,
// out-of-order and repeated deltas, wrong root type, a replica changed
// locally (caught by the digest), capacity limits, rejected key deltas, the
// xxHash64 digest against reference values, replicas fed on several threads
// at once (and one at thread exit), baselines that record touches instead
// of a copy (XDeltaRecord::touches), containers that move into holes below
// the receiver's used size (touched_only), and a viewport-like model whose
// delta sizes are reported. The 64-byte block mask (SSE2, NEON or the word
// form) matches a byte-by-byte reference, also for blocks that end where a
// readable page ends. With exceptions on, the throwing entry must
// report exactly what the try_ entry reports. No try/catch of its own: also
// built as test_delta_sync_noexc.
#include "fuzz/v2_fuzz_core.hpp"

#include <functional>
#include <set>
#include <thread>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace dz {
struct Unit {
    std::uint32_t id{};
    std::uint32_t owner{};
    std::int32_t x{};
    std::int32_t y{};
    std::int32_t hp{};
    std::uint32_t state{}; // 0: empty slot
    xo::XString name;
};
struct View {
    std::uint32_t tick{};
    std::uint32_t live{};
    xo::XVector<Unit> slots; // stable slots: a unit keeps its slot while it is in view
};
// Two vectors and a string that move into each other's holes.
struct Moves {
    std::uint32_t tick{};
    xo::XVector<std::uint64_t> a;
    xo::XVector<std::uint64_t> b;
    xo::XString note;
};
} // namespace dz
XBUFFER_RECORD(dz::Unit, id, owner, x, y, hp, state, name)
XBUFFER_RECORD(dz::View, tick, live, slots)
XBUFFER_RECORD(dz::Moves, tick, a, b, note)
XBUFFER_REGISTER_SCHEMA_NAME(dz::View, "test.delta.view")
XBUFFER_REGISTER_SCHEMA_NAME(dz::Moves, "test.delta.moves")

namespace {
void need(bool ok, const std::string& what) { if (!ok) fail(what); }

std::string payload_of(const xo::XUntypedBuffer& b) {
    const auto* sm = b.arena();
    return std::string(static_cast<const char*>(b.get_address()), static_cast<std::size_t>(sm->used_end));
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> holes_of(const xo::XUntypedBuffer& b) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    b.for_each_free_block([&](xo::XBufferCore::WireHole h) { out.emplace_back(h.offset, h.bytes); });
    std::sort(out.begin(), out.end());
    return out;
}
// The typed buffers of these tests reach the payload through raw().
template <class T> std::string payload_of(const xo::XBuffer<T>& b) { return payload_of(b.raw()); }
template <class T> std::vector<std::pair<std::uint32_t, std::uint32_t>> holes_of(const xo::XBuffer<T>& b) {
    return holes_of(b.raw());
}

constexpr xo::XCompactOptions kTight{.slack_div = 0};

struct Totals {
    std::size_t deltas = 0, keys = 0, empties = 0, digests = 0, shrinks = 0;
    std::size_t corrupt_rejected = 0, corrupt_accepted = 0, late_joins = 0;
    std::size_t checks[4] = {};  // by XDeltaCheck: key, none, in_place, full
    std::uint64_t delta_bytes = 0, full_bytes = 0;
} totals;

// try_apply_delta_verified, and (exceptions on) the throwing entry on a copy
// of the same replica and cursor, which must agree on outcome, code, message
// and result.
template <class Root>
xo::XStatus apply_entry(xo::XBuffer<Root>& rep, const std::string& d, xo::XDeltaCursor& cur) {
#if !XBUFFER_NO_EXCEPTIONS
    std::optional<xo::XBuffer<Root>> twin;
    if (rep.raw().arena() && rep.has_root()) twin.emplace(rep.clone());
    else twin.emplace(xo::XBuffer<Root>(xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(rep.maximum_capacity()
                                                                                 ? rep.maximum_capacity()
                                                                                 : kLimit))));
    auto twin_cursor = cur;
    std::optional<xo::XError> thrown;
    try {
        twin->raw().template apply_delta_verified<Root>(d, twin_cursor);
    } catch (const xo::XException& e) {
        thrown = xo::XError{e.code(), e.what()};
    }
#endif
    auto r = rep.raw().template try_apply_delta_verified<Root>(d, cur);
    if (!r) need(r.code() != xo::XErrc::ok && !r.error().message.empty(), "rejected without a code and message");
    {
        // The receiver's map of checked bytes, kept from delta to delta,
        // equals the one built afresh (a stale mark could let a later delta
        // skip a check the whole verification makes).
        const char* what = "";
        const bool agree = xo::detail::DeltaAccess::checks_agree<Root>(cur, rep.raw(), what);
        need(agree, std::string("receiver map differs from a fresh one: ") + what);
    }
#if !XBUFFER_NO_EXCEPTIONS
    need(bool(thrown) != bool(r), std::string("try_apply_delta_verified ") + (r ? "accepted" : "rejected (" +
         r.error().message + ")") + " where apply_delta_verified " + (thrown ? "threw (" + thrown->message + ")"
                                                                           : "accepted"));
    if (thrown) {
        need(thrown->code == r.code() && thrown->message == r.error().message,
             "try_ and throwing entries report different errors: " + r.error().message + " / " + thrown->message);
    } else if (rep.raw().arena() && rep.has_root()) {
        need(payload_of(*twin) == payload_of(rep), "throwing entry produced a different payload");
        need(twin_cursor.version() == cur.version(), "throwing entry moved the cursor differently");
    }
#endif
    return r;
}

void same_state(fz::Root& src_root, Buffer& src, Buffer& rep, const std::string& where) {
    need(payload_of(src) == payload_of(rep), where + ": replica payload differs from the sender's");
    need(holes_of(src) == holes_of(rep), where + ": replica hole set differs from the sender's");
    need(dump(src_root) == dump(rep.plain_root()), where + ": replica contents differ");
    need(rep.save_compact(kTight) == src.save_compact(kTight), where + ": replica compact wire differs");
}

// Corrupted copies of `d` applied to the replica with a copy of its cursor,
// so that they take the same check path as `d` would (the throwing entry of
// apply_entry runs on a clone, which is verified in full: both must agree).
// An accepted one must verify; the replica is then restored from a clone,
// which the cursor no longer matches (its next delta is verified in full).
void corrupt_trials(Buffer& rep, const xo::XDeltaCursor& cur, const std::string& d, bool digest,
                    const std::string& expected_payload, std::mt19937_64& rng, const std::string& where) {
    const auto before = payload_of(rep);
    const auto before_holes = holes_of(rep);
    const auto before_dump = dump(rep.plain_root());
    for (int k = 0; k < 6; ++k) {
        std::string bad = d;
        switch (rng() % 6) {
        case 0: bad[rng() % bad.size()] ^= char(1u << (rng() % 8)); break;
        case 1: bad.resize(rng() % bad.size()); break;
        case 2: bad.push_back(char(rng())); break;
        case 3: bad[rng() % std::min<std::size_t>(bad.size(), 56)] ^= char(1u << (rng() % 8)); break;
        case 4: bad[bad.size() - 1 - rng() % std::max<std::size_t>(1, bad.size() / 4)] ^= char(1 + rng() % 255); break;
        case 5: { // a byte inside the block section
            const std::size_t from = std::min<std::size_t>(bad.size() - 1, 14 + (digest ? 8 : 0));
            bad[from + rng() % (bad.size() - from)] ^= char(1 + rng() % 255);
        } break;
        }
        if (bad == d) continue;
        auto saved = rep.clone();
        auto tc = cur;
        auto r = apply_entry(rep, bad, tc);
        if (!r) {
            need(payload_of(rep) == before && holes_of(rep) == before_holes,
                 where + ": a rejected delta changed the replica (" + r.error().message + ")");
            need(tc.version() == cur.version() && tc.stream() == cur.stream(), where + ": a rejected delta moved the cursor");
            need(dump(rep.plain_root()) == before_dump, where + ": a rejected delta changed the contents");
            ++totals.corrupt_rejected;
        } else {
            auto again = typed_load(rep.save_verified());
            need(bool(again), where + ": an accepted corrupted delta left a payload that does not verify");
            if (digest) need(payload_of(rep) == expected_payload, where + ": a digest delta accepted another result");
            ++totals.corrupt_accepted;
            rep = std::move(saved);
        }
    }
}

void fill(fz::Root& r, std::mt19937_64& rng) {
    r.epoch = rng();
    r.title = random_text(rng, 30);
    for (int i = int(rng() % 9); i > 0; --i) {
        auto& it = r.items.emplace_back();
        it.id = std::uint32_t(rng());
        it.flag = rng() & 1;
        it.name = random_text(rng, 30);
        for (int j = int(rng() % 7); j > 0; --j) it.vals.push_back(std::uint16_t(rng()));
    }
    for (int i = int(rng() % 5); i > 0; --i) r.tags.emplace_back(random_text(rng, 20), r.tags.get_stored_allocator());
    for (int i = int(rng() % 6); i > 0; --i) r.keys.insert(std::uint32_t(rng() % 1000));
}

// Changes that keep the structure (scalars, bools, vector elements, map
// values, inline strings that stay inline): deltas the receiver applies
// unchecked or with in-place checks.
void mutate_light(fz::Root& r, std::mt19937_64& rng) {
    for (int n = 1 + int(rng() % 4); n > 0; --n) {
        switch (rng() % 6) {
        case 0: r.epoch = rng(); break;
        case 1: if (!r.items.empty()) r.items[rng() % r.items.size()].id = std::uint32_t(rng()); break;
        case 2: if (!r.items.empty()) { auto& it = r.items[rng() % r.items.size()]; it.flag = !it.flag; } break;
        case 3:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                if (!it.vals.empty()) it.vals[rng() % it.vals.size()] = std::uint16_t(rng());
            }
            break;
        case 4:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                if (it.name.size() <= 10) it.name = random_text(rng, 10);
            }
            break;
        case 5: if (!r.attrs.empty()) r.attrs.begin()->second = rng(); break;
        }
        // Sizes within capacity: containers checked on their own (a set
        // insert or a vector push that grows the block is verified in full).
        if (rng() % 3 == 0) {
            if (rng() % 2) r.keys.insert(std::uint32_t(rng() % 1000));
            else if (!r.keys.empty()) r.keys.erase(*(r.keys.begin() + std::ptrdiff_t(rng() % r.keys.size())));
        }
        if (rng() % 3 == 0 && !r.items.empty()) {
            auto& it = r.items[rng() % r.items.size()];
            if (rng() % 2 || it.vals.empty()) it.vals.push_back(std::uint16_t(rng()));
            else it.vals.pop_back();
        }
    }
}

void random_stream(std::uint64_t seed, int steps) {
    std::mt19937_64 rng(seed);
    auto src = Buffer::create(4096, xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic));
    fill(src.plain_root(), rng);
    xo::XDeltaBaseline base(seed * 2 + 1);
    Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))}; // an empty arena: only a key delta applies
    xo::XDeltaCursor cur;
    // A second receiver of the same deltas that joins late: it starts from
    // the baseline's key_delta (the recorded state, same stream and version).
    Buffer late{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor late_cur;
    bool joined = false;
    for (int step = 0; step < steps; ++step) {
        const std::string where = "seed " + std::to_string(seed) + " step " + std::to_string(step);
        const auto op = rng() % 20;
        if (op == 0) {
            base.reset(); // the receiver asked for a resync: a key delta onto its current content
        } else if (op == 1) {
            src.reset(); // the payload shrinks
            fill(src.plain_root(), rng);
            ++totals.shrinks;
        } else if (op < 9 && op > 2) {
            mutate_light(src.plain_root(), rng);
        } else if (op != 2) { // op 2: nothing changes
            mutate_valid(src.plain_root(), rng);
            if (rng() % 4 == 0) src.plain_root().epoch ^= std::uint64_t(1) << (rng() % 64); // one bit
        }
        xo::XDeltaOptions options;
        options.digest = rng() % 2;
        options.whole_blocks = rng() % 4 == 0;
        std::string d = "stale bytes from an earlier delta";
        const auto stats = src.save_delta_into(d, base, options);
        need(stats.delta_bytes == d.size(), where + ": stats disagree with the delta size");
        // Whole blocks: every block but block 0 (it starts in the arena
        // header) and one ending past used_end carries 64 bytes.
        need(!options.whole_blocks || stats.blocks <= 1 || stats.changed_bytes > (stats.blocks - 2u) * 64u,
             where + ": whole_blocks sent masked blocks");
        if (stats.empty) {
            need(d.empty() && !stats.key, where + ": an empty delta wrote bytes");
            need(payload_of(src) == payload_of(rep), where + ": empty delta although the payload changed");
            ++totals.empties;
            continue;
        }
        need(stats.key == (op == 0 || step == 0), where + ": unexpected key delta");
        ++totals.deltas;
        totals.keys += stats.key;
        totals.digests += options.digest;
        totals.delta_bytes += d.size();
        totals.full_bytes += src.save_verified().size();
        if (!stats.key && rng() % 2 == 0) corrupt_trials(rep, cur, d, options.digest, payload_of(src), rng, where);
        auto r = apply_entry(rep, d, cur);
        need(bool(r), where + ": delta rejected: " + (r ? std::string() : r.error().message));
        need((cur.last_check() == xo::XDeltaCheck::key) == stats.key, where + ": key delta not reported as key");
        ++totals.checks[std::size_t(cur.last_check())];
        same_state(src.plain_root(), src, rep, where);
        need(cur.version() == base.version() && cur.stream() == base.stream(), where + ": cursor does not follow");
        if (joined) {
            auto lr = apply_entry(late, d, late_cur);
            need(bool(lr), where + ": late receiver rejected a shared delta: " + (lr ? std::string() : lr.error().message));
            same_state(src.plain_root(), src, late, where + " (late receiver)");
        } else if (rng() % 5 == 0) {
            const auto version = base.version();
            std::string k = "stale";
            base.key_delta_into(k, options);
            need(base.version() == version && !base.empty(), where + ": key_delta_into advanced the baseline");
            need(k == base.key_delta(options), where + ": key_delta and key_delta_into differ");
            auto lr = apply_entry(late, k, late_cur);
            need(bool(lr), where + ": late key delta rejected: " + (lr ? std::string() : lr.error().message));
            same_state(src.plain_root(), src, late, where + " (late join)");
            need(late_cur.version() == base.version() && late_cur.stream() == base.stream(),
                 where + ": late cursor does not follow the baseline");
            ++totals.late_joins;
            joined = true;
        }
        // The same delta again no longer applies, and changes nothing.
        if (rng() % 8 == 0) {
            const auto held = payload_of(rep);
            auto again = apply_entry(rep, d, cur);
            if (!stats.key) {
                need(!again && again.code() == xo::XErrc::delta_base_mismatch, where + ": a repeated delta applied");
                need(payload_of(rep) == held, where + ": a repeated delta changed the replica");
            } else {
                need(bool(again) && payload_of(rep) == held, where + ": a repeated key delta failed");
            }
        }
    }
}

std::string varint(std::uint32_t v) {
    std::string out;
    for (; v >= 0x80; v >>= 7) out += char(0x80 | (v & 0x7F));
    return out + char(v);
}

// A delta header (format 1.0) without EXTENT: used_end and root unchanged.
std::string delta_header(std::uint64_t stream, std::uint32_t version, std::uint32_t blocks, std::uint32_t flags = 0) {
    std::string h = {'X', 'D', char(0x20), char(flags)};
    h.append(reinterpret_cast<const char*>(&stream), 8);
    return h + varint(version) + varint(blocks);
}

std::string delta_of(Buffer& src, xo::XDeltaBaseline& base, xo::XDeltaOptions options = {}) {
    std::string d;
    (void)src.save_delta_into(d, base, options);
    return d;
}

void fixed_cases() {
    // xxHash64, seed 0 (reference values of the xxHash library).
    {
        const std::string p768 = [] { std::string s; for (int r = 0; r < 3; ++r) for (int i = 0; i < 256; ++i) s += char(i); return s; }();
        const struct { std::string in; std::uint64_t want; } vec[] = {
            {"", 0xef46db3751d8e999ull}, {"a", 0xd24ec4f1a98c6e5bull}, {"abc", 0x44bc2cf5ad770999ull},
            {p768, 0x8e03c838c596036full}, {std::string(31, 'x'), 0x60dd0d01083b99f0ull},
            {std::string(32, 'y'), 0x64da1f1d3495ce66ull}, {std::string(33, 'z') + "tail1234567", 0x8f6a8b73f8da89fcull}};
        for (const auto& v : vec)
            need(xo::detail::xxh64(v.in.data(), v.in.size()) == v.want, "xxh64 differs from the reference");
    }
    std::mt19937_64 rng(7);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);

    // A key delta into a default-constructed buffer (storage of the default
    // maximum, as load_verified would), then empty and incremental deltas.
    {
        auto src = Buffer::create(4096, cap);
        fill(src.plain_root(), rng);
        xo::XDeltaBaseline base;
        Buffer rep;
        xo::XDeltaCursor cur;
        need(cur.empty() && base.empty(), "fresh cursor or baseline not empty");
        const auto key = delta_of(src, base);
        need(!key.empty() && base.version() == 1 && base.stream() != 0, "first delta is not a key delta");
        need(bool(apply_entry(rep, key, cur)), "key delta into a default buffer rejected");
        same_state(src.plain_root(), src, rep, "default buffer");
        std::string d = "x";
        const auto stats = src.save_delta_into(d, base);
        need(stats.empty && d.empty() && base.version() == 1, "unchanged buffer gave a delta");
        src.plain_root().epoch += 1;
        const auto small = delta_of(src, base);
        need(small.size() <= 20, "one changed scalar gave a large delta: " +
             std::to_string(small.size()));
        need(bool(apply_entry(rep, small, cur)), "scalar delta rejected");
        same_state(src.plain_root(), src, rep, "scalar");
    }

    // Base mismatch: out of order, repeated, on an empty cursor, another stream.
    {
        auto src = Buffer::create(4096, cap);
        fill(src.plain_root(), rng);
        xo::XDeltaBaseline base;
        Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
        xo::XDeltaCursor cur;
        need(bool(apply_entry(rep, delta_of(src, base), cur)), "key rejected");
        src.plain_root().title = "first";
        const auto d1 = delta_of(src, base);
        src.plain_root().title = "second, long enough for a heap block";
        const auto d2 = delta_of(src, base);
        const auto held = payload_of(rep);
        auto r = apply_entry(rep, d2, cur);
        need(!r && r.code() == xo::XErrc::delta_base_mismatch && payload_of(rep) == held, "out-of-order delta applied");
        need(bool(apply_entry(rep, d1, cur)), "d1 rejected");
        r = apply_entry(rep, d1, cur);
        need(!r && r.code() == xo::XErrc::delta_base_mismatch, "repeated delta applied");
        need(bool(apply_entry(rep, d2, cur)), "d2 rejected");
        same_state(src.plain_root(), src, rep, "in order");

        Buffer other{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
        xo::XDeltaCursor empty;
        r = apply_entry(other, d1, empty);
        need(!r && r.code() == xo::XErrc::delta_base_mismatch && empty.empty(), "non-key delta on an empty cursor");

        xo::XDeltaBaseline second; // another stream of the same buffer
        (void)delta_of(src, second);
        src.plain_root().epoch ^= 5;
        const auto foreign = delta_of(src, second);
        r = apply_entry(rep, foreign, cur);
        need(!r && r.code() == xo::XErrc::delta_base_mismatch, "delta of another stream applied");
    }

    // A replica changed locally: a digest delta rejects and rolls back.
    {
        auto src = Buffer::create(4096, cap);
        fill(src.plain_root(), rng);
        xo::XDeltaBaseline base;
        Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
        xo::XDeltaCursor cur;
        need(bool(apply_entry(rep, delta_of(src, base), cur)), "key rejected");
        rep.plain_root().epoch ^= 0xFF; // not allowed by the contract: replicas are read-only
        const auto changed = payload_of(rep);
        src.plain_root().title = "after the local change";
        xo::XDeltaOptions with_digest;
        with_digest.digest = true;
        const auto d = delta_of(src, base, with_digest);
        auto r = apply_entry(rep, d, cur);
        need(!r && r.code() == xo::XErrc::digest_mismatch, "digest did not catch a locally changed replica");
        need(payload_of(rep) == changed && cur.version() == 1, "digest rejection did not roll back");
        // Resync: a key delta onto the replica's current content.
        base.reset();
        need(bool(apply_entry(rep, delta_of(src, base, with_digest), cur)), "resync key delta rejected");
        same_state(src.plain_root(), src, rep, "resync");
    }

    // The replica's maximum capacity: growth past it rejects, nothing changes.
    {
        auto src = Buffer::create(4096, cap);
        fill(src.plain_root(), rng);
        xo::XDeltaBaseline base;
        Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(64 * 1024))};
        xo::XDeltaCursor cur;
        need(bool(apply_entry(rep, delta_of(src, base), cur)), "key rejected");
        auto& big = src.plain_root().items.emplace_back();
        for (int i = 0; i < 40000; ++i) big.vals.push_back(std::uint16_t(i));
        const auto held = payload_of(rep);
        auto r = apply_entry(rep, delta_of(src, base), cur);
        need(!r && r.code() == xo::XErrc::capacity_exceeded, "growth past the maximum capacity applied");
        need(payload_of(rep) == held && cur.version() == 1, "capacity rejection changed the replica");
    }

    // A key delta rejected after its header: the buffer is left empty, the
    // cursor cleared; a good key delta then applies.
    {
        auto src = Buffer::create(4096, cap);
        fill(src.plain_root(), rng);
        src.plain_root().items.emplace_back().name = "a heap string that is long enough";
        xo::XDeltaBaseline base;
        Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
        xo::XDeltaCursor cur;
        auto key = delta_of(src, base);
        need(bool(apply_entry(rep, key, cur)), "key rejected");
        base.reset();
        src.plain_root().epoch += 3;
        key = delta_of(src, base);
        // used_end (the second header varint) one word further: the header
        // checks pass, verification of the patched payload rejects (its last
        // word is neither live nor free).
        std::size_t at = 12;
        const auto skip_varint = [&] { while (std::uint8_t(key[at]) & 0x80) ++at; ++at; };
        skip_varint();  // version
        const std::size_t used_at = at;
        std::uint32_t used = 0;
        for (int shift = 0;; shift += 7) {
            used |= std::uint32_t(std::uint8_t(key[at]) & 0x7F) << shift;
            if (!(std::uint8_t(key[at++]) & 0x80)) break;
        }
        const std::string bad = key.substr(0, used_at) + varint(used + 1) + key.substr(at);
        auto r = apply_entry(rep, bad, cur);
        need(!r && cur.empty() && !rep.has_root(), "rejected key delta did not leave the buffer empty");
        need(bool(apply_entry(rep, key, cur)), "good key delta after a rejected one");
        same_state(src.plain_root(), src, rep, "key after reject");
    }
}

// Viewport-like model: a client's view of up to 128 units in stable slots;
// each tick some move, some lose hp, two leave and two enter. Reports delta
// sizes against the full wires.
void view_sizes() {
    using ViewBuffer = xo::XBuffer<dz::View>;
    std::mt19937_64 rng(42);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto server = ViewBuffer::create(4096, cap);
    auto& v = server.plain_root();
    v.slots.resize(128);
    std::uint32_t next_id = 1;
    auto enter = [&](dz::Unit& u) {
        u.id = next_id++;
        u.owner = std::uint32_t(rng() % 8);
        u.x = std::int32_t(rng() % 512);
        u.y = std::int32_t(rng() % 384);
        u.hp = 100;
        u.state = 1;
        u.name = "unit-" + std::to_string(u.id) + (rng() % 2 ? "-veteran" : "");
    };
    for (std::size_t i = 0; i < 120; ++i) enter(v.slots[i]);
    v.live = 120;
    xo::XDeltaBaseline base;
    ViewBuffer client{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor cur;
    std::string d;
    (void)server.save_delta_into(d, base);
    need(bool(client.raw().try_apply_delta_verified<dz::View>(d, cur)), "view key delta rejected");
    const std::size_t key_bytes = d.size();
    std::uint64_t delta_sum = 0, full_sum = 0, compact_sum = 0, blocks = 0;
    const int ticks = 200;
    for (int t = 0; t < ticks; ++t) {
        ++v.tick;
        for (auto& u : v.slots) {
            if (u.state == 0) continue;
            if (rng() % 10 < 3) { u.x += std::int32_t(rng() % 7) - 3; u.y += std::int32_t(rng() % 7) - 3; }
            if (rng() % 20 == 0) u.hp -= std::int32_t(1 + rng() % 10);
        }
        for (int k = 0; k < 2; ++k) { // two leave, two enter
            auto& gone = v.slots[rng() % v.slots.size()];
            if (gone.state != 0) { gone = dz::Unit{}; --v.live; }
        }
        for (auto& u : v.slots) {
            if (v.live >= 120) break;
            if (u.state == 0) { enter(u); ++v.live; }
        }
        const auto stats = server.save_delta_into(d, base);
        delta_sum += d.size();
        blocks += stats.blocks;
        full_sum += server.save_verified().size();
        compact_sum += server.save_compact(kTight).size();
        need(bool(client.raw().try_apply_delta_verified<dz::View>(d, cur)), "view delta rejected at tick " + std::to_string(t));
        need(payload_of(client) == payload_of(server), "view replica differs at tick " + std::to_string(t));
    }
    std::cout << "view (120 units, 30% move, 5% hp, 2 leave + 2 enter per tick): key delta " << key_bytes
              << " B; per tick: delta " << delta_sum / ticks << " B in " << blocks / ticks << " blocks, save_verified "
              << full_sum / ticks << " B, save_compact " << compact_sum / ticks << " B\n";
    need(delta_sum * 4 < compact_sum, "view deltas are not much smaller than compact wires");
}

// The block scan against a byte-by-byte reference: the blocks (offset, mask,
// whole) holding bytes of [from, n) and the updated copy, and both
// block-mask versions.
// The 64-byte block mask (SSE2 on x86-64, NEON on AArch64, the word form
// elsewhere) and the word form against a byte-by-byte reference: no byte
// changed, each single byte, all bytes, and random masks of every density, at
// 16 alignments; then blocks that end where a readable page ends (POSIX), so
// a read past the block's 64 bytes faults.
void block_mask_case() {
    std::mt19937_64 rng(20261202);
    std::uint64_t checked = 0;
    const auto check = [&](const char* a, const char* b) {
        std::uint64_t ref = 0;
        for (std::size_t k = 0; k < 64; ++k) if (a[k] != b[k]) ref |= std::uint64_t(1) << k;
        need(xo::detail::delta_block_mask(a, b) == ref, "block mask: differs from the reference");
        need(xo::detail::delta_block_mask_words(a, b) == ref, "block mask: word form differs from the reference");
        ++checked;
    };
    const auto exercise = [&](char* a, char* b, int trials) {
        for (std::size_t k = 0; k < 64; ++k) a[k] = static_cast<char>(rng());
        std::memcpy(b, a, 64);
        check(a, b);
        for (std::size_t k = 0; k < 64; ++k) {
            for (unsigned flip : {1u << (k % 8), 0x80u, 0xFFu}) {
                b[k] = static_cast<char>(static_cast<unsigned char>(a[k]) ^ flip);
                check(a, b);
            }
            b[k] = a[k];
        }
        for (std::size_t k = 0; k < 64; ++k) b[k] = static_cast<char>(~static_cast<unsigned char>(a[k]));
        check(a, b);
        for (int t = 0; t < trials; ++t) {
            const auto density = rng() % 65;
            for (std::size_t k = 0; k < 64; ++k)
                b[k] = rng() % 64 < density ? static_cast<char>(static_cast<unsigned char>(a[k]) ^ (1u + rng() % 255u))
                                            : a[k];
            check(a, b);
        }
    };
    alignas(64) char sa[64 + 16], sb[64 + 16];
    for (std::size_t off = 0; off < 16; ++off) exercise(sa + off, sb + off, 2000);
#if defined(__unix__) || defined(__APPLE__)
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    // [a's page][guard][b's page][guard]: each block ends where its page ends.
    void* map = ::mmap(nullptr, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    need(map != MAP_FAILED, "block mask: mmap failed");
    char* const pages = static_cast<char*>(map);
    need(::mprotect(pages + page, page, PROT_NONE) == 0 && ::mprotect(pages + 3 * page, page, PROT_NONE) == 0,
         "block mask: mprotect failed");
    exercise(pages + page - 64, pages + 3 * page - 64, 2000);
    ::munmap(map, 4 * page);
#endif
    need(checked > 16 * 2000, "block mask: too few checks");
}

void diff_reference_case() {
    std::mt19937_64 rng(20261102);
    xo::detail::DeltaBlockBuffer blocks;
    struct Want { std::size_t offset; std::uint64_t mask; bool whole; };
    std::vector<Want> want;
    for (int trial = 0; trial < 3000; ++trial) {
        const std::size_t n = 48 + 8 * std::size_t(rng() % 90);
        const std::size_t from = std::min<std::size_t>(n, rng() % 2 ? 48 : 8 * (rng() % 10));
        std::vector<char> cur(n), base(n);
        for (auto& c : cur) c = char(rng());
        base = cur;
        // Changes in clusters, often next to 64-byte block edges.
        const int clusters = int(rng() % 12);
        for (int c = 0; c < clusters; ++c) {
            std::size_t at = rng() % 2 ? from + (rng() % 12) * 64 + (rng() % 7) - 3 : rng() % n;
            const std::size_t len = 1 + rng() % 9;
            for (std::size_t k = 0; k < len; ++k, at += 1 + (rng() % 4 == 0 ? rng() % 5 : 0))
                if (at < n) base[at] = char(base[at] ^ char(1 + rng() % 255));
        }
        if (trial % 50 == 0) for (auto& c : base) c = char(rng());   // everything differs
        if (trial % 50 == 1) for (std::size_t i = from; i + 1 < n; i += 2) base[i] = char(~cur[i]); // every other byte
        want.clear();
        // Blocks at multiples of 64; bytes below from are never in a mask.
        for (std::size_t start = from / 64 * 64; start < n; start += 64) {
            std::uint64_t mask = 0;
            for (std::size_t k = 0; k < 64 && start + k < n; ++k)
                if (start + k >= from && cur[start + k] != base[start + k]) mask |= std::uint64_t(1) << k;
            if (mask == 0) continue;
            int mask_bytes = 0;
            for (int k = 0; k < 8; ++k) mask_bytes += ((mask >> (8 * k)) & 0xFF) != 0;
            const bool whole = start >= from && start + 64 <= n && mask_bytes + std::popcount(mask) >= 64;
            want.push_back({start, mask, whole});
        }
        std::vector<char> copy = base;
        (void)xo::detail::delta_diff_update(cur.data(), copy.data(), from, n, blocks);
        need(blocks.size() == want.size(), "diff: block count differs from the reference");
        for (std::size_t r = 0; r < blocks.size(); ++r)
            need(blocks[r].offset == want[r].offset && blocks[r].mask == want[r].mask &&
                     bool(blocks[r].whole) == want[r].whole,
                 "diff: block differs from the reference");
        need(std::equal(copy.begin() + std::ptrdiff_t(from), copy.end(), cur.begin() + std::ptrdiff_t(from)) &&
                 std::equal(copy.begin(), copy.begin() + std::ptrdiff_t(from), base.begin()),
             "diff: the recorded copy was not brought up to date");
        // Masked writes and reads round-trip, in every version (plain,
        // shuffle, the dispatching one; with and without room to read past
        // the bytes), and leave the other bytes as they were.
        for (const auto& blk : blocks) {
            if (blk.whole || blk.offset + 64 > n) continue;
            const char* src = cur.data() + blk.offset;
            const auto count = std::size_t(std::popcount(blk.mask));
            char packed[3][64 + 8];
            const char* ends[3] = {
                xo::detail::delta_put_masked_plain(packed[0], src, blk.mask),
                xo::detail::delta_put_masked(packed[1], src, blk.mask),
                xo::detail::delta_shuffle_supported() ? xo::detail::delta_put_masked_shuffle(packed[2], src, blk.mask)
                                                      : xo::detail::delta_put_masked_plain(packed[2], src, blk.mask)};
            for (int v = 0; v < 3; ++v) {
                need(ends[v] == packed[v] + count, "diff: masked write has the wrong length");
                need(std::equal(packed[v], packed[v] + count, packed[0]), "diff: masked write versions differ");
            }
            for (int v = 0; v < 4; ++v) {
                char out[64];
                for (auto& c : out) c = static_cast<char>(rng());
                char before[64];
                std::memcpy(before, out, 64);
                const char* got = nullptr;
                if (v == 0) got = xo::detail::delta_get_masked_plain(out, packed[0], blk.mask);
                else if (v == 1) got = xo::detail::delta_get_masked(out, packed[0], blk.mask, packed[0] + count);
                else if (v == 2) got = xo::detail::delta_get_masked(out, packed[0], blk.mask, packed[0] + sizeof packed[0]);
                else got = xo::detail::delta_shuffle_supported()
                               ? xo::detail::delta_get_masked_shuffle(out, packed[0], blk.mask)
                               : xo::detail::delta_get_masked_plain(out, packed[0], blk.mask);
                need(got == packed[0] + count, "diff: masked read has the wrong length");
                for (std::size_t k = 0; k < 64; ++k)
                    need(out[k] == (blk.mask >> k & 1 ? src[k] : before[k]), "diff: masked round trip differs");
            }
        }
        // Both block-mask versions against the reference, at every offset.
        for (std::size_t i = 0; i + 64 <= n; i += 1 + rng() % 9) {
            std::uint64_t ref = 0;
            for (std::size_t k = 0; k < 64; ++k) if (cur[i + k] != base[i + k]) ref |= std::uint64_t(1) << k;
            need(xo::detail::delta_block_mask(cur.data() + i, base.data() + i) == ref &&
                     xo::detail::delta_block_mask_words(cur.data() + i, base.data() + i) == ref,
                 "diff: block mask differs from the reference");
        }
    }
}

// Hand-made block sections that the parser must reject, before a byte of the
// replica changes.
void block_section_case() {
    std::mt19937_64 rng(11);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto src = Buffer::create(4096, cap);
    fill(src.plain_root(), rng);
    xo::XDeltaBaseline base;
    Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor cur;
    need(bool(apply_entry(rep, delta_of(src, base), cur)), "block section: key delta rejected");
    src.plain_root().epoch += 1;
    // Whole blocks: a scan delta of few changed blocks is a run frame otherwise.
    xo::XDeltaOptions whole;
    whole.whole_blocks = true;
    const std::string good = delta_of(src, base, whole);
    const std::size_t used = std::size_t(rep.raw().arena()->used_end);
    const std::size_t last = (used - 1) / 64; // index of the last block (block k: bytes [64k, 64k + 64))
    const auto make = [&](std::uint32_t count, std::string section) {
        return delta_header(cur.stream(), cur.version() + 1, count) + section;
    };
    const std::size_t header_size = make(1, "").size();
    need(good.compare(0, header_size, make(1, "")) == 0, "block section: the scalar delta is not one plain block");
    struct Case { const char* what; std::string delta; xo::XErrc code; };
    std::vector<Case> cases = {
        {"a zero mask byte", make(1, std::string("\x01\x03\x01\0", 4) + "a"), xo::XErrc::invalid_extent_table},
        {"a block at used", make(1, varint(std::uint32_t((used + 63) / 64)) + "\x01\x01" + "a"),
         xo::XErrc::invalid_extent_table},
        {"a block far past used", make(1, varint(0x0FFFFFFF) + "\x01\x01" + "a"), xo::XErrc::invalid_extent_table},
        {"a second block past used", make(2, std::string("\x01\x01\x01", 3) + "a" + varint(std::uint32_t(last)) +
                                                 "\x01\x01" + "b"),
         xo::XErrc::invalid_extent_table},
        {"a truncated entry", make(1, std::string("\x01\x01", 2)), xo::XErrc::size_mismatch},
        {"missing changed bytes", make(1, std::string("\x01\x01\x03", 3) + "a"), xo::XErrc::size_mismatch},
        {"a missing mask byte", make(1, std::string("\x01\x03\x01", 3)), xo::XErrc::size_mismatch},
        {"a block count past the section", make(100, std::string("\x01\x01\x01", 3) + "a"), xo::XErrc::size_mismatch},
        {"trailing bytes", make(1, std::string("\x01\x01\x01", 3) + "ab"), xo::XErrc::size_mismatch},
        // Block 0 starts in the image header, whose first 32 bytes no delta
        // writes.
        {"block 0 whole", make(1, std::string(2, '\0') + std::string(64, 'w')), xo::XErrc::invalid_extent_table},
        {"a mask bit in the header", make(1, std::string("\0\x01\x01", 3) + "a"), xo::XErrc::invalid_extent_table},
        {"a mask bit just below 32", make(1, std::string("\0\x18\x80\x01", 4) + "ab"),
         xo::XErrc::invalid_extent_table},
    };
    // Header cases.
    const std::string body = good.substr(header_size);
    cases.push_back({"a bad magic", "XE" + good.substr(2), xo::XErrc::bad_magic});
    cases.push_back({"format 1.0", good.substr(0, 2) + char(0x10) + good.substr(3), xo::XErrc::unsupported_version});
    cases.push_back({"format 2.1", good.substr(0, 2) + char(0x21) + good.substr(3), xo::XErrc::unsupported_version});
    cases.push_back({"format 3.0", good.substr(0, 2) + char(0x30) + good.substr(3), xo::XErrc::unsupported_version});
    cases.push_back({"an unknown flag", delta_header(cur.stream(), cur.version() + 1, 1, 0x10) + body,
                     xo::XErrc::unsupported_flags});
    cases.push_back({"a header cut before its varints", good.substr(0, 12), xo::XErrc::truncated});
    cases.push_back({"a header cut in a varint", good.substr(0, 12) + char(0x81), xo::XErrc::truncated});
    cases.push_back({"a key delta without extent",
                     delta_header(cur.stream(), cur.version() + 1, 1, xo::XDELTA_FLAG_KEY) +
                         std::string(16, '\0') + body,
                     xo::XErrc::unsupported_flags});
    cases.push_back({"a stream of 0", delta_header(0, cur.version() + 1, 1) + body, xo::XErrc::delta_base_mismatch});
    cases.push_back({"another stream", delta_header(cur.stream() ^ 1, cur.version() + 1, 1) + body,
                     xo::XErrc::delta_base_mismatch});
    if (used % 64 != 0) {
        const std::size_t tail = used % 64; // bytes of the last, shorter block
        cases.push_back({"a whole block past used", make(1, varint(std::uint32_t(last)) + std::string(1, '\0') +
                                                                std::string(64, 'w')),
                         xo::XErrc::invalid_extent_table});
        std::string mask(8, '\0');
        mask[tail / 8] = char(1u << (tail % 8));  // the first byte at used
        std::string sel(1, char(1u << (tail / 8)));
        cases.push_back({"a mask bit at used", make(1, varint(std::uint32_t(last)) + sel + mask.substr(tail / 8, 1) + "a"),
                         xo::XErrc::invalid_extent_table});
    }
    // The good delta, rebuilt from parts, applies (the cases differ from it
    // only where they say).
    need(make(1, good.substr(header_size)) == good, "block section: rebuilt delta differs");
    const auto before = payload_of(rep);
    for (const auto& c : cases) {
        auto trial = rep.clone();
        auto tc = cur;
        auto r = apply_entry(trial, c.delta, tc);
        need(!r, std::string("block section: accepted ") + c.what);
        need(r.code() == c.code, std::string("block section: wrong code for ") + c.what + ": " + r.error().message);
        need(payload_of(trial) == before && tc.version() == cur.version(),
             std::string("block section: rejecting ") + c.what + " changed the replica");
    }
    need(bool(apply_entry(rep, good, cur)), "block section: the good delta was rejected");
    same_state(src.plain_root(), src, rep, "block section");
}

// A delta with one block that writes `bytes` at payload offset `at`, as the
// next delta of the cursor's stream onto the replica's current extent.
// One delta writing `bytes` at payload offset `at` (one block entry per
// 64-byte block it touches: block k is payload bytes [64k, 64k + 64)).
std::string poke_delta(const xo::XUntypedBuffer& rep, const xo::XDeltaCursor& cur, std::size_t at, const std::string& bytes) {
    std::string section;
    std::uint32_t blocks = 0;
    std::size_t prev = 0;
    for (std::size_t from = 0; from < bytes.size();) {
        const std::size_t i = at + from, block = i / 64, n = std::min(bytes.size() - from, 64 - i % 64);
        std::uint64_t mask = 0;
        for (std::size_t k = 0; k < n; ++k) mask |= std::uint64_t(1) << (i % 64 + k);
        section += varint(std::uint32_t(blocks == 0 ? block : block - prev - 1));
        unsigned sel = 0;
        for (int w = 0; w < 8; ++w) if ((mask >> (8 * w)) & 0xFF) sel |= 1u << w;
        section += char(sel);
        for (int w = 0; w < 8; ++w) if ((mask >> (8 * w)) & 0xFF) section += char(mask >> (8 * w));
        section += bytes.substr(from, n);
        prev = block;
        ++blocks;
        from += n;
    }
    (void)rep;
    return delta_header(cur.stream(), cur.version() + 1, blocks) + section;
}
template <class T>
std::string poke_delta(const xo::XBuffer<T>& rep, const xo::XDeltaCursor& cur, std::size_t at, const std::string& bytes) {
    return poke_delta(rep.raw(), cur, at, bytes);
}

// Which check each kind of change takes, and the in-place checks rejecting
// what verification rejects.
void check_path_case() {
    std::mt19937_64 rng(5);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto src = Buffer::create(4096, cap);
    auto& r = src.plain_root();
    r.title = "short";
    for (int i = 0; i < 3; ++i) {
        auto& it = r.items.emplace_back();
        it.id = std::uint32_t(i + 1);
        it.name = "n" + std::to_string(i);
        for (int j = 0; j < 4; ++j) it.vals.push_back(std::uint16_t(j));
    }
    r.items.reserve(8);
    r.items[0].vals.reserve(16);
    r.keys.reserve(8);
    r.keys.insert(5);
    r.title = "a title that is long enough for a heap block";
    r.attrs.emplace(xo::XString("hp", r.attrs.get_stored_allocator()), 10);
    xo::XDeltaBaseline base;
    Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor cur;
    need(bool(apply_entry(rep, delta_of(src, base), cur)) && cur.last_check() == xo::XDeltaCheck::key,
         "check path: key delta");
    const auto step = [&](const char* what, xo::XDeltaCheck want, auto&& change) {
        change();
        const auto d = delta_of(src, base);
        need(!d.empty(), std::string("check path: no delta for ") + what);
        auto res = apply_entry(rep, d, cur);
        need(bool(res), std::string("check path: rejected ") + what + (res ? "" : ": " + res.error().message));
        need(cur.last_check() == want, std::string("check path: unexpected check for ") + what + ": " +
                                           std::to_string(int(cur.last_check())));
        same_state(src.plain_root(), src, rep, std::string("check path: ") + what);
    };
    using C = xo::XDeltaCheck;
    step("a scalar", C::none, [&] { r.epoch = 77; });
    step("vector elements", C::none, [&] { r.items[1].vals[2] = 9; r.items[2].id = 30; });
    step("a map value", C::none, [&] { r.attrs.begin()->second = 11; });
    step("inline characters", C::none, [&] { r.items[0].name = "m0"; });
    step("a bool", C::in_place, [&] { r.items[1].flag = true; });
    step("an inline length", C::in_place, [&] { r.items[0].name = "longer"; });
    step("an inline string emptied", C::in_place, [&] { r.items[2].name = ""; });
    step("a scalar after in-place checks", C::none, [&] { r.epoch = 78; });
    step("a heap string", C::in_place, [&] { r.items[2].name = "a name too long to be inline"; });
    step("a heap string within its block", C::in_place, [&] { r.title = "a shorter title, still on the heap"; });
    step("a set insert within capacity", C::in_place, [&] { r.keys.insert(7); r.keys.insert(1); });
    step("a set erase", C::in_place, [&] { r.keys.erase(*r.keys.begin()); });
    step("scalar vector sizes within capacity", C::in_place, [&] { r.items[0].vals.push_back(4); r.items[0].vals.push_back(5); });
    step("a scalar vector shrinks", C::in_place, [&] { r.items[0].vals.pop_back(); });
    step("a set insert past capacity", C::in_place, [&] { for (std::uint32_t k = 100; k < 120; ++k) r.keys.insert(k); });
    step("a scalar vector past capacity", C::in_place, [&] { for (int k = 0; k < 40; ++k) r.items[1].vals.push_back(std::uint16_t(k)); });
    step("a heap string past its block", C::in_place, [&] { r.items[2].name = std::string(70, 'q'); });
    step("a scalar after moves", C::none, [&] { r.epoch = 80; });
    step("heap strings become inline and empty", C::in_place, [&] { r.items[2].name = "tiny"; r.title = ""; });
    step("an empty string gets a block", C::in_place, [&] { r.title = "a title that comes back on the heap again"; });
    step("a vector of records grows within capacity", C::in_place, [&] { r.items.emplace_back().id = 9; });
    step("a new record with a heap name and values", C::in_place, [&] {
        auto& it = r.items.emplace_back();
        it.id = 10;
        it.name = "a record name that needs a heap block";
        for (int k = 0; k < 5; ++k) it.vals.push_back(std::uint16_t(k));
    });
    step("a vector of records shrinks", C::in_place, [&] { r.items.pop_back(); });
    // (items[0..2] stay where they are: the hand-made deltas below use them.)
    step("a vector of records past capacity", C::in_place, [&] {
        for (std::uint32_t k = 0; k < 6; ++k) {
            auto& it = r.items.emplace_back();
            it.id = 20 + k;
            it.name = k % 2 ? "short" : "a record name long enough for a heap block";
            it.vals.push_back(std::uint16_t(k));
        }
    });
    step("a record erased from the middle", C::in_place, [&] { r.items.erase(r.items.begin() + 4); });
    step("records erased and one added", C::in_place, [&] {
        r.items.erase(r.items.begin() + 3);
        r.items.erase(r.items.begin() + 5);
        r.items.emplace_back().name = "another record name long enough for a heap block";
    });
    step("a scalar vector gets its first block", C::in_place, [&] { r.items.back().vals.push_back(1); });
    step("a scalar after a full check", C::none, [&] { r.epoch = 79; });

    // Hand-made deltas through the in-place checks and the unchecked path.
    const char* rbase = static_cast<const char*>(rep.raw().get_address());
    const auto off = [&](const void* p) { return std::size_t(static_cast<const char*>(p) - rbase); };
    const auto rejects = [&](const char* what, const std::string& d, const char* text) {
        const auto before = payload_of(rep);
        auto tc = cur;
        auto res = apply_entry(rep, d, tc);
        need(!res, std::string("check path: accepted ") + what);
        need(res.error().message.find(text) != std::string::npos,
             std::string("check path: wrong error for ") + what + ": " + res.error().message);
        need(payload_of(rep) == before && tc.version() == cur.version(),
             std::string("check path: rejecting ") + what + " changed the replica");
    };
    rejects("a bool of 2", poke_delta(rep, cur, off(&rep.plain_root().items[0].flag), std::string(1, '\x02')),
            "invalid bool representation");
    rejects("inline padding", poke_delta(rep, cur, off(&rep.plain_root().items[0].name) + 9, std::string(1, 'z')),
            "nonzero padding");
    rejects("an inline length of 11", poke_delta(rep, cur, off(&rep.plain_root().items[0].name) + 11, std::string(1, char(0x8B))),
            "exceeds 10");
    rejects("unordered set keys", poke_delta(rep, cur, off(&*rep.plain_root().keys.begin()), std::string(4, '\xFF')),
            "set keys not strictly ordered");
    rejects("a vector size past capacity", poke_delta(rep, cur, off(&rep.plain_root().items[0].vals) + 4, std::string(1, '\x7F')),
            "size exceeds capacity");
    rejects("a missing terminator",
            poke_delta(rep, cur, off(rep.plain_root().title.data() + rep.plain_root().title.size()), std::string(1, 'x')),
            "missing terminator");
    {
        // Moved blocks are checked against the live and free blocks.
        const std::size_t head = off(&rep.plain_root().items[0].vals);
        const auto head_bytes = [&](std::int64_t data_at, std::uint32_t size, std::uint32_t capacity) {
            const auto delta = std::int32_t(data_at - std::int64_t(head));
            std::string b(12, '\0');
            std::memcpy(&b[0], &delta, 4);
            std::memcpy(&b[4], &size, 4);
            std::memcpy(&b[8], &capacity, 4);
            return b;
        };
        rejects("a vector block onto another live block",
                poke_delta(rep, cur, head, head_bytes(std::int64_t(off(rep.plain_root().items[2].vals.data())), 2, 4)),
                "wire validation");
        rejects("a vector block over the arena header", poke_delta(rep, cur, head, head_bytes(8, 2, 4)),
                "wire validation");
        rejects("a vector block past used_end",
                poke_delta(rep, cur, head, head_bytes(std::int64_t(rep.raw().arena()->used_end) - 8, 2, 8)),
                "wire validation");
        rejects("a vector block that is not 8-aligned",
                poke_delta(rep, cur, head, head_bytes(std::int64_t(off(rep.plain_root().items[0].vals.data())) + 2, 2, 4)),
                "wire validation");
        std::vector<std::pair<std::uint32_t, std::uint32_t>> holes;
        rep.raw().for_each_free_block([&](xo::XBufferCore::WireHole h) { holes.emplace_back(h.offset, h.bytes); });
        need(!holes.empty(), "check path: no hole to move into");
        // (The free regions are registered after the live blocks: the free
        // block now overlaps one.)
        rejects("a vector block into a free block the directory keeps",
                poke_delta(rep, cur, head, head_bytes(holes[0].first, 1, holes[0].second / 2)),
                "invalid free blocks");
        {
            // A record brought back past the size is verified on its own:
            // first a bool of 2 in the slot past the size (a free byte then),
            // then the size that takes it in.
            const std::size_t items = off(&rep.plain_root().items);
            const std::uint32_t size = rep.plain_root().items.size() + 1u;
            const auto& slot = rep.plain_root().items.data()[size - 1];
            const std::size_t flag = off(&slot.flag);
            auto res = apply_entry(rep, poke_delta(rep, cur, flag, std::string(1, '\x02')), cur);
            need(bool(res) && cur.last_check() == C::none, "check path: a byte past the size was checked");
            std::string b(4, '\0');
            std::memcpy(&b[0], &size, 4);
            rejects("a record brought back with a bool of 2", poke_delta(rep, cur, items + 4, b), "invalid bool");
            res = apply_entry(rep, poke_delta(rep, cur, flag, std::string(1, '\x01')), cur);
            need(bool(res), "check path: the slot past the size was not restored");
            auto tc = cur;
            res = apply_entry(rep, poke_delta(rep, cur, items + 4, b), tc);
            // Accepted only if the whole verification accepts the result.
            if (res) {
                need(tc.last_check() == C::in_place, "check path: a record brought back was not checked in place");
                need(bool(typed_load(rep.save_verified())), "check path: a record brought back does not verify");
                cur = tc;
            }
        }
        const std::size_t title = off(&rep.plain_root().title);  // a heap string with a block of at least 48 bytes
        if (title % 64 + 4 <= 64) {
            std::string t(4, '\0');
            const auto tdelta = std::int32_t(std::int64_t(off(rep.plain_root().items[2].vals.data())) - std::int64_t(title));
            std::memcpy(&t[0], &tdelta, 4);
            rejects("a string block onto a vector's block", poke_delta(rep, cur, title, t), "wire validation");
        } else {
            std::string t(4, '\0');
            const std::uint32_t tcap = 0x10000;
            std::memcpy(&t[0], &tcap, 4);
            rejects("a string block past used_end", poke_delta(rep, cur, title + 8, t), "wire validation");
        }
    }
    {
        // A vector of records that moves or shrinks has all its elements
        // verified again and what its old elements owned freed.
        const std::size_t items = off(&rep.plain_root().items);
        const auto items_head = [&](std::int64_t data_at, std::uint32_t size, std::uint32_t capacity) {
            const auto delta = std::int32_t(data_at - std::int64_t(items));
            std::string b(12, '\0');
            std::memcpy(&b[0], &delta, 4);
            std::memcpy(&b[4], &size, 4);
            std::memcpy(&b[8], &capacity, 4);
            return b;
        };
        need(!rep.plain_root().title.empty() && rep.plain_root().title.size() > 10, "check path: no heap title");
        rejects("a vector of records moved onto a live block",
                poke_delta(rep, cur, items, items_head(std::int64_t(off(rep.plain_root().title.data())), 1, 1)),
                "wire validation");
        // Shrunk by hand, with no hole for what the last record owned:
        // accepted only if the whole verification accepts the result.
        const std::uint32_t size = rep.plain_root().items.size();
        need(size > 1, "check path: too few records");
        std::string b(4, '\0');
        const std::uint32_t smaller = size - 1u;
        std::memcpy(&b[0], &smaller, 4);
        const auto before = payload_of(rep);
        auto tc = cur;
        auto res = apply_entry(rep, poke_delta(rep, cur, items + 4, b), tc);
        if (res) {
            need(tc.last_check() == C::in_place, "check path: a shrunk vector of records was not checked in place");
            need(bool(typed_load(rep.save_verified())), "check path: a shrunk vector of records does not verify");
            cur = tc;
        } else {
            need(payload_of(rep) == before, "check path: rejecting a shrunk vector of records changed the replica");
        }
    }
    {
        // Free bytes take any value without a check.
        auto tc = cur;
        const auto d = poke_delta(rep, cur, off(&rep.plain_root().epoch), std::string("\x01\x02\x03\x04", 4));
        auto res = apply_entry(rep, d, tc);
        need(bool(res) && tc.last_check() == C::none, "check path: free bytes were not applied unchecked");
        need(bool(typed_load(rep.save_verified())), "check path: unchecked result does not verify");
    }
}

// Changes with their touch() marks: exactly the objects and containers
// changed (containers after the change, wherever their block is now).
void mutate_touched(Buffer& src, std::mt19937_64& rng) {
    auto& r = src.plain_root();
    for (int n = 1 + int(rng() % 4); n > 0; --n) {
        switch (rng() % 14) {
        case 0:
            // touch_set touches only the bytes that changed (a small step:
            // mostly the low bytes).
            if (rng() % 2) { r.epoch = rng(); src.touch(r.epoch); }
            else src.touch_set(r.epoch, r.epoch + rng() % 300);
            break;
        case 1:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                if (rng() % 2) { it.id = std::uint32_t(rng()); src.touch(it.id); }
                else src.touch_set(it.id, std::uint32_t(rng() % 4 == 0 ? rng() : it.id ^ (rng() % 256) << (8 * (rng() % 4))));
            }
            break;
        case 2:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                if (rng() % 2) { it.flag = !it.flag; src.touch(it.flag); }
                else src.touch_set(it.flag, rng() % 2 == 0);
            }
            break;
        case 3:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                if (!it.vals.empty()) {
                    auto& v = it.vals[rng() % it.vals.size()];
                    if (rng() % 2) { v = std::uint16_t(rng()); src.touch(v); }
                    else src.touch_set(v, std::uint16_t(v + rng() % 3));
                }
            }
            break;
        case 4:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                it.name = random_text(rng, 40);  // inline or heap, may move to a new block
                src.touch(it.name);
            }
            break;
        case 5: if (!r.attrs.empty()) { auto& v = r.attrs.begin()->second; v = rng(); src.touch(v); } break;
        case 6:
            if (rng() % 2) r.keys.insert(std::uint32_t(rng() % 1000));
            else if (!r.keys.empty()) r.keys.erase(*(r.keys.begin() + std::ptrdiff_t(rng() % r.keys.size())));
            src.touch(r.keys);
            break;
        case 7:
            if (!r.items.empty()) {
                auto& it = r.items[rng() % r.items.size()];
                for (int i = int(rng() % 9); i > 0; --i) it.vals.push_back(std::uint16_t(rng()));
                if (rng() % 3 == 0 && !it.vals.empty()) it.vals.pop_back();
                src.touch(it.vals);
            }
            break;
        case 8: r.title = random_text(rng, 40); src.touch(r.title); break;
        case 9:
            if (!r.items.empty()) {
                r.items.erase(r.items.begin() + std::ptrdiff_t(rng() % r.items.size()));
                src.touch(r.items);
            }
            break;
        case 10: {
            auto& it = r.items.emplace_back();
            it.id = std::uint32_t(rng());
            it.flag = rng() & 1;
            it.name = random_text(rng, 30);
            src.touch(r.items);  // with every item's name and values (the block may have moved)
        } break;
        case 11: r.tags.emplace_back(random_text(rng, 24), r.tags.get_stored_allocator()); src.touch(r.tags); break;
        case 12: r.attrs.insert_or_assign(std::string_view(random_text(rng, 16)), std::uint64_t(rng())); src.touch(r.attrs); break;
        case 13: {  // raw bytes of an object
            r.epoch ^= std::uint64_t(1) << (rng() % 64);
            src.touch(&r.epoch, sizeof r.epoch);
        } break;
        }
    }
}

// touched_only: when the sender touches what it changed, every delta is the
// one a whole comparison writes (same stream, same recorded state), and it
// compares less. A relay forwards what it applies (the blocks a delta wrote
// count as touches) and its deltas match a whole comparison too.
struct TouchTotals {
    std::size_t deltas = 0, relayed = 0, replaced = 0, second = 0;
    std::uint64_t compared_touched = 0, compared_whole = 0;
} touch_totals;

void touched_stream(std::uint64_t seed, int steps) {
    std::mt19937_64 rng(seed);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto src = Buffer::create(4096, cap);
    fill(src.plain_root(), rng);
    xo::XDeltaBaseline tb(seed * 2 + 1), wb(seed * 2 + 1);
    Buffer rep{xo::XUntypedBuffer(4096, cap)};
    xo::XDeltaCursor cur;
    xo::XDeltaBaseline rtb(seed * 4 + 3), rwb(seed * 4 + 3);
    Buffer down{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor down_cur;
    // A second touched_only receiver of src that gets a delta now and then
    // (the touch log is then shared: each baseline finds its own touches).
    xo::XDeltaBaseline tb2(seed * 8 + 5);
    Buffer rep2{xo::XUntypedBuffer(4096, cap)};
    xo::XDeltaCursor cur2;
    for (int step = 0; step < steps; ++step) {
        const std::string where = "touched seed " + std::to_string(seed) + " step " + std::to_string(step);
        const auto op = rng() % 16;
        bool replaced = false;
        if (op == 0) {
            src.reset();  // content replaced: the next touched delta compares everything
            fill(src.plain_root(), rng);
            replaced = true;
            ++touch_totals.replaced;
        } else if (op == 1) {
            mutate_valid(src.plain_root(), rng);
            src.touch(src.plain_root());  // everything
        } else if (op == 2) {
            tb.reset();  // the receiver asked for a key delta
            wb.reset();
        } else if (op != 3) {  // op 3: nothing changes
            mutate_touched(src, rng);
        }
        xo::XDeltaOptions whole;
        whole.digest = rng() % 2;
        xo::XDeltaOptions touched = whole;
        touched.touched_only = true;
        std::string dt = "stale", dw = "stale";
        const auto st = src.save_delta_into(dt, tb, touched);
        const auto sw = src.save_delta_into(dw, wb, whole);
        need(dt == dw && st.empty == sw.empty && st.key == sw.key && st.blocks == sw.blocks,
             where + ": a touched_only delta differs from the whole comparison");
        need(st.compared_bytes <= sw.compared_bytes, where + ": touched_only compared more");
        if (replaced || st.key) need(st.compared_bytes == sw.compared_bytes, where + ": replaced content not compared whole");
        touch_totals.compared_touched += st.compared_bytes;
        touch_totals.compared_whole += sw.compared_bytes;
        if (rng() % 3 == 0) {
            std::string d2 = "stale";
            if (!src.save_delta_into(d2, tb2, touched).empty) {
                auto r2 = apply_entry(rep2, d2, cur2);
                need(bool(r2), where + ": second receiver's delta rejected: " + (r2 ? std::string() : r2.error().message));
                same_state(src.plain_root(), src, rep2, where + " (second receiver)");
                ++touch_totals.second;
            }
        }
        if (st.empty) continue;
        ++touch_totals.deltas;
        auto r = apply_entry(rep, dt, cur);
        need(bool(r), where + ": delta rejected: " + (r ? std::string() : r.error().message));
        same_state(src.plain_root(), src, rep, where);
        // The relay forwards.
        std::string rt = "stale", rw = "stale";
        const auto rst = rep.save_delta_into(rt, rtb, touched);
        const auto rsw = rep.save_delta_into(rw, rwb, whole);
        need(rt == rw && rst.empty == rsw.empty, where + ": a relayed touched_only delta differs from the whole comparison");
        need(rst.compared_bytes <= rsw.compared_bytes, where + ": the relay compared more");
        if (rst.empty) continue;
        ++touch_totals.relayed;
        auto dr = apply_entry(down, rt, down_cur);
        need(bool(dr), where + ": relayed delta rejected: " + (dr ? std::string() : dr.error().message));
        same_state(src.plain_root(), src, down, where + " (downstream)");
    }
}

// XDeltaRecord::touches: no copy; each delta carries the bytes touched since
// the baseline's last one, and the replica holds the source after every
// delta. Mostly the baseline is the only one pairing with the source's touch
// log (its list holds the touches); sometimes a copy baseline pairs in
// between (the next touches delta sends whole touched blocks), the content
// is replaced (a key delta) or the receiver asks for one. A relay forwards
// what it applies with a touches baseline too.
struct TouchesTotals {
    std::size_t deltas = 0, keys = 0, relayed = 0, interleaved = 0;
    std::uint64_t bytes = 0, copy_bytes = 0;
} touches_totals;

void touches_stream(std::uint64_t seed, int steps) {
    std::mt19937_64 rng(seed);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto src = Buffer::create(4096, cap);
    fill(src.plain_root(), rng);
    xo::XDeltaBaseline xb(xo::XDeltaRecord::touches), cb(seed * 2 + 1);
    Buffer rep{xo::XUntypedBuffer(4096, cap)};
    xo::XDeltaCursor cur;
    Buffer crep{xo::XUntypedBuffer(4096, cap)};
    xo::XDeltaCursor ccur;
    xo::XDeltaBaseline rb(xo::XDeltaRecord::touches, seed * 4 + 3);
    Buffer down{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor down_cur;
    for (int step = 0; step < steps; ++step) {
        const std::string where = "touches seed " + std::to_string(seed) + " step " + std::to_string(step);
        const auto op = rng() % 16;
        if (op == 0) {
            src.reset();  // content replaced: a key delta
            fill(src.plain_root(), rng);
        } else if (op == 1) {
            mutate_valid(src.plain_root(), rng);
            src.touch(src.plain_root());  // everything (often more blocks than the list holds)
        } else if (op == 2) {
            xb.reset();  // the receiver asked for a key delta
        } else if (op != 3) {  // op 3: nothing changes
            mutate_touched(src, rng);
        }
        xo::XDeltaOptions options;
        options.digest = rng() % 2;
        options.whole_blocks = rng() % 8 == 0;
        std::string d = "stale";
        const auto st = src.save_delta_into(d, xb, options);
        need(xb.recorded_bytes() == 0 && xb.record() == xo::XDeltaRecord::touches, where + ": a touches baseline kept a copy");
        need(st.key || st.compared_bytes == 0, where + ": a touches delta compared bytes");
        if (st.empty) {
            need(d.empty() && payload_of(src) == payload_of(rep), where + ": empty touches delta although the payload changed");
        } else {
            ++touches_totals.deltas;
            touches_totals.keys += st.key;
            touches_totals.bytes += d.size();
            auto r = apply_entry(rep, d, cur);
            need(bool(r), where + ": touches delta rejected: " + (r ? std::string() : r.error().message));
            same_state(src.plain_root(), src, rep, where);
        }
        if (rng() % 6 == 0) {
            // A copy baseline pairs in between.
            ++touches_totals.interleaved;
            xo::XDeltaOptions touched;
            touched.touched_only = true;
            std::string dc = "stale";
            const auto sc = src.save_delta_into(dc, cb, touched);
            if (!sc.empty) {
                touches_totals.copy_bytes += dc.size();
                auto r = apply_entry(crep, dc, ccur);
                need(bool(r), where + ": copy delta rejected: " + (r ? std::string() : r.error().message));
                same_state(src.plain_root(), src, crep, where + " (copy)");
            }
        }
        // The relay forwards.
        std::string rd = "stale";
        const auto rst = rep.save_delta_into(rd, rb, options);
        if (rst.empty) {
            need(payload_of(rep) == payload_of(down) || down_cur.empty(), where + ": empty relayed delta although it changed");
            continue;
        }
        ++touches_totals.relayed;
        auto dr = apply_entry(down, rd, down_cur);
        need(bool(dr), where + ": relayed touches delta rejected: " + (dr ? std::string() : dr.error().message));
        same_state(src.plain_root(), src, down, where + " (downstream)");
    }
}

// Touches deltas: touched bytes go even unchanged, untouched changes do not;
// more touched runs than the list holds go as whole blocks; growth and
// shrinking; the copy is never kept and key_delta_into is not offered.
void touches_fixed_case() {
    std::mt19937_64 rng(23);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto src = Buffer::create(4096, cap);
    fill(src.plain_root(), rng);
    while (src.plain_root().items.size() < 2) src.plain_root().items.emplace_back().id = 1;
    xo::XDeltaBaseline xb(xo::XDeltaRecord::touches);
    Buffer rep{xo::XUntypedBuffer(4096, cap)};
    xo::XDeltaCursor cur;
    std::string d;
    auto st = src.save_delta_into(d, xb);
    need(st.key && xb.recorded_bytes() == 0 && !xb.empty(), "touches: first delta is not a key delta");
    need(bool(apply_entry(rep, d, cur)), "touches: key delta");
    // A touched scalar that did not change still goes (its 8 bytes).
    src.touch(src.plain_root().epoch);
    st = src.save_delta_into(d, xb);
    need(!st.empty && st.blocks == 1 && st.changed_bytes == sizeof(src.plain_root().epoch) && st.compared_bytes == 0,
         "touches: an unchanged touched scalar did not go as its bytes");
    need(bool(apply_entry(rep, d, cur)), "touches: scalar delta");
    same_state(src.plain_root(), src, rep, "touches: scalar");
    // Nothing touched: nothing sent.
    st = src.save_delta_into(d, xb);
    need(st.empty, "touches: an untouched buffer sent a delta");
    // touch_set: only the bytes that changed go; an equal value touches nothing.
    {
        auto& e = src.plain_root().epoch;
        const std::uint64_t low = (e & ~std::uint64_t(0xFF)) | ((e + 1) & 0xFF);
        need(src.touch_set(e, low), "touches: touch_set did not assign");
        need(!src.touch_set(e, low), "touches: touch_set assigned an equal value");
        st = src.save_delta_into(d, xb);
        need(!st.empty && st.blocks == 1 && st.changed_bytes == 1, "touches: touch_set of the low byte did not go as 1 byte");
        need(bool(apply_entry(rep, d, cur)), "touches: touch_set delta");
        same_state(src.plain_root(), src, rep, "touches: touch_set");
        st = src.save_delta_into(d, xb);
        need(st.empty, "touches: an equal touch_set sent a delta");
    }
    // An untouched change is not sent; the digest catches it.
    src.plain_root().epoch += 1;
    src.plain_root().items[0].id += 1;
    src.touch(src.plain_root().items[0].id);
    xo::XDeltaOptions digest;
    digest.digest = true;
    st = src.save_delta_into(d, xb, digest);
    need(!st.empty && st.changed_bytes == sizeof(src.plain_root().items[0].id), "touches: the touched id did not go alone");
    auto res = apply_entry(rep, d, cur);
    need(!res && res.code() == xo::XErrc::digest_mismatch, "touches: the digest did not catch an untouched change");
    xb.reset();
    need(bool(apply_entry(rep, src.save_delta(xb), cur)) && src.save_delta_into(d, xb).empty,
         "touches: resync key delta");
    same_state(src.plain_root(), src, rep, "touches: resync");
    // Growth: the bytes past the receiver's used size go where nonzero.
    auto& vals = src.plain_root().items[1].vals;
    for (int i = 0; i < 3000; ++i) vals.push_back(std::uint16_t(i + 1));
    src.touch(vals);
    st = src.save_delta_into(d, xb);
    need(!st.empty, "touches: no delta for growth");
    need(bool(apply_entry(rep, d, cur)), "touches: growth delta");
    same_state(src.plain_root(), src, rep, "touches: growth");
    // More touched runs than the list holds, a block or more apart (closer
    // ones are joined): the period's touched 64-byte blocks go whole,
    // adjacent ones as one run (one baseline keeps them past the list), and
    // the next period sends its own blocks only.
    const auto used = std::size_t(src.raw().arena()->used_end);
    need(used / 64 > xo::detail::DeltaTouchLog::run_capacity + 4, "touches: payload too small for the list");
    const auto base = static_cast<const char*>(src.raw().get_address());
    // The runs and bytes of whole blocks holding the given elements.
    const auto whole_runs = [&](std::size_t from, std::size_t step) {
        std::set<std::size_t> blocks;
        for (std::size_t i = from; i < vals.size(); i += step)
            blocks.insert(std::size_t(reinterpret_cast<const char*>(&vals[i]) - base) / 64);
        std::size_t runs = 0, last = SIZE_MAX;
        for (const std::size_t b : blocks) runs += b != last + 1, last = b;
        return std::pair<std::size_t, std::size_t>(runs, blocks.size() * 64);
    };
    for (std::size_t i = 0; i < vals.size(); i += 40) vals[i] = std::uint16_t(vals[i] + 1);
    for (std::size_t i = 0; i < vals.size(); i += 40) src.touch(vals[i]);
    vals[0] = std::uint16_t(vals[0] + 1);
    src.touch(vals[0]);  // a block touched twice in the overflowed period
    st = src.save_delta_into(d, xb);
    const auto first = whole_runs(0, 40);
    need((vals.size() + 39) / 40 > xo::detail::DeltaTouchLog::run_capacity && st.blocks == first.first &&
             st.changed_bytes == first.second,
         "touches: an overflowed list did not send the touched blocks");
    need(bool(apply_entry(rep, d, cur)), "touches: overflow delta");
    same_state(src.plain_root(), src, rep, "touches: overflow");
    // The next period overflows again: its own blocks, not the last period's.
    for (std::size_t i = 16; i < vals.size(); i += 64) vals[i] = std::uint16_t(vals[i] + 1);
    for (std::size_t i = 16; i < vals.size(); i += 64) src.touch(vals[i]);
    st = src.save_delta_into(d, xb);
    const auto second = whole_runs(16, 64);
    need(st.blocks == second.first && st.changed_bytes == second.second,
         "touches: a second overflowed period sent other blocks");
    need(bool(apply_entry(rep, d, cur)), "touches: second overflow delta");
    same_state(src.plain_root(), src, rep, "touches: second overflow");
    // Back within the list: only the touched bytes again.
    vals[5] = 7;
    src.touch(vals[5]);
    st = src.save_delta_into(d, xb);
    need(st.blocks == 1 && st.changed_bytes == sizeof(std::uint16_t), "touches: the list was not used again");
    need(bool(apply_entry(rep, d, cur)), "touches: delta after overflow");
    // More runs than the list holds, each less than a block past the one
    // touched before: the full list is joined (the first 25 runs become one,
    // with the bytes between) and the period stays listed: 1 + 15 runs.
    for (std::size_t i = 100; i < 100 + 4 * 40; i += 4) vals[i] = std::uint16_t(vals[i] + 1);
    for (std::size_t i = 100; i < 100 + 4 * 40; i += 4) src.touch(vals[i]);
    st = src.save_delta_into(d, xb);
    need(st.blocks == 16 && st.changed_bytes == 8 * 24 + 2 + 15 * 2, "touches: close runs were not joined");
    need(bool(apply_entry(rep, d, cur)), "touches: joined delta");
    same_state(src.plain_root(), src, rep, "touches: joined");
    // An item erased: its blocks become free (the allocator's writes are
    // touches: the free blocks' links and the directory go with it).
    src.plain_root().items.erase(src.plain_root().items.begin() + 1);
    src.touch(src.plain_root().items);
    st = src.save_delta_into(d, xb);
    need(!st.empty, "touches: erasing an item sent nothing");
    need(bool(apply_entry(rep, d, cur)), "touches: erase delta");
    same_state(src.plain_root(), src, rep, "touches: erase");
}

void touched_fixed_case() {
    std::mt19937_64 rng(17);
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto src = Buffer::create(4096, cap);
    fill(src.plain_root(), rng);
    while (src.plain_root().items.size() < 2) src.plain_root().items.emplace_back().id = 1;
    xo::XDeltaOptions touched;
    touched.touched_only = true;
    xo::XDeltaBaseline base;
    Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor cur;
    need(bool(apply_entry(rep, delta_of(src, base, touched), cur)), "touched: key delta");
    const std::size_t whole = payload_of(src).size() - xo::XDELTA_IMAGE_BEGIN;
    std::string d;
    // The first touched delta of a baseline compares everything (the key
    // delta paired it); a touched change then compares its block only.
    src.plain_root().epoch += 1;
    src.touch(src.plain_root().epoch);
    auto st = src.save_delta_into(d, base, touched);
    // Its block: 64 bytes, or the 32 a delta writes of block 0.
    const auto epoch_at = std::size_t(reinterpret_cast<const char*>(&src.plain_root().epoch) -
                                      static_cast<const char*>(src.raw().get_address()));
    const std::size_t epoch_block = epoch_at < 64 ? 64 - xo::XDELTA_IMAGE_BEGIN : 64;
    need(epoch_at % 64 + sizeof(src.plain_root().epoch) <= 64, "touched: the scalar crosses a block");
    need(!st.empty && st.compared_bytes == epoch_block, "touched: one touched scalar did not compare one block");
    need(bool(apply_entry(rep, d, cur)), "touched: scalar delta");
    same_state(src.plain_root(), src, rep, "touched: scalar");
    // Nothing touched: nothing compared, nothing sent.
    st = src.save_delta_into(d, base, touched);
    need(st.empty && st.compared_bytes == 0, "touched: an untouched buffer compared bytes");
    {
        // A copy of the baseline left behind while the original goes on:
        // the touches since it are not kept for it, so it compares everything.
        xo::XDeltaBaseline behind = base;
        Buffer rep_behind = rep.clone();
        xo::XDeltaCursor cur_behind = cur;
        for (int i = 0; i < 2; ++i) {
            src.plain_root().epoch += 1;
            src.touch(src.plain_root().epoch);
            need(bool(apply_entry(rep, src.save_delta(base, touched), cur)), "touched: delta ahead of a copy");
        }
        auto sb = src.save_delta_into(d, behind, touched);
        need(sb.compared_bytes == whole, "touched: a baseline left behind did not compare everything");
        need(bool(apply_entry(rep_behind, d, cur_behind)), "touched: delta of a baseline left behind");
        same_state(src.plain_root(), src, rep_behind, "touched: baseline left behind");
        // Its delta paired it: the log is now shared, and the original
        // still compares only what was touched since its own last delta.
        src.plain_root().epoch += 1;
        src.touch(src.plain_root().epoch);
        st = src.save_delta_into(d, base, touched);
        need(st.compared_bytes == epoch_block, "touched: the original compared more once the log was shared");
        need(bool(apply_entry(rep, d, cur)), "touched: delta after sharing");
        sb = src.save_delta_into(d, behind, touched);
        need(sb.compared_bytes == epoch_block, "touched: the second baseline compared more than its touches");
        need(bool(apply_entry(rep_behind, d, cur_behind)), "touched: second baseline's delta");
        same_state(src.plain_root(), src, rep_behind, "touched: second baseline");
    }
    // A change not touched is not sent; with a digest the receiver finds out.
    src.plain_root().epoch += 1;
    st = src.save_delta_into(d, base, touched);
    need(st.empty, "touched: an untouched change was sent");
    src.plain_root().items[0].id += 1;
    src.touch(src.plain_root().items[0].id);
    xo::XDeltaOptions digest = touched;
    digest.digest = true;
    st = src.save_delta_into(d, base, digest);
    need(!st.empty, "touched: no delta for a touched change");
    auto res = apply_entry(rep, d, cur);
    need(!res && res.code() == xo::XErrc::digest_mismatch, "touched: the digest did not catch an untouched change");
    base.reset();  // the receiver asks for a key delta
    need(bool(apply_entry(rep, delta_of(src, base, touched), cur)), "touched: resync key delta");
    same_state(src.plain_root(), src, rep, "touched: resync");
    // A touch outside the payload: everything is compared next time.
    std::uint64_t elsewhere = 0;
    src.touch(elsewhere);
    src.plain_root().epoch += 1;
    st = src.save_delta_into(d, base, touched);
    need(!st.empty && st.compared_bytes == whole, "touched: a foreign touch did not compare everything");
    need(bool(apply_entry(rep, d, cur)), "touched: delta after a foreign touch");
    same_state(src.plain_root(), src, rep, "touched: foreign touch");
    // Content replaced in place (reload): everything is compared.
    auto copy = src.save_verified();
    src.raw().reload_verified<fz::Root>(copy);
    src.plain_root().epoch += 1;
    src.touch(src.plain_root().epoch);
    st = src.save_delta_into(d, base, touched);
    need(!st.empty && st.compared_bytes == payload_of(src).size() - xo::XDELTA_IMAGE_BEGIN,
         "touched: a reloaded buffer did not compare everything");
    need(bool(apply_entry(rep, d, cur)), "touched: delta after reload");
    same_state(src.plain_root(), src, rep, "touched: reload");
    // A container that moves to a new block: touching it where it is now
    // suffices (the block it left is a hole, found by the hole tables).
    auto& vals = src.plain_root().items[1].vals;
    for (int i = 0; i < 40; ++i) vals.push_back(std::uint16_t(i));
    src.touch(vals);
    st = src.save_delta_into(d, base, touched);
    need(!st.empty && st.compared_bytes < payload_of(src).size() - xo::XDELTA_IMAGE_BEGIN,
         "touched: a moved container compared everything");
    need(bool(apply_entry(rep, d, cur)), "touched: moved container");
    same_state(src.plain_root(), src, rep, "touched: moved container");
}

// The bytes past the baseline's used size are compared even where the
// touches skip a whole group of untouched blocks: here a string head is
// touched and the block it now points to came with growth, untouched. The
// old used end moves through a group of 16 blocks as `count` grows.
void touched_growth_case() {
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    xo::XDeltaOptions touched;
    touched.touched_only = true;
    for (std::uint32_t count = 8; count < 80; ++count) {
        const std::string where = "touched growth, " + std::to_string(count) + " slots";
        auto src = xo::XBuffer<dz::View>::create(4096, cap);
        src.plain_root().slots.reserve(count);  // one block, no holes
        for (std::uint32_t i = 0; i < count; ++i) src.plain_root().slots.emplace_back().id = i + 1;
        need(holes_of(src).empty(), where + ": holes before the change");
        xo::XDeltaBaseline base;
        xo::XBuffer<dz::View> rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
        xo::XDeltaCursor cur;
        std::string d;
        (void)src.save_delta_into(d, base, touched);
        need(bool(rep.raw().try_apply_delta_verified<dz::View>(d, cur)), where + ": key delta");
        auto& name = src.plain_root().slots[0].name;
        name = "a name too long to stay inline";  // a new block at the end
        need(holes_of(src).empty(), where + ": holes after the change");
        src.touch(&name, sizeof(name));  // the head only
        const auto st = src.save_delta_into(d, base, touched);
        need(!st.empty, where + ": no delta");
        auto r = rep.raw().try_apply_delta_verified<dz::View>(d, cur);
        need(bool(r), where + ": delta rejected: " + (r ? std::string() : r.error().message));
        need(payload_of(src) == payload_of(rep), where + ": the grown bytes were not sent");
    }
}

// A container that moves into a hole below the receiver's used size: there
// the allocator records only its own writes (the free list's link word), and
// only touched blocks are compared, so the moved contents go because
// touch(container) marks the block where it is now (a touch of the head
// alone, as in touched_growth_case, covers only a block past the used size).
// Over the sizes of the new block (a hole taken whole or split), for a
// vector and a string: the touched_only delta is the whole comparison's, and
// the replicas of both baselines (a copy, touches) are the sender's.
void touched_hole_move_case() {
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    using Moves = xo::XBuffer<dz::Moves>;
    xo::XDeltaOptions touched;
    touched.touched_only = true;
    std::size_t into_hole = 0, cases = 0;
    for (std::uint32_t n = 9; n <= 72; ++n, ++cases) {
        const std::string where = "touched hole move, " + std::to_string(n) + " slots";
        auto src = Moves::create(16 * 1024, cap);
        src.plain_root().a.reserve(64);
        for (std::uint64_t i = 0; i < 64; ++i) src.plain_root().a.push_back(i + 1);
        src.plain_root().b.reserve(8);
        for (std::uint64_t i = 0; i < 8; ++i) src.plain_root().b.push_back(1000 + i);
        xo::XDeltaBaseline tb(n), wb(n), xb(xo::XDeltaRecord::touches);
        Moves rt{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))},
            rx{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
        xo::XDeltaCursor ct, cx;
        std::string dt, dw, dx;
        const auto send = [&](const char* step) {
            const std::string at = where + ", " + step;
            const auto st = src.save_delta_into(dt, tb, touched);
            const auto sw = src.save_delta_into(dw, wb);
            need(dt == dw && st.empty == sw.empty, at + ": the touched_only delta differs from the whole comparison");
            if (!st.empty) {
                auto r = apply_entry(rt, dt, ct);
                need(bool(r), at + ": touched_only delta rejected: " + (r ? std::string() : r.error().message));
            }
            const auto sx = src.save_delta_into(dx, xb);
            if (!sx.empty) {
                auto r = apply_entry(rx, dx, cx);
                need(bool(r), at + ": touches delta rejected: " + (r ? std::string() : r.error().message));
            }
            need(payload_of(rt) == payload_of(src), at + ": the touched_only replica differs");
            need(payload_of(rx) == payload_of(src), at + ": the touches replica differs");
        };
        const auto in_hole = [&](const void* p, std::uint32_t used) {
            return std::uint64_t(static_cast<const char*>(p) - static_cast<const char*>(src.raw().get_address())) < used;
        };
        send("key");
        // a outgrows its block: the old block (512 bytes) becomes a hole.
        src.plain_root().a.push_back(65);
        src.touch(src.plain_root().a);
        need(!holes_of(src).empty(), where + ": no hole after a moved");
        send("a moved");
        // b moves to a block of n slots, which the hole can hold.
        std::uint32_t used = src.raw().arena()->used_end;
        src.plain_root().b.reserve(n);
        src.plain_root().b.push_back(2000);
        into_hole += in_hole(src.plain_root().b.data(), used);
        src.touch(src.plain_root().b);
        send("b moved");
        // A heap string, then a longer one that moves (into a hole that fits).
        src.plain_root().note = std::string(std::size_t(n) * 4, 'x');
        src.touch(src.plain_root().note);
        send("note");
        used = src.raw().arena()->used_end;
        src.plain_root().note = std::string(std::size_t(n) * 8, 'y');
        into_hole += in_hole(src.plain_root().note.data(), used);
        src.touch(src.plain_root().note);
        send("note moved");
    }
    need(into_hole * 2 > cases, "touched hole move: the moved blocks were rarely holes (" + std::to_string(into_hole) + ")");
}

// The cursors of a thread share its apply scratch: several threads at once
// feed their replicas in turn, and a delta applied from a thread_local
// destructor that runs after the thread's scratch is destroyed uses the
// cursor's own. Without thread caches (XBUFFER_THREAD_CACHES 0: GCC on MinGW
// and Cygwin, emulated TLS) there is no thread scratch to outlive, and a
// thread_local's destructor can run on storage already freed, so the late
// delta is applied at the end of the thread instead.
struct AtThreadExit {
    std::function<void()> run;
    ~AtThreadExit() {
        if (run) run();
    }
};

struct LateApply {
    std::unique_ptr<xo::XBuffer<dz::View>> rep;
    xo::XDeltaCursor cur;
    std::string key, expect;
    bool applied = false;
};

void thread_scratch_case() {
    constexpr int threads = 4, replicas = 3, steps = 80;
    std::vector<LateApply> late(threads);
    std::vector<std::string> errors(threads);
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t)
        pool.emplace_back([&late, &errors, t] {
#if XBUFFER_THREAD_CACHES
            static thread_local AtThreadExit at_exit;  // before any delta: destroyed after the scratch
#endif
            const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
            std::mt19937_64 rng(20261104u + std::uint64_t(t));
            auto src = xo::XBuffer<dz::View>::create(4096, cap);
            src.plain_root().slots.reserve(64);
            std::vector<xo::XDeltaBaseline> bases(replicas);
            std::vector<xo::XDeltaCursor> curs(replicas);
            std::vector<std::unique_ptr<xo::XBuffer<dz::View>>> reps;
            for (int r = 0; r < replicas; ++r)
                reps.push_back(std::make_unique<xo::XBuffer<dz::View>>(xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))));
            std::string d;
            for (int step = 0; step < steps && errors[t].empty(); ++step) {
                auto& v = src.plain_root();
                v.tick = std::uint32_t(step + 1);
                if (v.slots.size() < 48 || rng() % 4 == 0) v.slots.emplace_back().id = std::uint32_t(rng());
                for (auto& u : v.slots) {
                    if (rng() % 3 == 0) u.hp -= 1;
                    if (rng() % 16 == 0) u.name = rng() % 2 ? "short" : "a name that does not fit inline";
                }
                for (int r = 0; r < replicas; ++r) {
                    (void)src.save_delta_into(d, bases[std::size_t(r)]);
                    if (d.empty()) continue;
                    auto res = reps[std::size_t(r)]->raw().try_apply_delta_verified<dz::View>(d, curs[std::size_t(r)]);
                    if (!res) {
                        errors[t] = "thread delta rejected: " + res.error().message;
                        break;
                    }
                    if (payload_of(*reps[std::size_t(r)]) != payload_of(src)) {
                        errors[t] = "thread replica differs";
                        break;
                    }
                }
            }
            LateApply& l = late[std::size_t(t)];
            xo::XDeltaBaseline fresh;
            (void)src.save_delta_into(l.key, fresh);
            l.expect = payload_of(src);
            l.rep = std::make_unique<xo::XBuffer<dz::View>>(xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit)));
#if XBUFFER_THREAD_CACHES
            at_exit.run = [&l] { l.applied = bool(l.rep->raw().try_apply_delta_verified<dz::View>(l.key, l.cur)); };
#else
            l.applied = bool(l.rep->raw().try_apply_delta_verified<dz::View>(l.key, l.cur));
#endif
        });
    for (auto& th : pool) th.join();
    for (int t = 0; t < threads; ++t) {
        need(errors[std::size_t(t)].empty(), errors[std::size_t(t)]);
        const LateApply& l = late[std::size_t(t)];
        need(l.applied && payload_of(*l.rep) == l.expect, "key delta applied at thread exit");
    }
}

void wrong_type_case() {
    const auto cap = xo::XUntypedBuffer::maximum_capacity(kLimit).with_growth(xo::XGrowPolicy::Automatic);
    auto view = xo::XBuffer<dz::View>::create(4096, cap);
    view.plain_root().tick = 1;
    xo::XDeltaBaseline vbase;
    std::string vkey;
    (void)view.save_delta_into(vkey, vbase);
    Buffer rep{xo::XUntypedBuffer(4096, xo::XUntypedBuffer::maximum_capacity(kLimit))};
    xo::XDeltaCursor cur;
    auto r = apply_entry(rep, vkey, cur);
    need(!r && r.code() == xo::XErrc::root_type_mismatch && cur.empty(), "key delta of another root type applied");
}
} // namespace

int main(int argc, char** argv) {
    const int streams = argc > 1 ? std::atoi(argv[1]) : 40;
    const int steps = argc > 2 ? std::atoi(argv[2]) : 60;
    block_mask_case();
    fixed_cases();
    diff_reference_case();
    block_section_case();
    check_path_case();
    wrong_type_case();
    view_sizes();
    touched_fixed_case();
    touched_growth_case();
    touched_hole_move_case();
    touches_fixed_case();
    thread_scratch_case();
    for (int s = 0; s < streams; ++s) random_stream(20261102u + std::uint64_t(s), steps);
    for (int s = 0; s < streams; ++s) touched_stream(20261103u + std::uint64_t(s), steps);
    need(touch_totals.compared_touched * 4 < touch_totals.compared_whole * 3 && touch_totals.relayed > 0 &&
             touch_totals.replaced > 0 && touch_totals.second > 0,
         "touched_only: compared too much, or a path was never taken");
    for (int s = 0; s < streams; ++s) touches_stream(20261104u + std::uint64_t(s), steps);
    need(touches_totals.deltas > touches_totals.keys && touches_totals.relayed > 0 && touches_totals.interleaved > 0,
         "touches: a path was never taken");
    need(totals.keys >= std::size_t(streams), "too few key deltas");
    need(totals.shrinks > 0 && totals.digests > 0 && totals.corrupt_rejected > 0 && totals.late_joins > 0,
         "a path was never taken");
    need(streams < 10 || (totals.checks[1] > 0 && totals.checks[2] > 0 && totals.checks[3] > 0),
         "a receiver check path was never taken");
    std::cout << "test_delta_sync: " << streams << " streams x " << steps << " steps, " << totals.deltas
              << " deltas (" << totals.keys << " key, " << totals.digests << " with digest), " << totals.empties
              << " empty, " << totals.shrinks << " shrinks, " << totals.late_joins << " late joins; receiver checks: "
              << totals.checks[1] << " none, " << totals.checks[2] << " in place, " << totals.checks[3]
              << " full; corrupted: " << totals.corrupt_rejected << " rejected, "
              << totals.corrupt_accepted << " accepted as valid payloads; delta bytes " << totals.delta_bytes
              << " vs full wires " << totals.full_bytes << "; touched_only: " << touch_totals.deltas << " deltas, "
              << touch_totals.relayed << " relayed, compared " << touch_totals.compared_touched << " of "
              << touch_totals.compared_whole << " bytes; touches: " << touches_totals.deltas << " deltas ("
              << touches_totals.keys << " key), " << touches_totals.relayed << " relayed, " << touches_totals.bytes
              << " bytes\n";
    return 0;
}

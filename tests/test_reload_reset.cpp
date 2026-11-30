// In-place reuse of one XUntypedBuffer: reload_verified<T>, begin_verified_reload<T>,
// reset<T> and save_verified_into<T>. (Accept/reject equivalence with
// load_verified over mutated wires is covered by test_v2_fuzz acceptors 5, 6.)
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "../xbuffer.hpp"
using namespace xbuffer;

struct ReloadRoot {
    std::uint64_t id{};
    XString name;
    XVector<std::uint32_t> values;
};
XBUFFER_RECORD_DERIVED(ReloadRoot, (), id, name, values)
XBUFFER_REGISTER_SCHEMA_NAME(ReloadRoot, "test.ReloadRoot")

struct OtherRoot { std::uint32_t x{}; };
XBUFFER_RECORD_DERIVED(OtherRoot, (), x)
XBUFFER_REGISTER_SCHEMA_NAME(OtherRoot, "test.ReloadOtherRoot")

namespace {
void need(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
constexpr std::size_t kMax = 1u << 22;
auto cap() { return XUntypedBuffer::maximum_capacity(kMax).with_growth(XGrowPolicy::Automatic); }
// Every save here is of the image: a reload must re-save byte for byte, which
// the automatic default does not promise for an image with large free runs.
constexpr XSaveOptions kImage{.emission = XWireEmission::free_runs};

std::string make_wire(std::uint64_t id, std::size_t n, std::size_t holes = 0) {
    auto b = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    auto& r = b.root<ReloadRoot>();
    r.id = id;
    r.name = "reload-" + std::to_string(id) + std::string(40, 'x');
    for (std::size_t i = 0; i < n; ++i) r.values.push_back(std::uint32_t(id * 1000 + i));
    for (std::size_t i = 0; i < holes; ++i) {
        const auto bytes = std::uint32_t(64 + 8 * i);
        auto* p = b.arena()->allocate_aligned(bytes, 8);
        std::memset(p, 0xab, bytes);
        b.arena()->deallocate(p, bytes);
    }
    return b.save_verified<ReloadRoot>(kImage);
}

bool payload_equal(const XUntypedBuffer& a, const XUntypedBuffer& b) {
    return a.get_size() == b.get_size() && std::memcmp(a.data(), b.data(), a.get_size()) == 0;
}

bool root_refused(XUntypedBuffer& b) {
    try { (void)b.root<ReloadRoot>(); } catch (const XException&) { return true; }
    return false;
}

void reload_reuses_owner() {
    const auto big = make_wire(1, 50000, 8), small = make_wire(2, 3, 2);
    auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    const auto* address = in.get_address();
    in.reload_verified<ReloadRoot>(big);
    need(in.get_address() == address, "reload changed the payload address");
    const auto committed = in.accessible_bytes();
    const auto epoch = in.epoch();
    in.reload_verified<ReloadRoot>(small);
    need(in.epoch() != epoch, "reload did not invalidate typed references");
    need(in.get_address() == address, "reload changed the payload address");
    need(in.accessible_bytes() == committed, "reload returned committed pages implicitly");
    auto fresh = XUntypedBuffer::load_verified<ReloadRoot>(small, cap());
    need(payload_equal(in, fresh), "small reload after big reload leaked old bytes");
    need(in.root<ReloadRoot>().values.size() == 3 && in.root<ReloadRoot>().id == 2, "reload content");
    need(in.save_verified<ReloadRoot>(kImage) == small, "reload re-save not byte stable");
    // Every newly exposed byte reads as zero, though the big content was there.
    const auto size = in.get_size();
    need(in.grow(1u << 20), "grow after reload");
    for (std::size_t i = size; i < in.get_size(); ++i) need(in.data()[i] == 0, "stale byte after growth");
    // Mutation after reload works like after load.
    in.root<ReloadRoot>().values.push_back(7);
    auto out = XUntypedBuffer::load_verified<ReloadRoot>(in.save_verified<ReloadRoot>(kImage), cap());
    need(out.root<ReloadRoot>().values.back() == 7, "mutate after reload");
    // Trimming is explicit (saves leave the logical length): shrink, then
    // return the pages beyond it.
    in.shrink_to_fit();
    (void)in.reclaim_tail_pages();
    need(in.accessible_bytes() < committed, "reclaim_tail_pages did not release pages");
}

void failed_reload_is_rootless_then_recovers() {
    const auto good = make_wire(3, 100, 3);
    auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    in.reload_verified<ReloadRoot>(good);
    auto bad = good;
    bad[bad.size() / 2] ^= 0x5a;            // payload corruption
    std::string trunc = good.substr(0, 40);  // shorter than the wire header
    auto wrong = XUntypedBuffer::create<OtherRoot>(4096).save_verified<OtherRoot>();
    for (const std::string* w : {&trunc, &wrong, &bad}) {
        bool threw = false, fresh_threw = false;
        try { in.reload_verified<ReloadRoot>(*w); } catch (const XException&) { threw = true; }
        try { (void)XUntypedBuffer::load_verified<ReloadRoot>(*w, cap()); } catch (const XException&) { fresh_threw = true; }
        need(threw == fresh_threw, "reload and load disagree on a malformed wire");
        if (!threw) continue;
        need(root_refused(in), "root<T>() allowed after a failed reload");
        need(!in.has_root<ReloadRoot>(), "has_root after a failed reload");
        bool save_refused = false;
        try { (void)in.save_verified<ReloadRoot>(kImage); } catch (const XException&) { save_refused = true; }
        need(save_refused, "save_verified allowed after a failed reload");
        in.reload_verified<ReloadRoot>(good);
        auto fresh = XUntypedBuffer::load_verified<ReloadRoot>(good, cap());
        need(payload_equal(in, fresh) && in.save_verified<ReloadRoot>(kImage) == good, "recovery reload");
    }
    // Over the buffer's maximum: rejected like load_verified with that maximum.
    auto tiny = XUntypedBuffer::create<ReloadRoot>(
        4096, XUntypedBuffer::maximum_capacity(8192).with_growth(XGrowPolicy::Automatic));
    const auto large = make_wire(4, 10000);
    bool too_big = false;
    try { tiny.reload_verified<ReloadRoot>(large); } catch (const XBadAlloc&) { too_big = true; }
    need(too_big, "reload above maximum_capacity not rejected with XBadAlloc");
    need(root_refused(tiny), "root<T>() allowed after an over-capacity reload");
    // A rootless buffer can also start over with reset<T>().
    tiny.reset<ReloadRoot>().id = 9;
    need(tiny.root<ReloadRoot>().id == 9, "reset after failed reload");
}

void reset_equals_create() {
    auto b = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    const auto* address = b.get_address();
    for (int round = 0; round < 3; ++round) {
        auto& r = b.reset<ReloadRoot>();
        need(b.get_address() == address, "reset changed the payload address");
        need(r.id == 0 && r.name.size() == 0 && r.values.size() == 0, "reset root not default");
        need(b.free_block_count() == 0, "reset kept free blocks");
        auto fresh = XUntypedBuffer::create<ReloadRoot>(4096, cap());
        need(b.save_verified<ReloadRoot>(kImage) == fresh.save_verified<ReloadRoot>(kImage), "reset wire differs from create");
        auto& again = b.reset<ReloadRoot>();
        again.id = std::uint64_t(round + 10);
        for (int i = 0; i < 2000; ++i) again.values.push_back(std::uint32_t(i));
        again.name = std::string(100, char('a' + round));
        const auto wire = b.save_verified<ReloadRoot>(kImage);
        auto in = XUntypedBuffer::load_verified<ReloadRoot>(wire, cap());
        need(in.root<ReloadRoot>().values.size() == 2000 && in.root<ReloadRoot>().id == std::uint64_t(round + 10),
             "reset buffer content");
    }
}

void save_into_is_an_independent_copy() {
    auto b = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    b.root<ReloadRoot>().values.push_back(1);
    std::string out(1u << 16, '?');
    const auto capacity = out.capacity();
    b.save_verified_into<ReloadRoot>(out);
    need(out == b.save_verified<ReloadRoot>(), "save_verified_into differs from save_verified");
    need(out.capacity() >= capacity, "save_verified_into dropped the caller's capacity");
    const auto copy = out;
    b.root<ReloadRoot>().values.push_back(2);
    need(out == copy, "save_verified_into output changed with the buffer");
    auto t = XBuffer<ReloadRoot>::create(4096, cap());
    t.plain_root().id = 5;
    t.save_verified_into(out);
    XBuffer<ReloadRoot> r = XBuffer<ReloadRoot>::create(4096, cap());
    r.raw().reload_verified<ReloadRoot>(out);
    need(r.plain_root().id == 5, "XBuffer reload_verified");
    need(r.reset().id().get() == 0, "XBuffer reset");
}

void reload_scratch_survives_release_and_swap() {
    const auto good = make_wire(3, 100, 3);
    const auto other = make_wire(4, 50, 2);
    auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    for (int i = 0; i < 3; ++i) in.reload_verified<ReloadRoot>(i % 2 ? other : good);
    auto fresh = XUntypedBuffer::load_verified<ReloadRoot>(other, cap());
    in.reload_verified<ReloadRoot>(other);
    need(payload_equal(in, fresh) && in.save_verified<ReloadRoot>(kImage) == other, "reload with reused scratch");
    in.release_reload_scratch();
    in.reload_verified<ReloadRoot>(good);
    need(in.save_verified<ReloadRoot>(kImage) == good, "reload after releasing scratch");
    auto peer = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    swap(in, peer);
    peer.reload_verified<ReloadRoot>(other);
    in.reload_verified<ReloadRoot>(good);
    need(peer.save_verified<ReloadRoot>(kImage) == other && in.save_verified<ReloadRoot>(kImage) == good, "reload after swap");
}
// root<T>() serves the root that make<T>() or a verified load admitted until
// the epoch advances. After every operation that changes typed access, the
// schema binding, the root or the payload address it must answer exactly as
// its checked path would.
void expect_root(XUntypedBuffer& b, std::uint64_t id, const char* what) {
    auto& r = b.root<ReloadRoot>();
    need(&r == &b.unsafe_root<ReloadRoot>() && r.id == id, what);
}

void root_follows_reloads() {
    const auto w2 = make_wire(2, 10), w3 = make_wire(3, 20, 2);
    auto a = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    a.root<ReloadRoot>().id = 1;
    expect_root(a, 1, "root after make");
    a.reload_verified<ReloadRoot>(w2);
    expect_root(a, 2, "root after reload");
    const std::string trunc = w3.substr(0, 40);
    const auto wrong = XUntypedBuffer::create<OtherRoot>(4096).save_verified<OtherRoot>();
    const auto short_used = [&] {  // used_bytes one granule short: rejected after the copy
        auto w = w3;
        std::uint32_t used;
        std::memcpy(&used, w.data() + 8, 4);
        used -= 8;
        std::memcpy(w.data() + 8, &used, 4);
        return w;
    }();
    for (const std::string* w : {&trunc, &wrong, &short_used}) {
        a.reload_verified<ReloadRoot>(w2);
        expect_root(a, 2, "root before a failed reload");
        bool threw = false;
        try { a.reload_verified<ReloadRoot>(*w); } catch (const XException&) { threw = true; }
        need(threw && root_refused(a), "root served after a failed reload");
    }
    a.reload_verified<ReloadRoot>(w3);
    expect_root(a, 3, "root after recovery reload");
    bool mismatch = false;
    try { (void)a.root<OtherRoot>(); } catch (const XException&) { mismatch = true; }
    need(mismatch, "root<U>() of another schema after a root<T>()");
    expect_root(a, 3, "root after another type was refused");

    // Move construction and both move assignments (to an empty and to a
    // rooted target); the moved-from owner is rootless.
    XUntypedBuffer b = std::move(a);
    expect_root(b, 3, "root after move construction");
    need(root_refused(a), "moved-from owner served a root");
    auto c = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    c.root<ReloadRoot>().id = 7;
    expect_root(c, 7, "root of the move target");
    c = std::move(b);
    expect_root(c, 3, "root after move assignment over a rooted owner");
    need(root_refused(b), "moved-from owner served a root after move assignment");
    a = std::move(c);
    expect_root(a, 3, "root after move assignment into a moved-from owner");

    auto d = XUntypedBuffer::load_verified<ReloadRoot>(w2, cap());
    expect_root(d, 2, "root after load_verified");
    swap(a, d);
    expect_root(a, 2, "root after swap (a)");
    expect_root(d, 3, "root after swap (d)");

    d.reset<ReloadRoot>().id = 11;
    expect_root(d, 11, "root after reset");
    a.clone_into(d);
    expect_root(d, 2, "root after clone_into");
    auto e = a.clone();
    expect_root(e, 2, "root after clone");
    auto raw = XUntypedBuffer::load_unverified(std::as_bytes(std::span(a.data(), a.get_size())));
    need(root_refused(raw), "root served for an unverified payload");

    // A movable slot that outgrows its owner moves: new address, new epoch.
    auto s = XUntypedBuffer::create<ReloadRoot>(1u << 16, XUntypedBuffer::maximum_capacity(kMax).with_growth(XGrowPolicy::Explicit));
    need(s.storage_kind() == XStorageKind::MovableSlot, "fixture is not a movable slot");
    s.root<ReloadRoot>().id = 5;
    const auto* before = &s.root<ReloadRoot>();
    const auto epoch = s.epoch();
    need(s.grow(1u << 20), "movable slot did not grow");
    need(s.epoch() != epoch && &s.unsafe_root<ReloadRoot>() != before, "slot storage did not move");
    expect_root(s, 5, "root after the storage moved");

    // Owners moved by a growing std::vector: the move clears the cache, the
    // first root<T>() after it runs the checks and fills it again, and the
    // calls it then serves must give the same root, until the next epoch
    // change (another move, a reset) clears it again.
    std::vector<XUntypedBuffer> v;
    for (std::uint64_t i = 0; i < 9; ++i) {
        v.push_back(XUntypedBuffer::create<ReloadRoot>(4096, cap()));
        v.back().root<ReloadRoot>().id = 100 + i;
    }
    for (int round = 0; round < 3; ++round)
        for (std::uint64_t i = 0; i < 9; ++i) expect_root(v[i], 100 + i, "root after the vector moved the owner");
    v.insert(v.begin(), XUntypedBuffer::create<ReloadRoot>(4096, cap()));
    for (int round = 0; round < 2; ++round) {
        expect_root(v[0], 0, "root of an owner inserted in front");
        for (std::uint64_t i = 1; i < 10; ++i) expect_root(v[i], 99 + i, "root after the owner moved again");
    }
    v[1].reset<ReloadRoot>().id = 50;
    expect_root(v[1], 50, "root after reset of a refilled owner");
    std::swap(v[1], v[2]);
    expect_root(v[1], 101, "root after swap of refilled owners (1)");
    expect_root(v[2], 50, "root after swap of refilled owners (2)");
    bool other = false;
    try { (void)v[3].root<OtherRoot>(); } catch (const XException&) { other = true; }
    need(other, "root<U>() of another schema after a refilled root<T>()");
    expect_root(v[3], 102, "root after another type was refused (refilled owner)");
}

// The small dense path (payload <= 32 KiB, no extent table) is a shortcut of
// the general reload: with it off, every outcome, first error and resulting
// state must be the same, for every kind of target storage.
struct SmallReloadOutcome {
    std::string error;
    std::string payload, save;
    std::size_t free_count = 0, free_bytes = 0;
};
SmallReloadOutcome small_reload(XUntypedBuffer& in, const std::string& w, bool fast) {
    detail::small_reload_fast_path = fast;
    SmallReloadOutcome o;
    const auto epoch = in.epoch();
    try {
        in.reload_verified<ReloadRoot>(w);
        need(in.epoch() != epoch, "reload did not advance the epoch");
        o.payload.assign(reinterpret_cast<const char*>(in.data()), in.get_size());
        o.save = in.save_verified<ReloadRoot>(kImage);
        o.free_count = in.free_block_count();
        o.free_bytes = in.free_block_bytes();
    } catch (const XBadAlloc& e) {
        o.error = std::string("XBadAlloc: ") + e.what();
    } catch (const XException& e) {
        o.error = e.what();
    }
    detail::small_reload_fast_path = true;
    if (!o.error.empty()) need(root_refused(in), "root<T>() allowed after a failed small reload");
    return o;
}
bool same(const SmallReloadOutcome& a, const SmallReloadOutcome& b) {
    return a.error == b.error && a.payload == b.payload && a.save == b.save &&
           a.free_count == b.free_count && a.free_bytes == b.free_bytes;
}

void small_reload_matches_general_path() {
    using Make = XUntypedBuffer (*)();
    const Make targets[] = {
        [] { return XUntypedBuffer::create<ReloadRoot>(4096, cap()); },                      // VM
        [] { return XUntypedBuffer(); },                                                     // no storage yet
        [] { return XUntypedBuffer::create<ReloadRoot>(256, XUntypedBuffer::maximum_capacity(1u << 16)); }, // movable slot
        [] { return XUntypedBuffer::create<ReloadRoot>(4096, XUntypedBuffer::maximum_capacity(8192)); },    // pinned slot
        [] { return XUntypedBuffer::create<ReloadRoot>(512, XUntypedBuffer::maximum_capacity(1024)); },     // maximum below some wires
    };
    const std::string wires[] = {make_wire(5, 3), make_wire(6, 3, 2), make_wire(7, 400, 1), make_wire(8, 2000),
                                 make_wire(9, 9000)};
    std::size_t fast_eligible = 0;
    for (const auto& w : wires) {
        std::uint32_t used = 0;
        std::memcpy(&used, w.data() + offsetof(XWireHeader, used_bytes), sizeof(used));
        fast_eligible += used <= 32768;
        // Every target kind, fresh and after a larger and a smaller content.
        for (const auto make : targets) {
            auto on = make(), off = make();
            for (const auto* prior : {&w, &wires[3], &wires[0], &w}) {
                const auto a = small_reload(on, *prior, true), b = small_reload(off, *prior, false);
                need(same(a, b), "small reload differs from the general path");
                if (a.error.empty()) {
                    auto fresh = XUntypedBuffer::load_verified<ReloadRoot>(*prior, cap());
                    need(a.save == fresh.save_verified<ReloadRoot>(kImage), "small reload re-save differs from load");
                }
            }
        }
        // Every header byte changed, and every truncation and extension: the
        // same outcome and first error with the fast path on and off.
        auto on = XUntypedBuffer::create<ReloadRoot>(4096, cap()), off = XUntypedBuffer::create<ReloadRoot>(4096, cap());
        for (std::size_t i = 0; i < sizeof(XWireHeader); ++i)
            for (const unsigned char x : {0x01, 0x80, 0xff}) {
                auto m = w;
                m[i] = char(m[i] ^ x);
                need(same(small_reload(on, m, true), small_reload(off, m, false)), "mutated header outcome differs");
            }
        // Each size field at its bounds: header_bytes, used_bytes, extent_count,
        // free_dir, free_bytes.
        for (const std::size_t field : {4u, 24u, 28u, 32u, 36u})
            for (const std::uint32_t v : {0u, 8u, 40u, 47u, 48u, used - 8u, used, used + 8u, 32768u, 32776u, ~0u}) {
                auto m = w;
                std::memcpy(m.data() + field, &v, sizeof(v));
                need(same(small_reload(on, m, true), small_reload(off, m, false)), "header field outcome differs");
            }
        // A used_bytes off the word grid, with the wire extended to match.
        for (const std::uint32_t d : {1u, 4u, 7u}) {
            auto m = w + std::string(d, '\0');
            const std::uint32_t v = used + d;
            std::memcpy(m.data() + offsetof(XWireHeader, used_bytes), &v, sizeof(v));
            need(same(small_reload(on, m, true), small_reload(off, m, false)), "unaligned used outcome differs");
        }
        for (const std::size_t cut : {std::size_t(0), sizeof(XWireHeader) - 1, sizeof(XWireHeader), w.size() - 8, w.size() - 1})
            need(same(small_reload(on, w.substr(0, cut), true), small_reload(off, w.substr(0, cut), false)),
                 "truncated wire outcome differs");
        for (const std::size_t extra : {1, 8, 16})
            need(same(small_reload(on, w + std::string(extra, '\0'), true), small_reload(off, w + std::string(extra, '\0'), false)),
                 "extended wire outcome differs");
    }
    need(fast_eligible >= 3 && fast_eligible < std::size(wires), "need small wires and one above the limit");
    // An injected preparation failure on the in-place copy: XBadAlloc, rootless.
    for (const bool fast : {true, false}) {
        auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
        detail::fail_next_vm_operation(detail::VmOperation::Prepare);
        const auto o = small_reload(in, wires[0], fast);
        detail::clear_vm_failures();
        need(o.error.rfind("XBadAlloc", 0) == 0, "injected copy failure not reported as XBadAlloc");
        need(small_reload(in, wires[0], fast).error.empty(), "reload after an injected failure");
    }
}

// Transport stand-in: the header into the image's first bytes, the extent
// table, then each extent at its image offset (or the rest of a dense image);
// `image_limit` stops the image bytes early.
template <class Token>
void deliver(Token& t, const std::string& w, std::size_t image_limit = SIZE_MAX) {
    std::size_t at = 0;
    auto take = [&](std::byte* to, std::size_t n) { std::memcpy(to, w.data() + at, n); at += n; };
    const auto image = t.image_bytes();
    take(image.data(), sizeof(XWireHeader));
    const auto table = t.extent_bytes();
    if (!table.empty()) take(table.data(), table.size());
    if (table.empty()) {
        take(image.data() + sizeof(XWireHeader), std::min(image_limit, image.size()) - sizeof(XWireHeader));
    } else {
        for (std::size_t i = 0; i < table.size() / 8; ++i) {
            std::uint32_t e[2];
            std::memcpy(e, table.data() + i * 8, 8);
            take(image.data() + e[0], e[1]);
        }
    }
    if (image_limit == SIZE_MAX) need(at == w.size(), "test transport framing");
}

XWireHeader header_of(const std::string& w) {
    XWireHeader h{};
    std::memcpy(&h, w.data(), sizeof(h));
    return h;
}

void direct_reload(XUntypedBuffer& in, const std::string& w) {
    const auto h = header_of(w);
    auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.extent_count);
    deliver(t, w);
    t.complete(t.image_bytes().size(), t.extent_bytes().size());
    t.finish();
}

// A wire with one large hole: emitted sparse (free-run emission skips it).
std::string gap_wire(std::uint64_t id) {
    auto b = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    auto& r = b.root<ReloadRoot>();
    r.id = id;
    auto* p = b.arena()->allocate_aligned(1u << 16, 8);
    std::memset(p, 0xcd, 1u << 16);
    for (std::uint32_t i = 0; i < 200; ++i) r.values.push_back(i);
    b.arena()->deallocate(p, 1u << 16);
    return b.save_verified<ReloadRoot>(kImage);
}

void direct_reload_equals_reload() {
    const auto big = make_wire(1, 50000, 8), small = make_wire(2, 3, 2), gaps = gap_wire(6);
    auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    const auto* address = in.get_address();
    for (const std::string* w : {&small, &big, &small, &big, &gaps, &small, &gaps}) {
        const auto epoch = in.epoch();
        direct_reload(in, *w);
        need(in.epoch() != epoch, "direct reload did not invalidate typed references");
        need(in.get_address() == address, "direct reload changed the payload address");
        auto fresh = XUntypedBuffer::load_verified<ReloadRoot>(*w, cap());
        need(payload_equal(in, fresh), "direct reload payload differs from load_verified (stale bytes?)");
        need(in.free_block_count() == fresh.free_block_count(), "direct reload free table");
        need(in.save_verified<ReloadRoot>(kImage) == *w, "direct reload re-save not byte stable");
    }
    // Sparse gaps were dirty from the big content and still read as zero.
    need(header_of(gaps).extent_count != 0, "gap wire has no gap");
    const auto size = in.get_size();
    need(in.grow(1u << 20), "grow after direct reload");
    for (std::size_t i = size; i < in.get_size(); ++i) need(in.data()[i] == 0, "stale byte after growth");
    in.root<ReloadRoot>().values.push_back(7);
    auto out = XUntypedBuffer::load_verified<ReloadRoot>(in.save_verified<ReloadRoot>(kImage), cap());
    need(out.root<ReloadRoot>().values.back() == 7, "mutate after direct reload");
    XBuffer<ReloadRoot> typed = XBuffer<ReloadRoot>::create(4096, cap());
    direct_reload(typed.raw(), small);
    need(typed.plain_root().id == 2, "XBuffer direct reload");
}

// N2 on the direct path (#70 with #50): after a direct reload every logical
// byte at or past used_end reads zero, so growth exposes only zero bytes and
// the reset that follows, which clears just [header, used_end), still equals
// a fresh buffer. A verified direct reload exposes exactly used_end bytes, so
// this holds today even without the zeroing in check_reinit_payload; it
// fails if either path starts to leave bytes past used_end.
void direct_reload_keeps_n2() {
    const auto big = make_wire(3, 40000, 6), small = make_wire(4, 5, 3);
    auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    for (int round = 0; round < 3; ++round) {
        direct_reload(in, big);
        direct_reload(in, small);
        const auto used = static_cast<std::size_t>(in.arena()->used_end);
        for (std::size_t i = used; i < in.get_size(); ++i)
            need(in.data()[i] == 0, "direct reload left bytes past used_end");
        need(in.grow(1u << 18), "grow after direct reload");
        for (std::size_t i = used; i < in.get_size(); ++i)
            need(in.data()[i] == 0, "growth after direct reload exposed stale bytes");
        (void)in.reset<ReloadRoot>();
#if XBUFFER_SCRUB_RESET
        for (std::size_t i = static_cast<std::size_t>(in.arena()->used_end); i < in.get_size(); ++i)
            need(in.data()[i] == 0, "reset after direct reload left stale bytes");
#endif
        auto fresh = XUntypedBuffer::create<ReloadRoot>(4096, cap());
        need(in.save_verified<ReloadRoot>(kImage) == fresh.save_verified<ReloadRoot>(kImage),
             "reset after direct reload differs from create");
    }
}

void direct_reload_rejects_interrupted_input() {
    const auto good = make_wire(3, 100, 3);
    const auto h = header_of(good);
    auto in = XUntypedBuffer::create<ReloadRoot>(4096, cap());
    auto rejects = [&](auto&& attempt, const char* what) {
        bool threw = false;
        try { attempt(); } catch (const XException&) { threw = true; }
        need(threw, what);
        need(root_refused(in) && !in.has_root<ReloadRoot>(), "root after a rejected direct reload");
        direct_reload(in, good);
        need(in.save_verified<ReloadRoot>(kImage) == good, "direct reload after a reject");
    };
    // Dropped half-way: the token's destructor leaves the buffer rootless.
    rejects([&] {
        { auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.extent_count);
          deliver(t, good, h.used_bytes / 2); }
        (void)in.root<ReloadRoot>();
    }, "dropped direct reload left a root");
    // Received counts disagree with the declared sections.
    for (int k = 0; k < 2; ++k)
        rejects([&] {
            auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.extent_count);
            deliver(t, good);
            std::size_t n[2] = {t.image_bytes().size(), t.extent_bytes().size()};
            n[k] = n[k] ? n[k] - 1 : 8;
            t.complete(n[0], n[1]);
            t.finish();
        }, "short count accepted");
    rejects([&] {
        auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.extent_count);
        deliver(t, good);
        t.finish(); // no complete()
    }, "finish without complete accepted");
    // Declared lengths other than the header's.
    rejects([&] {
        auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.extent_count + 1);
        std::memcpy(t.image_bytes().data(), good.data(), good.size()); // the dense image
        t.complete(t.image_bytes().size(), t.extent_bytes().size());
        t.finish();
    }, "extent_count mismatch accepted");
    rejects([&] {
        auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes + 8, h.extent_count);
        deliver(t, good, h.used_bytes);
        t.complete(t.image_bytes().size(), t.extent_bytes().size());
        t.finish();
    }, "used_bytes mismatch accepted");
    rejects([&] { (void)in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.used_bytes); },
            "impossible extent count accepted");
    // One token at a time; a consumed token cannot finish again.
    {
        auto t = in.begin_verified_reload<ReloadRoot>(h.used_bytes, h.extent_count);
        bool second = false;
        try { (void)in.begin_verified_reload<ReloadRoot>(h.used_bytes); } catch (const XException&) { second = true; }
        need(second, "second open direct reload allowed");
        deliver(t, good);
        in.release_reload_scratch(); // keeps the open token's tables
        t.complete(t.image_bytes().size(), t.extent_bytes().size());
        t.finish();
        need(!t, "token still open after finish");
        bool again = false;
        try { t.finish(); } catch (const XException&) { again = true; }
        need(again && in.save_verified<ReloadRoot>(kImage) == good, "finish on a consumed token");
    }
    // Over the buffer's maximum: XBadAlloc at begin, like reload_verified.
    auto tiny = XUntypedBuffer::create<ReloadRoot>(
        4096, XUntypedBuffer::maximum_capacity(8192).with_growth(XGrowPolicy::Automatic));
    bool too_big = false;
    try { (void)tiny.begin_verified_reload<ReloadRoot>(1u << 16); } catch (const XBadAlloc&) { too_big = true; }
    need(too_big && root_refused(tiny), "direct reload above maximum_capacity not rejected with XBadAlloc");
}
} // namespace

int main() {
    try {
        reload_reuses_owner();
        failed_reload_is_rootless_then_recovers();
        reset_equals_create();
        save_into_is_an_independent_copy();
        reload_scratch_survives_release_and_swap();
        root_follows_reloads();
        small_reload_matches_general_path();
        direct_reload_equals_reload();
        direct_reload_rejects_interrupted_input();
        direct_reload_keeps_n2();
        std::cout << "test_reload_reset passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "test_reload_reset failed: " << e.what() << '\n';
        return 1;
    }
}

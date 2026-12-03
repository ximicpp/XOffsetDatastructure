// XS 2.0, the shared delta message format (docs/SHARED_DELTA.md section 2):
// the bytes of a key message and of the delta after it are pinned here, for
// the sender (XSyncWriter, XRecordBody, the shared op encoders) and for the
// receiver (XReceiver::apply_sync with XCheck::full and XCheck::admit). A
// change to any of these bytes is a new format, with its own format byte.
//
// Built with XBUFFER_FORCE_FULL_CHECK=0 so admit is the real admit path. No
// exception of its own: also built as test_shared_delta_format_noexc.
#define XBUFFER_FORCE_FULL_CHECK 0
#include "../xbuffer_receiver.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <tuple>

namespace xo = xbuffer;
namespace xs = xbuffer::xsync;

namespace sdf {
struct FixedChange {
    std::uint32_t id, flags, owner;
    std::uint64_t first, second, third;
};
struct Head { std::int64_t tick{}; std::uint32_t seq{}; };
struct Item {
    std::uint32_t hp{};
    bool on{};
    std::int16_t pos{};
    xo::XString name;
    xo::XVector<std::uint16_t> marks;
};
struct View { Head head; xo::XVector<Item> items; };
} // namespace sdf
XBUFFER_RECORD(sdf::FixedChange, id, flags, owner, first, second, third)
XBUFFER_RECORD(sdf::Head, tick, seq)
XBUFFER_RECORD(sdf::Item, hp, on, pos, name, marks)
XBUFFER_RECORD(sdf::View, head, items)
XBUFFER_REGISTER_SCHEMA_NAME(sdf::View, "test.shared_delta_format.view")

namespace {
[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "test_shared_delta_format: %s\n", what);
    std::exit(1);
}

std::string hex(std::string_view s) {
    std::string out;
    char b[4];
    for (unsigned char c : s) { std::snprintf(b, sizeof b, "%02x ", c); out += b; }
    return out;
}

void same_bytes(std::string_view got, std::string_view want, const char* what) {
    if (got == want) return;
    std::fprintf(stderr, "test_shared_delta_format: %s\n  got  %s\n  want %s\n", what, hex(got).c_str(), hex(want).c_str());
    std::exit(1);
}

// The XS mask precedes just the selected field bytes, in declaration order.
void check_fixed_change_masks() {
    using Body = xs::XRecordBody<sdf::FixedChange>;
    const sdf::FixedChange value{1, 2, 3, 4, 5, 6};
    const auto bytes_of = [](const auto& field) {
        return std::string_view(reinterpret_cast<const char*>(&field), sizeof(field));
    };
    const std::array fields{bytes_of(value.id), bytes_of(value.flags), bytes_of(value.owner),
                            bytes_of(value.first), bytes_of(value.second), bytes_of(value.third)};
    for (unsigned mask = 1; mask < (1u << fields.size()); ++mask) {
        std::string expected(1, static_cast<char>(mask));
        for (std::size_t i = 0; i < fields.size(); ++i)
            if (mask & (1u << i)) expected.append(fields[i]);
        std::array<char, 1 + sizeof(value)> encoded{};
        const auto* end = Body::put_change(encoded.data(), value, mask);
        same_bytes({encoded.data(), static_cast<std::size_t>(end - encoded.data())}, expected, "fixed change");
        if (Body::check_change(encoded.data(), end) != end) fail("fixed change length");
        sdf::FixedChange result{};
        if (Body::apply_change(encoded.data(), result) != end || Body::changed(result, {}) != mask)
            fail("fixed change fields");
        // Cut anywhere before its end, the body does not check.
        for (const char* cut = encoded.data(); cut != end; ++cut)
            if (Body::check_change(encoded.data(), cut) != nullptr) fail("truncated fixed change checked");
    }
    // The record takes the field-mask table: six members, no bool, only 4-
    // and 8-byte members, at least two of each.
    using M = Body::members;
    static_assert(M::N == 6 && M::plain_bool_mask == 0 &&
                  (M::template plain_size_mask<4> | M::template plain_size_mask<8>) == M::all &&
                  std::popcount(M::template plain_size_mask<4>) >= 2 &&
                  std::popcount(M::template plain_size_mask<8>) >= 2);
    // An empty mask: the mask byte alone, nothing changes.
    {
        const char empty[1] = {0};
        if (Body::check_change(empty, empty + 1) != empty + 1) fail("empty mask did not check");
        sdf::FixedChange result = value;
        if (Body::apply_change(empty, result) != empty + 1 || Body::changed(result, value) != 0)
            fail("empty mask changed fields");
    }
    // Mask bits past the six members do not check, with or without field bytes.
    for (const unsigned mask : {0x40u, 0x80u, 0xC0u, 0x41u, 0xFFu}) {
        std::string body(1, static_cast<char>(mask));
        body.append(sizeof(value), '\0');
        for (std::size_t n = 1; n <= body.size(); ++n)
            if (Body::check_change(body.data(), body.data() + n) != nullptr) fail("mask bit past the members checked");
    }
}

// The client: items keyed by id in slots of its own view.
struct Target {
    using tables = std::tuple<sdf::Head, sdf::Item>;
    template <unsigned K> static constexpr bool keyed = K == 1;
    xo::XUntypedBuffer* buf;
    std::map<std::uint32_t, std::int64_t> idx;
    sdf::View& view() { return buf->root<sdf::View>(); }
    template <unsigned K> std::int64_t find(std::uint32_t id) {
        if constexpr (K == 0) return id == 0 ? 0 : -1;
        else {
            const auto it = idx.find(id);
            return it == idx.end() ? -1 : it->second;
        }
    }
    template <unsigned K> auto& record(std::int64_t h) {
        if constexpr (K == 0) return view().head;
        else return view().items[std::size_t(h)];
    }
    template <unsigned K> std::int64_t enter(std::uint32_t id) {
        const auto s = std::int64_t(view().items.size());
        view().items.resize(view().items.size() + 1);
        idx.emplace(id, s);
        return s;
    }
    template <unsigned K> void leave(std::uint32_t id, std::int64_t) { idx.erase(id); }
};

xo::XUntypedBuffer make() {
    return xo::XUntypedBuffer::create<sdf::View>(4096, xo::XUntypedBuffer::maximum_capacity(std::size_t(1) << 20).with_growth(xo::XGrowPolicy::Automatic));
}

void set(sdf::Item& it, std::uint32_t hp, bool on, std::int16_t pos, std::string_view name, std::initializer_list<std::uint16_t> marks) {
    it.hp = hp;
    it.on = on;
    it.pos = pos;
    it.name = name;
    it.marks.resize(marks.size());
    std::size_t i = 0;
    for (auto m : marks) it.marks[i++] = m;
}

bool holds(Target& t, std::uint32_t id, std::uint32_t hp, bool on, std::int16_t pos, std::string_view name,
           std::initializer_list<std::uint16_t> marks) {
    const std::int64_t h = t.find<1>(id);
    if (h < 0) return false;
    const sdf::Item& it = t.view().items[std::size_t(h)];
    if (it.hp != hp || it.on != on || it.pos != pos || it.name.view() != name || it.marks.size() != marks.size()) return false;
    std::size_t i = 0;
    for (auto m : marks) if (it.marks[i++] != m) return false;
    return true;
}

// XS 2.0: 'X' 'S' 02 flags u32 version [u64 stream if KEY], the root
// record (table 0, sdf::Head: its 12 plain bytes), then sections: u32
// (count << 8 | table << 2 | kind) and count ops, each u32 id and a body.
// Key: stream 0x0102030405060708, version 1, root {tick 5, seq 1}; one
// enter section of items: 7 {hp 100, on, pos -2, "ab", [1, 2]} and 300
// {hp 1}.
constexpr unsigned char kKey[] = {
    'X', 'S', 0x02, 0x01, 0x01, 0x00, 0x00, 0x00, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
    // root: tick (8 bytes), seq (4)
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    // section: 2 ops, table 1, enter
    0x04, 0x02, 0x00, 0x00,
    // id 7; whole body: hp, on, pos (plain bytes, padding skipped), container
    // mask 03, name u32 2 "ab", marks u32 2 [1, 2]
    0x07, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x01, 0xfe, 0xff, 0x03,
    0x02, 0x00, 0x00, 0x00, 'a', 'b', 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00,
    // id 300; hp 1, on 0, pos 0, no container
    0x2c, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
// Delta: version 2, root {tick 6, seq 2}; item 300 leaves; item 7 changes
// (hp 90, name "abc"); item 9 enters {hp 3, pos 4}.
constexpr unsigned char kDelta[] = {
    'X', 'S', 0x02, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    // section: 1 op, table 1, leave; id 300
    0x06, 0x01, 0x00, 0x00, 0x2c, 0x01, 0x00, 0x00,
    // section: 1 op, table 1, change; id 7; member mask 09 (hp, name): hp,
    // then name u32 3 "abc"
    0x05, 0x01, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x09, 0x5a, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 'a', 'b', 'c',
    // section: 1 op, table 1, enter; id 9; hp 3, on 0, pos 4, no container
    0x04, 0x01, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00,
};

std::string_view bytes(const unsigned char* p, std::size_t n) { return {reinterpret_cast<const char*>(p), n}; }
} // namespace

int main() {
    check_fixed_change_masks();
    // Sender.
    auto server = make();
    auto base = make();
    sdf::View& S = server.root<sdf::View>();
    sdf::View& B = base.root<sdf::View>();
    S.items.resize(2);
    B.items.resize(2);
    S.head.tick = 5;
    S.head.seq = 1;
    set(S.items[0], 100, true, -2, "ab", {1, 2});
    set(S.items[1], 1, false, 0, "", {});
    xs::XSyncOut msg, store;
    using IB = xs::XRecordBody<sdf::Item>;
    {
        // Item bodies through the body store a server shares between
        // clients (written under id 0, sent under the item's id).
        xs::XSyncWriter m(msg, S.head, 1, 0x0102030405060708ull);
        m.begin(1, xs::enter);
        for (std::size_t s = 0; s < 2; ++s) {
            store.clear();
            const std::size_t n = xs::put_whole_op(store, 0, S.items[s]);
            m.op(store.data(), n, s == 0 ? 7 : 300);
            IB::apply_whole(store.data() + 4, B.items[s]);
        }
        m.end();
        m.finish();
    }
    const std::string key_msg(msg.view());
    same_bytes(key_msg, bytes(kKey, sizeof kKey), "key message bytes");
    S.head.tick = 6;
    S.head.seq = 2;
    S.items[0].hp = 90;
    S.items[0].name = std::string_view("abc");
    {
        xs::XSyncWriter m(msg, S.head, 2);
        const std::uint32_t gone = 300;
        m.leaves(1, &gone, 1);
        m.begin(1, xs::change);
        if (IB::changed(S.items[0], B.items[0]) != 0x09) fail("item 7: changed members");
        if (!m.change(7, S.items[0], IB::changed(S.items[0], B.items[0]))) fail("item 7 unchanged");
        m.end();
        sdf::Item& nine = S.items[1];   // the slot item 300 left
        set(nine, 3, false, 4, "", {});
        m.begin(1, xs::enter);
        m.whole(9, nine);
        m.end();
        m.finish();
    }
    same_bytes(msg.view(), bytes(kDelta, sizeof kDelta), "delta message bytes");
    {
        // finish(version) writes the head's version late: the same bytes as
        // the version given at construction.
        xs::XSyncOut early, late;
        xs::XSyncWriter a(early, S.head, 5);
        a.finish();
        xs::XSyncWriter b(late, S.head, 0);
        b.finish(5);
        same_bytes(late.view(), early.view(), "finish(version)");
    }
    if (!xs::is_key(bytes(kKey, sizeof kKey)) || xs::is_key(bytes(kDelta, sizeof kDelta))) fail("is_key");

    // Receiver, both tiers.
    xo::XReceiver<xo::XLink::from_server> rx(xo::XUntypedBuffer::maximum_capacity(std::size_t(1) << 20));
    for (int tier = 0; tier < 2; ++tier) {
        auto view = make();
        Target t{&view, {}};
        xs::XSyncCursor cur;
        auto apply = [&](std::string_view m) {
            return tier == 0 ? rx.apply_sync<xo::XCheck::full>(m, cur, t) : rx.apply_sync<xo::XCheck::admit>(m, cur, t);
        };
        if (!apply(bytes(kKey, sizeof kKey))) fail("key rejected");
        if (cur.stream() != 0x0102030405060708ull || cur.version() != 1 || cur.empty()) fail("cursor after the key");
        if (t.view().head.tick != 5 || t.view().head.seq != 1) fail("head after the key");
        if (!holds(t, 7, 100, true, -2, "ab", {1, 2}) || !holds(t, 300, 1, false, 0, "", {})) fail("items after the key");
        if (!apply(bytes(kDelta, sizeof kDelta))) fail("delta rejected");
        if (cur.version() != 2 || t.view().head.tick != 6 || t.view().head.seq != 2) fail("head after the delta");
        if (!holds(t, 7, 90, true, -2, "abc", {1, 2}) || !holds(t, 9, 3, false, 4, "", {}) || t.find<1>(300) >= 0)
            fail("items after the delta");
        // Another format byte is another format: a 2.0 receiver refuses XS 1.0.
        std::string other(bytes(kDelta, sizeof kDelta));
        other[2] = 0x01;
        if (apply(other).code() != xo::XErrc::unsupported_version) fail("format byte 1 not refused");
        other[2] = 0x02;
        other[3] = 0x02;
        if (apply(other).code() != xo::XErrc::unsupported_flags) fail("unknown flag not refused");
    }
    std::printf("test_shared_delta_format: XS 2.0 key (%zu bytes) and delta (%zu bytes) pinned, full and admit apply them\n",
                sizeof kKey, sizeof kDelta);
    return 0;
}

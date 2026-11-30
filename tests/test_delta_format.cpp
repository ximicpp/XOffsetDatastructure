// Delta format 2.0 is frozen (docs/DELTA_SYNC.md section 2, "Stability").
//
// A root of plain fields has one layout on every 64-bit little-endian target
// and no allocation placement to depend on, so its deltas are pinned byte for
// byte, both ways: the sender must write exactly these bytes, and the
// receiver must apply them (with and without the full check). The bytes are
// written out field by field after the table in section 2, so a change to the
// framing (header, varints, flags, selector and mask bytes, runs, digest)
// fails here on every compiler and schema backend. Update only together with
// a new format version. No exception of its own: also built as
// test_delta_format_noexc.
#define XBUFFER_FORCE_FULL_CHECK 0
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "../xbuffer_receiver.hpp"
using namespace xbuffer;

struct FrozenRoot {
    std::uint64_t a{};
    std::uint32_t b{};
    std::uint32_t c{};
};
XBUFFER_RECORD(FrozenRoot, a, b, c)
XBUFFER_REGISTER_SCHEMA_NAME(FrozenRoot, "test.DeltaFormatRoot")

namespace {
int failures = 0;
void need(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

std::string hex(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string out;
    for (unsigned char ch : s) {
        out += d[ch >> 4];
        out += d[ch & 15];
    }
    return out;
}

template <typename V>
std::string le(V v) {
    std::string out(sizeof(V), '\0');
    std::memcpy(out.data(), &v, sizeof(V));
    return out;
}

constexpr std::uint64_t kStream = 0x0123456789abcdefull;

// The image: header [0, 40) (no free blocks: free_dir and free_bytes at
// [32, 40) are zero), the root at 40 (16 bytes), used_end 56. A delta writes
// [32, 56).
// Key delta, version 1: KEY | EXTENT, used (56 - 40) / 8 = 2, one block; the
// fingerprint; block 0 (skip 0) with mask bytes for words 5 and 6 (selector
// 0x60): a's eight bytes (0xff), and of word 6 only the nonzero bytes, b's
// first and c's first (0x11), since a key delta applies to zeros; then those
// ten bytes. (Word 4, the free state, is zero.)
std::string key_delta() {
    std::string d = {'X', 'D', char(0x20), char(0x09)};
    d += le(kStream);
    d += char(1) + std::string(1, char(2)) + char(1);
    d += le(detail::wire_schema_hash<FrozenRoot>()) + le(detail::wire_root_type_id<FrozenRoot>());
    d += std::string{char(0), char(0x60), char(0xff), char(0x11)};
    d += le(std::uint64_t(0x1122334455667788ull)) + char(7) + char(9);
    return d;
}

// Version 2: b = 8 as a block frame (receivers take it; the sender writes so
// few changed bytes as a run frame). No flags (used_end and root stay):
// 14-byte header, one block, selector 0x40 (word 6), mask 0x01 (its first
// byte), the byte.
std::string scalar_delta() {
    std::string d = {'X', 'D', char(0x20), char(0)};
    d += le(kStream);
    d += char(2) + std::string(1, char(1));
    d += std::string{char(0), char(0x40), char(0x01), char(8)};
    return d;
}

// Version 3: a's low four bytes, with DIGEST: xxHash64 of [32, 56) after it.
std::string digest_delta(std::uint64_t digest) {
    std::string d = {'X', 'D', char(0x20), char(0x04)};
    d += le(kStream);
    d += char(3) + std::string(1, char(1));
    d += le(digest);
    d += std::string{char(0), char(0x20), char(0x0f)};
    d += le(std::uint32_t(0xa0b0c0d0u));
    return d;
}

std::uint64_t digest_after() {
    std::string image = le(std::uint64_t(0)) + le(std::uint64_t(0x11223344a0b0c0d0ull)) + le(std::uint32_t(8)) +
                        le(std::uint32_t(9));
    return detail::xxh64(image.data(), image.size());
}

// From an XDeltaRecord::touches baseline (the same key delta), version 2
// after touch_set(b, 8): a run frame (RUNS), its 16-byte header ending in the
// version as a u32, then one run: gap 48 - 32 = 16, length 1, the byte.
std::string run_delta() {
    std::string d = {'X', 'D', char(0x20), char(0x02)};
    d += le(kStream);
    d += le(std::uint32_t(2));
    d += std::string{char(16), char(1), char(8)};
    return d;
}

// Version 3: touch_set of a's low four bytes, with DIGEST (after the
// header): gap 40 - 32 = 8, length 4, the bytes.
std::string run_digest_delta(std::uint64_t digest) {
    std::string d = {'X', 'D', char(0x20), char(0x06)};
    d += le(kStream);
    d += le(std::uint32_t(3));
    d += le(digest);
    d += std::string{char(8), char(4)};
    d += le(std::uint32_t(0xa0b0c0d0u));
    return d;
}

void sender_writes_frozen_bytes() {
    auto src = XUntypedBuffer::create<FrozenRoot>(4096, XUntypedBuffer::maximum_capacity(1 << 20));
    auto& r = src.root<FrozenRoot>();
    need(reinterpret_cast<const char*>(&r) - src.data() == 40, "root not at offset 40");
    r.a = 0x1122334455667788ull;
    r.b = 7;
    r.c = 9;
    XDeltaBaseline base(kStream);
    std::string d;
    src.save_delta_into<FrozenRoot>(d, base);
    if (d != key_delta()) std::fprintf(stderr, "key delta written: %s\n           frozen: %s\n", hex(d).c_str(),
                                       hex(key_delta()).c_str());
    need(d == key_delta(), "sender: key delta bytes changed");
    r.b = 8;
    src.save_delta_into<FrozenRoot>(d, base);
    // A scan delta of few changed blocks goes as a run frame: the same bytes
    // as the touches baseline's below (b's one changed byte).
    if (d != run_delta()) std::fprintf(stderr, "delta written: %s\n       frozen: %s\n", hex(d).c_str(),
                                       hex(run_delta()).c_str());
    need(d == run_delta(), "sender: delta bytes changed");
    r.a = 0x11223344a0b0c0d0ull;
    XDeltaOptions digest;
    digest.digest = true;
    src.save_delta_into<FrozenRoot>(d, base, digest);
    need(d == digest_delta(digest_after()), "sender: digest delta bytes changed");

    // The same changes, touched, from a touches baseline: run frames.
    auto tsrc = XUntypedBuffer::create<FrozenRoot>(4096, XUntypedBuffer::maximum_capacity(1 << 20));
    auto& t = tsrc.root<FrozenRoot>();
    t.a = 0x1122334455667788ull;
    t.b = 7;
    t.c = 9;
    XDeltaBaseline touches(XDeltaRecord::touches, kStream);
    tsrc.save_delta_into<FrozenRoot>(d, touches);
    need(d == key_delta(), "sender: touches key delta bytes changed");
    tsrc.touch_set(t.b, 8u);
    tsrc.save_delta_into<FrozenRoot>(d, touches);
    if (d != run_delta()) std::fprintf(stderr, "run delta written: %s\n           frozen: %s\n", hex(d).c_str(),
                                       hex(run_delta()).c_str());
    need(d == run_delta(), "sender: run delta bytes changed");
    need(d.size() == 19, "sender: a one-byte run delta is a 16-byte header and a 3-byte run");
    tsrc.touch_set(t.a, 0x11223344a0b0c0d0ull);
    tsrc.save_delta_into<FrozenRoot>(d, touches, digest);
    need(d == run_digest_delta(digest_after()), "sender: run digest delta bytes changed");
}

template <typename Apply>
void receiver_applies_frozen_bytes(Apply apply, const char* who) {
    std::string what = std::string(who) + ": ";
    auto dst = XUntypedBuffer::create<FrozenRoot>(4096, XUntypedBuffer::maximum_capacity(1 << 20));
    XDeltaCursor cur;
    need(apply(dst, key_delta(), cur), (what + "frozen key delta rejected").c_str());
    const auto& r = dst.root<FrozenRoot>();
    need(r.a == 0x1122334455667788ull && r.b == 7 && r.c == 9, (what + "key delta content").c_str());
    need(cur.stream() == kStream && cur.version() == 1, (what + "key delta cursor").c_str());
    need(apply(dst, scalar_delta(), cur) && dst.root<FrozenRoot>().b == 8, (what + "frozen delta").c_str());
    need(apply(dst, digest_delta(digest_after()), cur) && dst.root<FrozenRoot>().a == 0x11223344a0b0c0d0ull,
         (what + "frozen digest delta").c_str());
    need(cur.version() == 3, (what + "cursor after the stream").c_str());
    // The run frames of a touches baseline.
    auto tdst = XUntypedBuffer::create<FrozenRoot>(4096, XUntypedBuffer::maximum_capacity(1 << 20));
    XDeltaCursor tcur;
    need(apply(tdst, key_delta(), tcur) && apply(tdst, run_delta(), tcur) && tdst.root<FrozenRoot>().b == 8,
         (what + "frozen run delta").c_str());
    need(apply(tdst, run_digest_delta(digest_after()), tcur) && tdst.root<FrozenRoot>().a == 0x11223344a0b0c0d0ull &&
             tcur.version() == 3,
         (what + "frozen run digest delta").c_str());
    // Another format byte is refused, whatever follows it.
    std::string other = key_delta();
    other[2] = char(0x21);
    XDeltaCursor fresh;
    need(!apply(dst, other, fresh), (what + "format 2.1 accepted").c_str());
    other[2] = char(0x10);
    need(!apply(dst, other, fresh), (what + "format 1.0 accepted").c_str());
}
} // namespace

int main() {
    sender_writes_frozen_bytes();
    receiver_applies_frozen_bytes(
        [](XUntypedBuffer& b, const std::string& d, XDeltaCursor& c) {
            return b.try_apply_delta_verified<FrozenRoot>(d, c).has_value();
        },
        "apply_delta_verified");
    receiver_applies_frozen_bytes(
        [](XUntypedBuffer& b, const std::string& d, XDeltaCursor& c) {
            static XReceiver<XLink::from_server> rx(XUntypedBuffer::maximum_capacity(1 << 20));
            return rx.apply_delta<FrozenRoot>(b, d, c).has_value();
        },
        "XReceiver admit");
    if (failures) {
        std::fprintf(stderr, "test_delta_format: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("test_delta_format: ok");
    return 0;
}

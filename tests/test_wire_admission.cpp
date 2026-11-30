// ============================================================================
// Test: V1 Wire Admission & Schema-Aware Buffer APIs
// Purpose: Validate the stricter fixed-schema v1 admission trait separately
//          from TypeLayout's broader byte-copy safety predicate. ("v1" is the
//          admission trait's name; the verified wire format itself is V2.)
// ============================================================================

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>

#include "test_allocator_ctors.hpp"
#include "xbuffer_compactor.hpp"   // the tests' oracle (tests/support)

using namespace xbuffer;

struct WireRoot {
#if XBUFFER_TEST_ALLOCATOR_CTORS
    template <typename Alloc>
    WireRoot(Alloc alloc)
        : title(alloc), blob(alloc), values(alloc), ids(alloc), names(alloc) {}
#endif

    int32_t id{0};
    XString title;
    XBlob blob;
    XVector<uint32_t> values;
    XSet<int32_t> ids;
    XMap<int32_t, XString> names;
};

struct WireOther {
#if XBUFFER_TEST_ALLOCATOR_CTORS
    template <typename Alloc>
    WireOther(Alloc alloc) : label(alloc) {}
#endif

    XString label;
};

struct HasLong { long value; };
struct HasWchar { wchar_t value; };
struct HasLongDouble { long double value; };
struct HasPointer { int32_t* ptr; };
struct BaseRecord { int32_t base; };
struct DerivedRecord : BaseRecord { int32_t extra; };
struct ExtendedString : XString { int32_t extra; };
struct ExtendedMap : XMap<int32_t, int32_t> { int32_t extra; };
XBUFFER_RECORD_DERIVED(ExtendedString, (xbuffer::XString), extra)
XBUFFER_RECORD_DERIVED(ExtendedMap, (xbuffer::XMap<int, int>), extra)
#if !XBUFFER_TEST_ALLOCATOR_CTORS
XBUFFER_RECORD_DERIVED(WireRoot, (), id, title, blob, values, ids, names)
#endif
#if !XBUFFER_TEST_ALLOCATOR_CTORS
XBUFFER_RECORD_DERIVED(WireOther, (), label)
#endif
XBUFFER_RECORD_DERIVED(BaseRecord, (), base)
XBUFFER_RECORD_DERIVED(HasLong, (), value)
XBUFFER_RECORD_DERIVED(HasWchar, (), value)
XBUFFER_RECORD_DERIVED(HasLongDouble, (), value)
XBUFFER_RECORD_DERIVED(HasPointer, (), ptr)
XBUFFER_RECORD_DERIVED(DerivedRecord, (BaseRecord), extra)

XBUFFER_REGISTER_SCHEMA_NAME(WireRoot, "test.WireRoot")
XBUFFER_REGISTER_SCHEMA_NAME(WireOther, "test.WireOther")

constexpr auto xstring_wire_sig = wire_abi_signature<XString>();
constexpr auto xvector_wire_sig = wire_abi_signature<XVector<uint32_t>>();
constexpr auto xmap_wire_sig = wire_abi_signature<XMap<int32_t, XString>>();
constexpr auto xset_wire_sig = wire_abi_signature<XSet<int32_t>>();

static_assert(is_wire_admitted_v<XBlob>);
static_assert(is_wire_admitted_v<WireRoot>);
static_assert(is_wire_admitted_v<WireOther>);
// A typedef is the same C++ type as its underlying integer. On LP64 Linux
// int64_t is long; on macOS it is long long. Preserve the fixed-width whitelist
// rather than assuming the platform's alias selection or weakening admission.
static_assert(is_wire_admitted_v<HasLong> ==
    (std::is_same_v<long, std::int32_t> || std::is_same_v<long, std::int64_t>));
static_assert(!is_wire_admitted_v<HasWchar>);
static_assert(!is_wire_admitted_v<HasLongDouble>);
static_assert(!is_wire_admitted_v<HasPointer>);
static_assert(!is_wire_admitted_v<DerivedRecord>);
static_assert(!is_wire_admitted_v<ExtendedString>);
static_assert(!is_wire_admitted_v<ExtendedMap>);
static_assert(std::string_view(xstring_wire_sig).find("[s:12,a:4]{data:rel32,size:u32,capacity:u32}") != std::string_view::npos);
static_assert(std::string_view(xvector_wire_sig).find("xvector") != std::string_view::npos);
static_assert(std::string_view(xmap_wire_sig).find("xflatmap") != std::string_view::npos);
static_assert(std::string_view(xset_wire_sig).find("xflatset") != std::string_view::npos);
static_assert(wire_schema_hash_v<WireRoot>() != wire_schema_hash_v<WireOther>());

bool test_v1_admission_round_trip() {
    std::cout << "\n[TEST] v1 admission round-trip\n";

    XBuffer<WireRoot> xbuf{XUntypedBuffer(4096)};
    auto* root = xbuf.raw().make<WireRoot>();
    root->id = 7;
    root->title = "wire-root";
    root->blob.push_back(std::byte{0x10});
    root->blob.push_back(std::byte{0x20});
    root->values.push_back(11);
    root->values.push_back(22);
    root->ids.insert(5);
    root->ids.insert(3);
    root->names.emplace(1, "one");
    root->names.emplace(2, "two");

    assert(xbuf.raw().matches_schema<WireRoot>());
    assert(xbuf.raw().bytes().size() == xbuf.get_size());

    std::string data = xbuf.save_verified();
    // The admission trait keeps its historical "v1" name; the verified wire it
    // gates is format 3.0 (the image: 'X' 'O' 3 0 header, then the root).
    XWireHeader wire_header{};
    std::memcpy(&wire_header, data.data(), sizeof(wire_header));
    assert(wire_header.magic == XWIRE_MAGIC && std::memcmp(data.data(), "XO\x03\x00", 4) == 0);
    assert(wire_header.extent_count == 0); // small buffer without a >= 4 KiB free run: dense
    assert(data.size() == wire_header.used_bytes);
    XUntypedBuffer loaded = XUntypedBuffer::load_verified<WireRoot>(data);

    assert(loaded.matches_schema<WireRoot>());
    assert(!loaded.matches_schema<WireOther>());

    auto& restored = loaded.root<WireRoot>();
    assert(restored.id == 7);
    assert(restored.title == "wire-root");
    assert(restored.blob.size() == 2);
    assert(std::to_integer<int>(restored.blob[0]) == 0x10);
    assert(std::to_integer<int>(restored.blob[1]) == 0x20);
    assert(restored.values.size() == 2);
    assert(restored.values[1] == 22);
    assert(restored.ids.contains(3));
    assert(restored.names.find(2) != restored.names.end());
    assert(restored.names.find(2)->second == "two");

    bool threw = false;
    try {
        (void)loaded.root<WireOther>();
    } catch (const XException&) {
        threw = true;
    }
    assert(threw);

    XUntypedBuffer compacted = XCompactor::compact<WireRoot>(xbuf.raw());
    assert(compacted.root<WireRoot>().blob.size() == 2);

    std::cout << "  [OK]\n";
    return true;
}

bool test_raw_load_requires_unsafe_root() {
    std::cout << "\n[TEST] raw load requires unsafe_root()\n";

    XBuffer<WireRoot> xbuf{XUntypedBuffer(4096)};
    auto* root = xbuf.raw().make<WireRoot>();
    root->id = 99;
    root->title = "raw";

    XUntypedBuffer loaded = XUntypedBuffer::load_unverified(xbuf.raw().save());
    assert(!loaded.matches_schema<WireRoot>());

    bool threw = false;
    try {
        (void)loaded.root<WireRoot>();
    } catch (const XException&) {
        threw = true;
    }
    assert(threw);
    assert(loaded.unsafe_root<WireRoot>().id == 99);

    std::cout << "  [OK]\n";
    return true;
}

bool test_raw_span_load_requires_unsafe_root() {
    std::cout << "\n[TEST] raw span load requires unsafe_root()\n";

    XBuffer<WireRoot> xbuf{XUntypedBuffer(4096)};
    auto* root = xbuf.raw().make<WireRoot>();
    root->id = 1234;
    root->title = "span-raw";

    std::string data = xbuf.raw().save();
    auto bytes = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(data.data()), data.size());
    XUntypedBuffer loaded = XUntypedBuffer::load_unverified(bytes);

    bool threw = false;
    try {
        (void)loaded.root<WireRoot>();
    } catch (const XException&) {
        threw = true;
    }
    assert(threw);
    assert(loaded.unsafe_root<WireRoot>().id == 1234);
    assert(loaded.unsafe_root<WireRoot>().title == "span-raw");

    std::cout << "  [OK]\n";
    return true;
}

int main() {
    std::cout << "\n=== V1 Wire Admission Tests ===\n";

    bool all = true;
    all &= test_v1_admission_round_trip();
    all &= test_raw_load_requires_unsafe_root();
    all &= test_raw_span_load_requires_unsafe_root();

    std::cout << "\n" << (all ? "[PASS] All v1 wire admission tests passed"
                               : "[FAIL] Some v1 wire admission tests failed")
              << "\n";
    return all ? 0 : 1;
}

// Warning guard for the public headers. One translation unit includes the
// library and every optional public header, declares a record with a field
// list, a schema pin and a schema family, and calls the common entry points
// (create, edit, save_verified, load, save_delta_into, apply_delta, clone,
// save_compact, the schema handshake). tests/CMakeLists.txt compiles it with
// -Wall -Wextra -Werror on GCC and Clang, so a header change that makes every
// user translation unit warn (-Wclass-memaccess, -Wc++26-extensions, ...)
// fails the build instead of reaching users; MSVC builds it with /W3 /WX.
#include <cstdint>
#include <cstdio>
#include <string>

#include "../xoffsetdatastructure.hpp"
#include "../xoffset_receiver.hpp"
#include "../xoffset_handshake.hpp"
#include "../xoffset_fixed_message.hpp"
#include "../xoffset_fixed_string.hpp"
#include "../xoffset_delta.hpp"
#include "../xoffset_shared_delta.hpp"
#include "../xoffset_shared_publisher.hpp"
#include "../xoffset_proxy.hpp"
#include "../xoffset_dump.hpp"
#include "../xoffset_schema_names.hpp"
#if XOFFSET_SCHEMA_REFLECTION
#include "../xoffset_evolution.hpp"
#include "../xoffset_schema_freeze.hpp"
#endif

using namespace XOffsetDatastructure;

namespace warn_guard {
struct Item {
    std::uint32_t id;
    std::int32_t count;
    XSpare<8> spare{};
};
// Generation 1 and generation 2 of one root: generation 2 adds `level` in
// the spare bytes of generation 1 (an add-only change).
struct RootV1 {
    std::uint64_t id;
    XString name;
    XVector<Item> items;
    XMap<std::uint32_t, std::int64_t> stats;
    XSpare<16> spare{};
};
struct Root {
    std::uint64_t id;
    XString name;
    XVector<Item> items;
    XMap<std::uint32_t, std::int64_t> stats;
    std::int32_t level;
    XSpare<12> spare{};
};
}  // namespace warn_guard

XOFFSET_RECORD(warn_guard::Item, id, count, spare)
XOFFSET_RECORD(warn_guard::RootV1, id, name, items, stats, spare)
XOFFSET_RECORD(warn_guard::Root, id, name, items, stats, level, spare)
XOFFSET_REGISTER_SCHEMA_NAME(warn_guard::RootV1, "warn_guard.Root")
XOFFSET_REGISTER_SCHEMA_NAME(warn_guard::Root, "warn_guard.Root")
XOFFSET_SCHEMA_FAMILY(warn_guard::Root, warn_guard::RootV1)
XOFFSET_PIN_SCHEMA(warn_guard::Root, "record[s:64,a:8]{@0:u64,@8:xstring[s:12,a:4]{data:rel32,size:u32,capacity:u32}{inline:10},@20:xvector[s:12,a:4]{data:rel32,size:u32,capacity:u32}<record[s:16,a:4]{@0:u32,@4:i32,@8:spare[8]}>,@32:xflatmap[s:12,a:4]{data:rel32,size:u32,capacity:u32}<u32,i64>,@44:i32,@48:spare[12]}");

namespace {
int failures = 0;
void need(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    using warn_guard::Root;
    const auto cap = XBuffer::maximum_capacity(1u << 20).with_growth(XGrowPolicy::Automatic);
    auto buffer = TypedXBuffer<Root>::create(4096, cap);
    auto root = buffer.root();
    root.id() = 7;
    root.name() = "warning guard";
    root.stats().insert_or_assign(1u, std::int64_t{2});
    root.level() = 3;
    need(buffer.edit([](Root& r) {
        r.items.emplace_back().id = 1;
        r.items.emplace_back().count = 2;
    }), "edit");

    std::string image;
    buffer.save_verified_into(image);
    need(image == buffer.save_verified(), "save_verified_into and save_verified give the same bytes");
    auto loaded = TypedXBuffer<Root>::load(image, cap);
    need(loaded.read([](const Root& r) { return r.items.size() == 2 && r.level == 3; }), "load");

    XReceiver<XLink::server_peer> peer(XBuffer::maximum_capacity(1u << 20));
    need(static_cast<bool>(peer.load_typed<Root>(image)), "receiver load");
    XReceiver<XLink::from_client> uplink(XBuffer::maximum_capacity(1u << 20));
    need(static_cast<bool>(uplink.view<Root>(image)), "receiver view");

    XDeltaBaseline baseline;
    XDeltaCursor cursor;
    std::string delta;
    (void)buffer.save_delta_into(delta, baseline);
    auto replica = TypedXBuffer<Root>::create(4096, cap);
    need(static_cast<bool>(peer.apply_delta(replica, delta, cursor)), "key delta");
    root.level() = 4;
    (void)buffer.save_delta_into(delta, baseline);
    need(static_cast<bool>(peer.apply_delta(replica, delta, cursor)), "small delta");
    need(replica.read([](const Root& r) { return r.level == 4; }), "replica follows");

    auto copy = buffer.clone();
    need(copy.save_verified() == buffer.save_verified(), "clone");
    auto into = TypedXBuffer<Root>::create(4096, cap);
    buffer.clone_into(into);
    need(into.save_verified() == buffer.save_verified(), "clone_into");
    need(static_cast<bool>(TypedXBuffer<Root>::load(buffer.save_compact(), cap).has_root()), "save_compact");

    std::string ack;
    const XSchemaHelloResult hello =
        accept_schema_hello<Root>(make_schema_hello<warn_guard::RootV1>("old client"), ack, "server");
    need(hello.accepted(), "an add-only family member is accepted");
    need(static_cast<bool>(read_schema_ack<warn_guard::RootV1>(ack)), "ack");

    if (failures != 0) return 1;
    std::puts("test_public_headers_warnings: passed");
    return 0;
}

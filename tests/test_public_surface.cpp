// Purpose: the public surface of XBuffer<T> (docs/USER_GUIDE.md, the stable scope).
// Compile time only (C++20 requires-expressions):
//   - every member of the public list exists on XBuffer<T>, with the documented
//     result types;
//   - the storage-tuning group, the shared-delta worker receive group, the
//     viewport publisher additions, the compact wires into caller storage and
//     the scoped checkpoints (all experimental) exist as their own groups;
//   - low-level names of XUntypedBuffer / XBufferCore are not reachable on
//     XBuffer<T> (each is checked on XUntypedBuffer too, so a misspelt name
//     cannot pass as "absent");
//   - an XBuffer<T> does not convert to XUntypedBuffer& or XBufferCore&; raw()
//     and the explicit constructor from XUntypedBuffer&& are the only bridges.
// A failing check is a compile error; the program itself only prints OK.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "../xbuffer.hpp"
#include "../xbuffer_receiver.hpp"
#include "../xbuffer_shared_publisher.hpp"

using namespace xbuffer;

struct SurfaceRoot {
    std::int32_t id{};
    XString name;
    XVector<std::int32_t> values;
};
XBUFFER_RECORD(SurfaceRoot, id, name, values)
XBUFFER_REGISTER_SCHEMA_NAME(SurfaceRoot, "test.SurfaceRoot")

struct SurfaceEntity {
    std::int32_t id{};
    std::int32_t x{};
};
XBUFFER_RECORD(SurfaceEntity, id, x)

namespace {

using B = XBuffer<SurfaceRoot>;
using U = XUntypedBuffer;

template <class R, class Want> constexpr bool is = std::is_same_v<R, Want>;

// ---- Create, move, swap ----------------------------------------------------
static_assert(std::is_default_constructible_v<B>);
static_assert(std::is_nothrow_move_constructible_v<B> && std::is_nothrow_move_assignable_v<B>);
static_assert(!std::is_copy_constructible_v<B> && !std::is_copy_assignable_v<B>);
static_assert(std::is_nothrow_swappable_v<B>);
static_assert(requires(B& b, B& c) {
    { B::create() } -> std::same_as<B>;
    { B::create(std::size_t{4096}) } -> std::same_as<B>;
    { B::create(std::size_t{4096}, maximum_capacity(1u << 20)) } -> std::same_as<B>;
    { B::try_create() } -> std::same_as<XResult<B>>;
    { B::try_create(std::size_t{4096}) } -> std::same_as<XResult<B>>;
    { B::try_create(std::size_t{4096}, maximum_capacity(1u << 20)) } -> std::same_as<XResult<B>>;
    b.swap(c);
    swap(b, c);
});

// ---- Limits -------------------------------------------------------------------
static_assert(is<B::MaximumCapacity, MaximumCapacity>);
static_assert(is<MaximumCapacity, XBufferCore::MaximumCapacity>);
static_assert(requires(std::size_t n) {
    { maximum_capacity(n) } -> std::same_as<MaximumCapacity>;
    { relocating(n) } -> std::same_as<MaximumCapacity>;
    { relocating() } -> std::same_as<MaximumCapacity>;
    { maximum_capacity(n).with_growth(XGrowPolicy::Automatic) } -> std::same_as<MaximumCapacity>;
    maximum_capacity(n).with_storage(XStorage::Pinned);
});
static_assert(requires(B& b, const B& cb, std::size_t n) {
    { cb.maximum_capacity() } -> std::same_as<std::size_t>;
    { b.growth_policy() } -> std::same_as<XGrowPolicy>;
    b.set_growth_policy(XGrowPolicy::Explicit);
    { b.grow(n) } -> std::same_as<bool>;
    b.shrink_to_fit();
    { b.get_size() } -> std::convertible_to<std::size_t>;
    { b.address_stable() } -> std::same_as<bool>;
    b.prefetch_for_update();
});

// ---- Access ---------------------------------------------------------------------
static_assert(requires(B& b) {
    { b.root() } -> std::same_as<XRef<SurfaceRoot>>;
    { b.plain_root() } -> std::same_as<SurfaceRoot&>;
    { b.edit([](SurfaceRoot&) {}) } -> std::same_as<bool>;
    { b.edit([](SurfaceRoot&) {}, std::size_t{64}) } -> std::same_as<bool>;
    { b.read([](const SurfaceRoot& r) { return r.id; }) } -> std::same_as<std::int32_t>;
    { b.reset() } -> std::same_as<XRef<SurfaceRoot>>;
    { b.has_root() } -> std::same_as<bool>;
});

// ---- Errors -----------------------------------------------------------------------
static_assert(requires(B& b) {
    { b.ok() } -> std::same_as<bool>;
    { b.error() } -> std::same_as<XErrc>;
    b.clear_error();
});

// ---- Send -----------------------------------------------------------------------------
static_assert(requires(B& b, std::string& out, SurfaceRoot& r, const SurfaceRoot& s) {
    { b.save_verified() } -> std::same_as<std::string>;
    { b.save_verified(XSaveOptions{XWireEmission::dense}) } -> std::same_as<std::string>;
    b.save_verified_into(out);
    b.save_verified_into(out, XSaveOptions{});
    { b.try_save_verified() } -> std::same_as<XResult<std::string>>;
    { b.try_save_verified_into(out) } -> std::same_as<XStatus>;
    { b.save_compact() } -> std::same_as<std::string>;
    { b.save_compact(XCompactOptions{}) } -> std::same_as<std::string>;
    b.save_compact_into(out);
    b.save_compact_into(out, XCompactOptions{});
    { b.try_save_compact() } -> std::same_as<XResult<std::string>>;
    { b.try_save_compact_into(out) } -> std::same_as<XStatus>;
    // The composing overloads (experimental sender option).
    b.save_compact_into(out, XCompactOptions{}, xassign(r.id, s.id));
    { b.try_save_compact_into(out, XCompactOptions{}, xassign(r.id, s.id)) } -> std::same_as<XStatus>;
});

// ---- Receive into a new buffer (full validation) --------------------------------------------
static_assert(requires(const std::string& wire) {
    { B::load(wire) } -> std::same_as<B>;
    { B::load(wire, maximum_capacity(1u << 20)) } -> std::same_as<B>;
    { B::try_load(wire) } -> std::same_as<XResult<B>>;
    { B::try_load(wire, maximum_capacity(1u << 20)) } -> std::same_as<XResult<B>>;
});

// ---- Deltas ------------------------------------------------------------------------------------
static_assert(requires(B& b, std::string& out, std::span<char> span, XDeltaBaseline& base, SurfaceRoot& r) {
    { b.save_delta_into(out, base) } -> std::same_as<XDeltaStats>;
    { b.save_delta_into(span, base) } -> std::same_as<std::size_t>;
    { b.save_delta(base) } -> std::same_as<std::string>;
    { b.try_save_delta_into(out, base) } -> std::same_as<XResult<XDeltaStats>>;
    { b.try_save_delta_into(span, base) } -> std::same_as<XResult<std::size_t>>;
    { b.try_save_delta(base) } -> std::same_as<XResult<std::string>>;
    b.touch(r.id);
    b.touch(static_cast<const void*>(&r.id), sizeof r.id);
    { b.touch_set(r.id, 7) } -> std::same_as<bool>;
    { b.stop_delta_tracking() } noexcept -> std::same_as<void>;
});

// ---- Copies and layout ------------------------------------------------------------------------
static_assert(requires(B& b, const B& cb, B& dst) {
    { cb.clone() } -> std::same_as<B>;
    cb.clone_into(dst);
    { cb.try_clone() } -> std::same_as<XResult<B>>;
    { cb.try_clone_into(dst) } -> std::same_as<XStatus>;
    { b.relayout() } -> std::same_as<XStatus>;
    { b.relayout_advised() } -> std::same_as<bool>;
});

// ---- Low level: raw() and the explicit constructor -----------------------------------------------
static_assert(requires(B& b, const B& cb) {
    { b.raw() } -> std::same_as<U&>;
    { cb.raw() } -> std::same_as<const U&>;
});
static_assert(std::is_constructible_v<B, U&&>);
static_assert(!std::is_convertible_v<U&&, B>);   // explicit
static_assert(!std::is_constructible_v<B, const U&>);

// ---- Storage tuning (experimental, its own group) ----------------------------------------------
static_assert(requires(B& b) {
    { b.reserved_bytes() } -> std::convertible_to<std::size_t>;
    { b.accessible_bytes() } -> std::convertible_to<std::size_t>;
    b.reclaim_tail_pages();
    { b.prefault() } noexcept -> std::same_as<void>;
    trim_slot_storage();
    { slot_storage_stats() } -> std::same_as<XSlotStorageStats>;
});

// ---- The receiver's typed entries -----------------------------------------------------------------
using Rx = XReceiver<XLink::from_server>;
static_assert(requires(Rx& rx, B& b, const std::string& wire, XDeltaCursor& cursor) {
    { rx.template load<SurfaceRoot>(wire) } -> std::same_as<XResult<B>>;
    { rx.reload(b, wire) } -> std::same_as<XStatus>;
    { rx.apply_delta(b, wire, cursor) } -> std::same_as<XStatus>;
    { rx.template load_untyped<SurfaceRoot>(wire) } -> std::same_as<XResult<U>>;
});

// ---- Shared-delta receive on a worker (experimental, its own group) ------------------------------
// Only the declarations are checked: the target type is not instantiated.
struct SyncTargetProbe {};
static_assert(std::is_nothrow_copy_constructible_v<xsync::XSyncStreamState> &&
              std::is_nothrow_copy_assignable_v<xsync::XSyncStreamState>);
static_assert(std::is_default_constructible_v<xsync::XSyncScratch>);
static_assert(requires(Rx& rx, xsync::XSyncStreamState& state, xsync::XSyncScratch& scratch,
                       xsync::XSyncCursor& cursor, SyncTargetProbe& target, std::string_view msg,
                       std::span<const std::byte> bytes) {
    { rx.apply_sync(msg, state, target, scratch) } -> std::same_as<XStatus>;
    { rx.template apply_sync<XCheck::full>(msg, state, target, scratch) } -> std::same_as<XStatus>;
    { rx.template apply_sync<XCheck::full>(bytes, state, target, scratch) } -> std::same_as<XStatus>;
    { state.empty() } -> std::same_as<bool>;
    { state.stream() } -> std::same_as<std::uint64_t>;
    { state.version() } -> std::same_as<std::uint32_t>;
    state.clear();
    state.unbind();
    { scratch.try_reserve_operations(std::size_t{64}) } -> std::same_as<XStatus>;
    scratch.release();
    { cursor.try_reserve_operations(std::size_t{64}) } -> std::same_as<XStatus>;
});
static_assert(noexcept(std::declval<xsync::XSyncStreamState&>().unbind()));

// ---- Viewport publisher additions (experimental, its own group) ----------------------------------
// Sparse 32-bit ids in image tables, the tracked dirty table, the fixed-table
// connection, the slot-aware release, and a publication's retry or abandon.
using SparseKeyed = xsync::XSyncImageTable<1, SurfaceEntity, xsync::XSyncSparse, true>;
using SparseFixed = xsync::XSyncImageTable<2, SurfaceEntity, xsync::XSyncSparse, false>;
using Dirty = xsync::XSyncDirtyTable<3, SurfaceEntity>;
using Tracked = xsync::XSyncTrackedDirtyTable<4, SurfaceEntity>;
static_assert(sizeof(xsync::XSyncConn<>) == sizeof(std::uint32_t) &&
              sizeof(xsync::XSyncConn<>::cold_type) == sizeof(std::uint64_t));
using DirtyConn = xsync::XSyncConn<xsync::XSyncFreeSlots<3, 4>>;
static_assert(requires(SparseKeyed& keyed, SparseFixed& fixed, Dirty& dirty, Tracked& tracked,
                       xsync::XSyncPublisher& pub, DirtyConn::cold_type& cold) {
    dirty.release(pub, cold, std::uint32_t{}, std::uint32_t{});
    { keyed.erase(std::uint32_t{}) } -> std::same_as<bool>;
    { fixed.erase(std::uint32_t{}) } -> std::same_as<bool>;
    { dirty.abandon_publication(pub) } -> std::same_as<std::span<const std::uint32_t>>;
    { tracked.abandon_publication(pub) } -> std::same_as<std::span<const std::uint32_t>>;
    { tracked.published_changes(pub) } -> std::same_as<std::span<const std::uint32_t>>;
    { std::as_const(pub).interrupted() } -> std::same_as<bool>;
});
static_assert(noexcept(std::declval<const xsync::XSyncPublisher&>().interrupted()));

// ---- Compact wires into caller storage (experimental, its own group) ----------------------------
// A compact wire into a caller's span or at an offset of a caller's string,
// plain or composing, and their try_ forms; the untyped class names the root.
static_assert(requires(B& b, U& u, std::string& out, std::span<char> span, SurfaceRoot& r, const SurfaceRoot& s) {
    { b.save_compact_into(span) } -> std::same_as<std::size_t>;
    { b.save_compact_into(span, XCompactOptions{}) } -> std::same_as<std::size_t>;
    { b.save_compact_into(span, XCompactOptions{}, xassign(r.id, s.id)) } -> std::same_as<std::size_t>;
    { b.try_save_compact_into(span) } -> std::same_as<XResult<std::size_t>>;
    { b.try_save_compact_into(span, XCompactOptions{}, xassign(r.id, s.id)) } -> std::same_as<XResult<std::size_t>>;
    { b.save_compact_at(out, std::size_t{}) } -> std::same_as<std::size_t>;
    { b.save_compact_at(out, std::size_t{}, XCompactOptions{}, xassign(r.id, s.id)) } -> std::same_as<std::size_t>;
    { b.try_save_compact_at(out, std::size_t{}) } -> std::same_as<XResult<std::size_t>>;
    { b.try_save_compact_at(out, std::size_t{}, XCompactOptions{}, xassign(r.id, s.id)) }
        -> std::same_as<XResult<std::size_t>>;
    { u.save_compact_into<SurfaceRoot>(span) } -> std::same_as<std::size_t>;
    { u.try_save_compact_into<SurfaceRoot>(span) } -> std::same_as<XResult<std::size_t>>;
    { u.save_compact_at<SurfaceRoot>(out, std::size_t{}) } -> std::same_as<std::size_t>;
    { u.try_save_compact_at<SurfaceRoot>(out, std::size_t{}) } -> std::same_as<XResult<std::size_t>>;
});

// ---- Scoped checkpoints (experimental, its own group) --------------------------------------------
// Builds with pin quarantine: a save, delta or copy inside a pin scope, as the
// scope will leave the buffer; other builds: the ordinary calls.
static_assert(requires(const B& cb, B& b, const U& cu, U& u, B& dst, U& udst) {
    { XSaveOptions{.emission = XWireEmission::dense, .scoped_checkpoint = true} };
    { XDeltaOptions{.scoped_checkpoint = true} };
    { cb.try_checkpoint() } -> std::same_as<XResult<B>>;
    { cb.try_checkpoint_into(dst) } -> std::same_as<XStatus>;
    { cu.try_checkpoint() } -> std::same_as<XResult<U>>;
    { cu.try_checkpoint_into(udst) } -> std::same_as<XStatus>;
});
static_assert(std::is_same_v<decltype(XSaveOptions::scoped_checkpoint), bool> &&
              std::is_same_v<decltype(XDeltaOptions::scoped_checkpoint), bool>);

// ---- No conversion to the low-level classes ------------------------------------------------------
static_assert(!std::is_convertible_v<B&, U&>);
static_assert(!std::is_convertible_v<B&, const U&>);
static_assert(!std::is_convertible_v<B&, XBufferCore&>);
static_assert(!std::is_convertible_v<const B&, const XBufferCore&>);
static_assert(!std::is_convertible_v<B*, U*>);
static_assert(!std::is_convertible_v<B*, XBufferCore*>);

// ---- Low-level names: on XUntypedBuffer, not on XBuffer<T> ----------------------------------------
// One concept per name; the probe checks both classes.
#define XB_SURFACE_PROBE(name, ...)                                                       \
    template <class X> concept has_##name = requires(X& x, const std::string& wire,      \
                                                   XDeltaCursor& cursor) { __VA_ARGS__; }; \
    static_assert(has_##name<U>, #name " is expected on XUntypedBuffer");                 \
    static_assert(!has_##name<B>, #name " must not be reachable on XBuffer<T>");

XB_SURFACE_PROBE(inband_count, x.inband_count())
XB_SURFACE_PROBE(free_block_count, x.free_block_count())
XB_SURFACE_PROBE(free_block_bytes, x.free_block_bytes())
XB_SURFACE_PROBE(for_each_free_block, x.for_each_free_block([](XBufferCore::WireHole) {}))
XB_SURFACE_PROBE(arena, x.arena())
XB_SURFACE_PROBE(epoch, x.epoch())
XB_SURFACE_PROBE(get_address, x.get_address())
XB_SURFACE_PROBE(get_buffer, x.get_buffer())
XB_SURFACE_PROBE(copy_bytes, x.copy_bytes())
XB_SURFACE_PROBE(data, x.data())
XB_SURFACE_PROBE(storage_kind, x.storage_kind())
XB_SURFACE_PROBE(save, x.save())
XB_SURFACE_PROBE(allocator, x.template allocator<std::int32_t>())
XB_SURFACE_PROBE(root_t, x.template root<SurfaceRoot>())
XB_SURFACE_PROBE(ref_t, x.template ref<SurfaceRoot>())
XB_SURFACE_PROBE(unsafe_root, x.template unsafe_root<SurfaceRoot>())
XB_SURFACE_PROBE(unsafe_has_root, x.template unsafe_has_root<SurfaceRoot>())
XB_SURFACE_PROBE(has_root_t, x.template has_root<SurfaceRoot>())
XB_SURFACE_PROBE(make, x.template make<SurfaceRoot>())
XB_SURFACE_PROBE(matches_schema, x.template matches_schema<SurfaceRoot>())
XB_SURFACE_PROBE(build, x.template build<SurfaceRoot>([](SurfaceRoot&) {}))
XB_SURFACE_PROBE(save_verified_t, x.template save_verified<SurfaceRoot>())
XB_SURFACE_PROBE(load_verified, X::template load_verified<SurfaceRoot>(wire))
XB_SURFACE_PROBE(try_load_verified, X::template try_load_verified<SurfaceRoot>(wire))
XB_SURFACE_PROBE(load_unverified, X::load_unverified(wire))
XB_SURFACE_PROBE(reload_verified, x.template reload_verified<SurfaceRoot>(wire))
XB_SURFACE_PROBE(try_reload_verified, x.template try_reload_verified<SurfaceRoot>(wire))
XB_SURFACE_PROBE(apply_delta_verified, x.template apply_delta_verified<SurfaceRoot>(wire, cursor))
XB_SURFACE_PROBE(try_apply_delta_verified, x.template try_apply_delta_verified<SurfaceRoot>(wire, cursor))
XB_SURFACE_PROBE(begin_verified_reload, x.template begin_verified_reload<SurfaceRoot>(std::size_t{64}))
XB_SURFACE_PROBE(relayout_t, x.template relayout<SurfaceRoot>())

#undef XB_SURFACE_PROBE

// Names that are not public on XUntypedBuffer either: only their absence on
// XBuffer<T> is checked.
#define XB_SURFACE_ABSENT(name, ...)                                                      \
    template <class X> concept has_##name = requires(X& x) { __VA_ARGS__; };              \
    static_assert(!has_##name<B>, #name " must not be reachable on XBuffer<T>");

XB_SURFACE_ABSENT(allocate_block, x.allocate_block(std::uint32_t{16}, std::size_t{8}))
XB_SURFACE_ABSENT(retire_block, x.retire_block(static_cast<void*>(nullptr), std::uint32_t{16}))
XB_SURFACE_ABSENT(pin_enter, x.pin_enter())
XB_SURFACE_ABSENT(record_error, x.record_error(XErrc::no_root))
XB_SURFACE_ABSENT(find_root_storage, x.template find_root_storage<SurfaceRoot>())
XB_SURFACE_ABSENT(construct_root_storage, x.template construct_root_storage<SurfaceRoot>())
XB_SURFACE_ABSENT(handle, x.template handle<SurfaceRoot>())
XB_SURFACE_ABSENT(make_handle, x.template make_handle<SurfaceRoot>())
XB_SURFACE_ABSENT(unsafe_handle, x.template unsafe_handle<SurfaceRoot>())

#undef XB_SURFACE_ABSENT

}  // namespace

int main() {
    std::puts("public surface: OK (compile-time checks)");
    return 0;
}

// Exact-base owner lookup, the owner record, and allocation-free transfers.
// Allocation resolves its owner from the host page before the payload; the
// owner record (made on an owner's first identity request, never by creation,
// loads or transfers) is the identity behind save_verified_into's general path
// and stable_erase_if, so these checks exercise both after every transfer.
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include "../xbuffer.hpp"

namespace {
std::atomic<std::size_t> host_allocations{0};
thread_local int fail_host_allocation_after = -1;
}

void* operator new(std::size_t bytes) {
    host_allocations.fetch_add(1, std::memory_order_relaxed);
    if (fail_host_allocation_after == 0) {
        fail_host_allocation_after = -1;
        throw std::bad_alloc();
    }
    if (fail_host_allocation_after > 0) --fail_host_allocation_after;
    if (auto* ptr = std::malloc(bytes ? bytes : 1)) return ptr;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

using namespace xbuffer;
struct RegistryRoot { std::int64_t value{}; };
XBUFFER_RECORD_DERIVED(RegistryRoot, (), value)
XBUFFER_REGISTER_SCHEMA_NAME(RegistryRoot, "test.RegistryRoot")

namespace {
XUntypedBuffer make_buffer(std::int64_t value) {
    auto buffer = XUntypedBuffer::create<RegistryRoot>(4096, XUntypedBuffer::maximum_capacity(65536));
    buffer.root<RegistryRoot>().value = value;
    return buffer;
}

// The owner record (identity used by save_verified_into) follows the owner.
void check_registry_identity(XUntypedBuffer& owner, std::int64_t value) {
    std::string out;
    owner.save_verified_into<RegistryRoot>(out);
    auto loaded = XUntypedBuffer::load_verified<RegistryRoot>(out);
    assert(loaded.root<RegistryRoot>().value == value);
}

template <class F> void reject_registration(F&& operation) {
    detail::fail_next_registry_registration();
    bool failed = false;
    try { operation(); } catch (const XBadAlloc&) { failed = true; }
    detail::clear_registry_failures();
    assert(failed);
}

void registration_failure_preserves_owners() {
    auto existing = make_buffer(42);
    auto checked = existing.handle<RegistryRoot>();
    const auto* base = existing.get_address();
    const auto frame = existing.save_verified<RegistryRoot>();
    const auto before = existing.copy_bytes();
    // Creation and loads make no record: an armed failure waits for the
    // first identity request.
    detail::fail_next_registry_registration();
    { auto made = make_buffer(7); auto loaded = XUntypedBuffer::load_verified<RegistryRoot>(frame); }
    assert(detail::pending_registry_failure);
    detail::clear_registry_failures();
    reject_registration([&] { auto made = make_buffer(7); (void)made.owner_identity(); });
    reject_registration([&] {
        auto loaded = XUntypedBuffer::load_verified<RegistryRoot>(frame);
        (void)loaded.owner_identity();
        existing = std::move(loaded);
    });
    assert(existing.get_address() == base && existing.copy_bytes() == before);
    assert(checked->value == 42);
    assert(existing.grow(4096));
    auto alloc = existing.allocator<std::int64_t>();
    auto* p = alloc.allocate(1);
    *p = 101;
    assert(*p == 101);
    alloc.deallocate(p, 1);
    auto loaded = XUntypedBuffer::load_verified<RegistryRoot>(frame);
    assert(loaded.root<RegistryRoot>().value == 42);
}

void actual_heap_failure_preserves_owners() {
    // A live seed means the failure must preserve already-registered owners.
    std::vector<XUntypedBuffer> owners;
    owners.reserve(128);
    owners.push_back(make_buffer(0));
    // The record is made on the first identity request, from malloc (no
    // operator new, so no new_handler); its failure is the injected one.
    detail::fail_next_registry_registration();
    bool observed_failure = false;
    try { auto made = make_buffer(1); (void)made.owner_identity(); } catch (const XBadAlloc&) { observed_failure = true; }
    assert(observed_failure && !detail::pending_registry_failure);
    assert(owners[0].root<RegistryRoot>().value == 0);
    auto seed_alloc = owners[0].allocator<std::int64_t>();
    auto* seed_value = seed_alloc.allocate(1);
    *seed_value = 71;
    assert(*seed_value == 71);
    seed_alloc.deallocate(seed_value, 1);
    // Retry after the real allocator failure. A half-published record from
    // the failed attempt would misroute this owner.
    auto retry = make_buffer(999);
    assert(retry.root<RegistryRoot>().value == 999);
    auto alloc = retry.allocator<std::int64_t>();
    auto* value = alloc.allocate(1);
    *value = 123;
    assert(*value == 123);
    alloc.deallocate(value, 1);
}

void ordinary_registration_allocates_only_its_record() {
    // Owners are not indexed and make no record until asked for their
    // identity: creating one is no host allocation at all, however many
    // owners are live, and its record is not an operator new allocation.
    std::vector<XUntypedBuffer> owners;
    owners.reserve(128);
    // The thread's first owner registers its thread_local caches; bionic's
    // __cxa_thread_atexit_impl allocates that node with operator new.
    { auto warm = make_buffer(-1); }
    for (unsigned i = 0; i < 128; ++i) {
        fail_host_allocation_after = 0;
        owners.push_back(make_buffer(i));
        if (i % 2 == 0) (void)owners.back().owner_identity();
        assert(fail_host_allocation_after == 0);
        fail_host_allocation_after = -1;
    }
    for (std::size_t i = 0; i < owners.size(); ++i) {
        assert(owners[i].root<RegistryRoot>().value == static_cast<std::int64_t>(i));
        auto alloc = owners[i].allocator<std::int64_t>();
        auto* value = alloc.allocate(1);
        *value = i + 71;
        assert(*value == static_cast<std::int64_t>(i + 71));
        alloc.deallocate(value, 1);
        if (i % 32 == 0) check_registry_identity(owners[i], static_cast<std::int64_t>(i));
    }
    // A movable slot that outgrows its slot moves (replace_storage): its old
    // record reads as released and no new one is made until it is asked
    // for: no host allocation, no index node (#59 with #82's slot storage).
    auto moving = XUntypedBuffer::create<RegistryRoot>(1024);
    moving.root<RegistryRoot>().value = 512;
    assert(moving.storage_kind() == XStorageKind::MovableSlot);
    const auto* before = moving.get_address();
    { XUntypedBuffer warm(moving.accessible_bytes() * 2); } // the larger class's chunk exists
    const auto old_record = moving.owner_identity();
    fail_host_allocation_after = 0;
    assert(moving.grow(moving.accessible_bytes()));
    assert(fail_host_allocation_after == 0);
    fail_host_allocation_after = -1;
    assert(old_record->owner.load() == nullptr);
    assert(moving.owner_identity()->owner.load() == &moving);
    assert(moving.get_address() != before && moving.storage_kind() == XStorageKind::MovableSlot);
    auto moved_alloc = moving.allocator<std::int64_t>();
    auto* moved_value = moved_alloc.allocate(1);
    *moved_value = 513;
    assert(*moved_value == 513);
    moved_alloc.deallocate(moved_value, 1);
    check_registry_identity(moving, 512);
}

void transfer_matrix() {
    auto first = make_buffer(11);
    auto second = make_buffer(22);
    auto allocator = first.allocator<std::int64_t>();
    auto handle = first.handle<RegistryRoot>();
    auto* original_base = first.get_address();
    detail::fail_next_registry_registration();
    const auto before = host_allocations.load(std::memory_order_relaxed);
    {
        XUntypedBuffer moved(std::move(first));
        assert(!handle && moved.get_address() == original_base);
        first.swap(second);
        static_cast<XBufferCore&>(second) = std::move(static_cast<XBufferCore&>(moved));
        first = std::move(second);
        first.swap(first);
        auto& self = first;
        first = std::move(self);
        assert(first.get_address() == original_base && handle->value == 11);
        assert(XBufferCore::owner_from_arena_noexcept(allocator.arena()) == &first);
    }
    assert(host_allocations.load(std::memory_order_relaxed) == before);
    // The registration failure must remain pending across move/swap/destruction.
    bool rejected = false;
    try { auto made = make_buffer(99); (void)made.owner_identity(); } catch (const XBadAlloc&) { rejected = true; }
    assert(rejected);
    detail::clear_registry_failures();
    auto* p = allocator.allocate(1);
    *p = 27;
    assert(*p == 27);
    allocator.deallocate(p, 1);
    check_registry_identity(first, 11);
}

// std::swap of two loaded buffers (the SLG writeback) is three moves into an
// owner that holds nothing. It must leave the same owners, bytes, epochs and
// registry identities as the member swap, and no host allocation.
void std_swap_matches_member_swap() {
    auto load = [](std::int64_t value) {
        auto source = make_buffer(value);
        return XUntypedBuffer::load_verified<RegistryRoot>(source.save_verified<RegistryRoot>(),
            XUntypedBuffer::maximum_capacity(65536).with_growth(XGrowPolicy::Automatic));
    };
    auto a = load(31), b = load(32), c = load(31), d = load(32);
    auto* base_a = a.get_address();
    auto* base_b = b.get_address();
    auto handle_a = a.handle<RegistryRoot>();
    auto handle_b = b.handle<RegistryRoot>();
    auto handle_c = c.handle<RegistryRoot>();
    auto handle_d = d.handle<RegistryRoot>();
    auto allocator_a = a.allocator<std::int64_t>();
    auto allocator_b = b.allocator<std::int64_t>();
    const auto epoch_a = a.epoch(), epoch_b = b.epoch();
    const auto before = host_allocations.load(std::memory_order_relaxed);
    std::swap(a, b);
    c.swap(d);
    assert(host_allocations.load(std::memory_order_relaxed) == before);
    assert(a.get_address() == base_b && b.get_address() == base_a);
    assert(a.root<RegistryRoot>().value == 32 && b.root<RegistryRoot>().value == 31);
    // One invalidation per move: a and b each took part in two of the three.
    assert(a.epoch() == epoch_a + 2 && b.epoch() == epoch_b + 2);
    assert(bool(handle_a) == bool(handle_c) && bool(handle_b) == bool(handle_d));
    assert(XBufferCore::owner_from_arena_noexcept(allocator_b.arena()) == &a);
    assert(XBufferCore::owner_from_arena_noexcept(allocator_a.arena()) == &b);
    assert(a.copy_bytes() == c.copy_bytes() && b.copy_bytes() == d.copy_bytes());
    assert(a.growth_policy() == c.growth_policy() && b.growth_policy() == d.growth_policy());
    assert(a.storage_kind() == c.storage_kind() && b.storage_kind() == d.storage_kind());
    auto* p = a.allocator<std::int64_t>().allocate(1);
    *p = 7;
    a.allocator<std::int64_t>().deallocate(p, 1);
    check_registry_identity(a, 32);
    check_registry_identity(b, 31);

    // A moved-from owner is empty, has the default state, and takes a new buffer.
    XUntypedBuffer taken(std::move(a));
    assert(taken.root<RegistryRoot>().value == 32);
    assert(a.get_address() == nullptr && a.get_size() == 0);
    assert(a.growth_policy() == XGrowPolicy::Explicit);
    a = make_buffer(41);
    assert(a.root<RegistryRoot>().value == 41);
    check_registry_identity(a, 41);
    check_registry_identity(taken, 32);

    // The moved-from source never inherits the empty target's own state.
    XUntypedBuffer target;
    target.set_growth_policy(XGrowPolicy::Automatic);
    auto source = load(51);
    source.set_growth_policy(XGrowPolicy::Explicit);
    target = std::move(source);
    assert(target.root<RegistryRoot>().value == 51 && target.growth_policy() == XGrowPolicy::Explicit);
    source.set_growth_policy(XGrowPolicy::Explicit);
    source = std::move(target);
    assert(target.growth_policy() == XGrowPolicy::Explicit && target.get_address() == nullptr);
    XUntypedBuffer automatic;
    automatic.set_growth_policy(XGrowPolicy::Automatic);
    XUntypedBuffer plain(std::move(automatic));
    assert(plain.growth_policy() == XGrowPolicy::Automatic);
    assert(automatic.growth_policy() == XGrowPolicy::Explicit);
}

void many_owners_and_reused_addresses() {
    std::vector<XUntypedBuffer> buffers;
    buffers.reserve(1000);
    for (unsigned i = 0; i < 1000; ++i) buffers.push_back(make_buffer(i));
    for (unsigned i = 0; i < 1000; ++i) {
        const auto index = (i * 593u) % 1000u;
        auto alloc = buffers[index].allocator<std::int64_t>();
        auto* p = alloc.allocate(1);
        *p = index;
        assert(*p == buffers[index].root<RegistryRoot>().value);
        alloc.deallocate(p, 1);
    }
    buffers.clear();
    // Repeated reserve/release lets the OS reuse addresses; stale entries would
    // reject insertion or route allocations into the previous C++ owner.
    for (unsigned i = 0; i < 300; ++i) {
        auto owner = make_buffer(i);
        auto alloc = owner.allocator<std::int64_t>();
        auto* p = alloc.allocate(1);
        *p = i + 5;
        XUntypedBuffer moved(std::move(owner));
        assert(*p == i + 5 && moved.root<RegistryRoot>().value == i);
        assert(XBufferCore::owner_from_arena_noexcept(alloc.arena()) == &moved);
        alloc.deallocate(p, 1);
        if (i % 50 == 0) check_registry_identity(moved, i);
    }
}

void independent_threads() {
    std::vector<std::thread> threads;
    for (unsigned id = 0; id < 8; ++id) {
        threads.emplace_back([id] {
            reject_registration([] { auto made = make_buffer(-1); (void)made.owner_identity(); });
            for (unsigned i = 0; i < 80; ++i) {
                auto a = make_buffer(id * 1000 + i);
                auto b = make_buffer(-1);
                auto alloc = a.allocator<std::int64_t>();
                a.swap(b);
                auto* p = alloc.allocate(1);
                *p = i;
                assert(b.root<RegistryRoot>().value == id * 1000 + i && *p == i);
                assert(XBufferCore::owner_from_arena_noexcept(alloc.arena()) == &b);
                alloc.deallocate(p, 1);
                if (i % 16 == 0) check_registry_identity(b, id * 1000 + i);
            }
        });
    }
    for (auto& thread : threads) thread.join();
}
}

int main(int argc, char** argv) {
    if (argc == 2) {
        const std::string_view mode(argv[1]);
        if (mode == "--fail-record") actual_heap_failure_preserves_owners();
        else if (mode == "--record-only") ordinary_registration_allocates_only_its_record();
        else return 2;
        return 0;
    }
    assert(argc == 1);
    registration_failure_preserves_owners();
    transfer_matrix();
    std_swap_matches_member_swap();
    many_owners_and_reused_addresses();
    independent_threads();
}

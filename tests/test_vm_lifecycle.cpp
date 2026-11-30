// Each --exit-* invocation is a separate CTest process: failures in static
// destructors must fail the test even when main() already returned success.
#include <cassert>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>

#include "../xbuffer.hpp"

using namespace xbuffer;

// Intentionally unregistered. Local root identity must preserve the historical
// const view without changing registered schema/hash rules.
struct LifecycleRoot { std::int64_t value{}; };
struct DifferentLifecycleRoot { std::int64_t value{}; };
XBUFFER_RECORD_DERIVED(LifecycleRoot, (), value)
XBUFFER_RECORD_DERIVED(DifferentLifecycleRoot, (), value)

namespace {

XUntypedBuffer global_first;
XUntypedBuffer global_second;

XUntypedBuffer make_buffer(std::int64_t value) {
    // VM storage: these checks rely on grow() keeping the address.
    auto buffer = XUntypedBuffer::create<LifecycleRoot>(4096,
        XUntypedBuffer::maximum_capacity(XBufferCore::DEFAULT_MAXIMUM_CAPACITY).with_storage(XStorage::Pinned));
    buffer.root<LifecycleRoot>().value = value;
    return buffer;
}

struct ShutdownTransfers {
    bool enabled = false;

    ~ShutdownTransfers() {
        if (!enabled) return;
        // Both globals outlive this object. The registry was first used in
        // main(), so an ordinary function-static mutex is already destroyed.
        global_first.swap(global_second);
        assert(global_first.root<const LifecycleRoot>().value == 22);
        assert(global_second.root<const LifecycleRoot>().value == 11);
        XUntypedBuffer local(std::move(global_first));
        assert(global_first.get_size() == 0);
        static_cast<XBufferCore&>(global_first) =
            std::move(static_cast<XBufferCore&>(global_second));
        assert(global_first.root<const LifecycleRoot>().value == 11 && global_second.get_size() == 0);
        global_second = std::move(local);
        assert(global_second.root<const LifecycleRoot>().value == 22);
        auto alloc = global_second.allocator<std::int64_t>();
        // V2: allocation resolves the owner from the host page before the
        // payload; after the shutdown transfers it names global_second.
        assert(XBufferCore::owner_from_arena_noexcept(alloc.arena()) == &global_second);
        auto* value = alloc.allocate(1);
        *value = 77;
        assert(*value == 77);
        alloc.deallocate(value, 1);
    }
} shutdown_transfers;

XUntypedBuffer& function_static_buffer() {
    static XUntypedBuffer buffer;
    return buffer;
}

// The const view of a locally constructed root.
static_assert(std::is_same_v<decltype(std::declval<XUntypedBuffer&>().root<const LifecycleRoot>()),
                             const LifecycleRoot&>);

void expect_root(XUntypedBuffer& buffer, const LifecycleRoot* root, std::int64_t value) {
    assert(&buffer.root<const LifecycleRoot>() == root);
    assert(buffer.root<const LifecycleRoot>().value == value);
    assert(buffer.unsafe_root<const LifecycleRoot>().value == value);
}

void const_roots_grow_and_save() {
    auto buffer = make_buffer(123);
    auto* root = &buffer.root<LifecycleRoot>();
    auto* base = buffer.get_address();
    const auto epoch = buffer.epoch();
    expect_root(buffer, root, 123);
    assert(buffer.grow(buffer.accessible_bytes() + 1));
    assert(buffer.get_address() == base && buffer.epoch() == epoch);
    expect_root(buffer, root, 123);
    const auto saved = buffer.save();
    assert(!saved.empty());
    assert(buffer.get_address() == base && buffer.epoch() == epoch);
    expect_root(buffer, root, 123);
    assert(buffer.grow(65536));
    expect_root(buffer, root, 123);
}

void roots_follow_replacements(bool through_core) {
    auto first = make_buffer(11);
    auto second = make_buffer(22);
    auto swap_buffers = [&] {
        if (through_core) static_cast<XBufferCore&>(first).swap(second);
        else first.swap(second);
    };
    auto assign_first = [&](XUntypedBuffer&& replacement) {
        if (through_core)
            static_cast<XBufferCore&>(first) =
                std::move(static_cast<XBufferCore&>(replacement));
        else first = std::move(replacement);
    };

    // The content moves with the storage across swaps and assignments.
    swap_buffers();
    expect_root(first, &first.root<LifecycleRoot>(), 22);
    expect_root(second, &second.root<LifecycleRoot>(), 11);
    assign_first(make_buffer(33));
    expect_root(first, &first.root<LifecycleRoot>(), 33);

    second = XUntypedBuffer::create<DifferentLifecycleRoot>(4096);
    second.root<DifferentLifecycleRoot>().value = 44;
    swap_buffers();
    assert(first.root<const DifferentLifecycleRoot>().value == 44);
    expect_root(second, &second.root<LifecycleRoot>(), 33);
    swap_buffers();
    expect_root(first, &first.root<LifecycleRoot>(), 33);
    assert(second.root<const DifferentLifecycleRoot>().value == 44);
    assign_first(std::move(second));
    assert(first.root<const DifferentLifecycleRoot>().value == 44);

    assign_first(make_buffer(55));
    expect_root(first, &first.root<LifecycleRoot>(), 55);
    const auto raw_bytes = first.save();
    assign_first(XUntypedBuffer::load_unverified(raw_bytes));
    // Trusted entry points intentionally remain available for raw payloads.
    assert(first.unsafe_root<const LifecycleRoot>().value == 55);
    bool rejected = false;
    try { (void)first.root<const LifecycleRoot>(); }
    catch (const XException&) { rejected = true; }
    assert(rejected);
    assign_first(XUntypedBuffer::create<DifferentLifecycleRoot>(4096));
    assert(first.root<const DifferentLifecycleRoot>().value == 0);

    assign_first(make_buffer(66));
    expect_root(first, &first.root<LifecycleRoot>(), 66);
    XUntypedBuffer moved(std::move(first));
    assert(first.get_size() == 0);
    expect_root(moved, &moved.root<LifecycleRoot>(), 66);
    assign_first(std::move(moved));
    assert(moved.get_size() == 0);
    expect_root(first, &first.root<LifecycleRoot>(), 66);
    assign_first(XUntypedBuffer{});
    assert(first.get_size() == 0);
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2) {
        const std::string_view mode(argv[1]);
        if (mode == "--exit-empty-globals") return 0;
        if (mode == "--exit-global-assigned") {
            global_first = make_buffer(11);
            return 0;
        }
        if (mode == "--exit-static-before-registry") {
            auto& buffer = function_static_buffer();
            buffer = make_buffer(11);
            return 0;
        }
        if (mode == "--exit-static-after-registry") {
            global_first = make_buffer(11);
            function_static_buffer() = make_buffer(22);
            return 0;
        }
        if (mode == "--exit-shutdown-transfers") {
            global_first = make_buffer(11);
            global_second = make_buffer(22);
            shutdown_transfers.enabled = true;
            return 0;
        }
        return 2;
    }
    assert(argc == 1);
    const_roots_grow_and_save();
    roots_follow_replacements(false);
    roots_follow_replacements(true);
}

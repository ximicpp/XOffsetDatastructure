// ============================================================================
// Test: XUntypedBuffer API (Single-Object Model)
// Purpose: Test the simplified single-root-object API:
//   make<T>(), root<T>(), has_root<T>(), handle<T>(),
//   make_handle<T>(), stats(), save(), load()
// ============================================================================

#include <iostream>
#include <cassert>
#include <string>
#include "test_allocator_ctors.hpp"

using namespace xbuffer;

struct TestData {
#if XBUFFER_TEST_ALLOCATOR_CTORS
    template <typename Allocator>
    TestData(Allocator alloc) : name(alloc), items(alloc) {}
#endif
    
    int32_t id = 0;
    int32_t score = 0;
    XString name;
    XVector<int32_t> items;
};
#if !XBUFFER_TEST_ALLOCATOR_CTORS
XBUFFER_RECORD_DERIVED(TestData, (), id, score, name, items)
#endif

XBUFFER_REGISTER_SCHEMA_NAME(TestData, "test.TestData")

// ============================================================================
// Test 1: make<T>() + root<T>() + has_root<T>()
// ============================================================================
bool test_make_and_root() {
    std::cout << "\n[TEST] make<T>() + root<T>() + has_root<T>()\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf(4096);

    // Before make
    assert(!xbuf.has_root<TestData>());
    std::cout << "  has_root before make: false ... [OK]\n";

    // make
    auto* obj = xbuf.make<TestData>();
    assert(obj != nullptr);
    obj->id = 42;
    obj->name = "Test";
    std::cout << "  make<TestData>() ... [OK]\n";

    // has_root + root
    assert(xbuf.has_root<TestData>());
    auto& r = xbuf.root<TestData>();
    assert(r.id == 42);
    assert(std::string(r.name.c_str()) == "Test");
    std::cout << "  root<TestData>() matches ... [OK]\n";

    return true;
}

// ============================================================================
// Test 2: Serialization round-trip
// ============================================================================
bool test_serialization() {
    std::cout << "\n[TEST] save / load_unverified\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf(4096);
    auto* obj = xbuf.make<TestData>();
    obj->id = 99;
    obj->score = 1000;
    obj->name = "Serialized";
    obj->items.push_back(10);
    obj->items.push_back(20);

    std::string data = xbuf.save();
    std::cout << "  Serialized: " << data.size() << " bytes ... [OK]\n";

    XUntypedBuffer loaded = XUntypedBuffer::load_unverified(data);
    assert(loaded.unsafe_has_root<TestData>());
    auto& r = loaded.unsafe_root<TestData>();
    assert(r.id == 99);
    assert(r.score == 1000);
    assert(std::string(r.name.c_str()) == "Serialized");
    assert(r.items.size() == 2);
    assert(r.items[0] == 10);
    assert(r.items[1] == 20);
    std::cout << "  load round-trip ... [OK]\n";

    return true;
}

// ============================================================================
// Test 3: stats()
// ============================================================================
bool test_stats() {
    std::cout << "\n[TEST] stats()\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf(4096);
    auto* obj = xbuf.make<TestData>();
    obj->name = "StatsTest";

    auto s = xbuf.stats();
    assert(s.total_size == 4096);
    assert(s.used_size > 0);
    assert(s.free_size > 0);
    assert(s.used_size + s.free_size == s.total_size);
    std::cout << "  total=" << s.total_size
              << " used=" << s.used_size
              << " free=" << s.free_size
              << " (" << s.usage_percent() << "%) ... [OK]\n";

    return true;
}

// ============================================================================
// Test 4: allocator<T>()
// ============================================================================
bool test_allocator() {
    std::cout << "\n[TEST] allocator<T>()\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf(4096);
    auto* obj = xbuf.make<TestData>();

    auto alloc = xbuf.allocator<int32_t>();
    // Allocator should be valid (no crash)
    (void)alloc;
    std::cout << "  allocator<int32_t>() created ... [OK]\n";

    return true;
}

// ============================================================================
// Test 5: grow() + root() re-acquire
// ============================================================================
bool test_grow_root() {
    std::cout << "\n[TEST] grow() + root() re-acquire\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf(1024);
    auto* obj = xbuf.make<TestData>();
    obj->id = 55;
    obj->name = "GrowTest";

    xbuf.grow(4096);

    auto& r = xbuf.root<TestData>();
    assert(r.id == 55);
    assert(std::string(r.name.c_str()) == "GrowTest");
    std::cout << "  root() valid after grow() ... [OK]\n";

    return true;
}

// ============================================================================
// Test 6: create<T>()
// ============================================================================
bool test_create_api() {
    std::cout << "\n[TEST] create<T>()\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf = XUntypedBuffer::create<TestData>(4096);
    assert(xbuf.has_root<TestData>());

    auto& root = xbuf.root<TestData>();
    root.id = 77;
    root.name = "Created";

    auto typed = XBuffer<TestData>::create(4096);
    typed.plain_root().id = 88;
    typed.plain_root().name = "TypedCreated";

    std::string verified = typed.save_verified();
    auto loaded = XBuffer<TestData>::load(verified);
    assert(loaded.plain_root().id == 88);
    assert(std::string(loaded.plain_root().name.c_str()) == "TypedCreated");

    std::cout << "  XUntypedBuffer::create / XBuffer::create ... [OK]\n";
    return true;
}

// ============================================================================
// Test 7: Explicit grow retry contract
// ============================================================================
bool test_explicit_grow_retry_contract() {
    std::cout << "\n[TEST] explicit grow() retry contract\n";
    std::cout << std::string(50, '-') << "\n";

    XUntypedBuffer xbuf(512, XUntypedBuffer::max_capacity(512));
    auto* obj = xbuf.make<TestData>();
    obj->id = 7;
    obj->name = "RetryTest";
    auto handle = xbuf.handle<TestData>();

    bool saw_bad_alloc = false;
    int attempted = 0;
    for (; attempted < 4096; ++attempted) {
        try {
            obj->items.push_back(attempted);
        } catch (const XBadAlloc&) {
            saw_bad_alloc = true;
            break;
        }
    }

    assert(saw_bad_alloc);
    std::size_t size_before_retry = handle->items.size();
    std::cout << "  mutation hit XBadAlloc at size=" << size_before_retry << " ... [OK]\n";

    bool grew = xbuf.grow(4096);
    assert(grew);

    auto& reacquired = xbuf.root<TestData>();
    for (int i = 0; i < 32; ++i) {
        reacquired.items.push_back(100000 + i);
    }

    assert(reacquired.id == 7);
    assert(std::string(reacquired.name.c_str()) == "RetryTest");
    assert(reacquired.items.size() == size_before_retry + 32);
    assert(handle->items.size() == size_before_retry + 32);
    assert(handle->items.back() == 100031);
    std::cout << "  grow() + root()/XHandle retry ... [OK]\n";

    return true;
}

int main() {
    std::cout << "=== XUntypedBuffer API Tests (Single-Object Model) ===\n";

    bool all_passed = true;
    all_passed &= test_make_and_root();
    all_passed &= test_serialization();
    all_passed &= test_stats();
    all_passed &= test_allocator();
    all_passed &= test_grow_root();
    all_passed &= test_create_api();
    all_passed &= test_explicit_grow_retry_contract();

    std::cout << "\n";
    if (all_passed) {
        std::cout << "[PASS] All XUntypedBuffer API tests passed!\n";
        return 0;
    } else {
        std::cout << "[FAIL] Some tests failed!\n";
        return 1;
    }
}

// ============================================================================
// Test: Nested Structures
// Purpose: Test nested objects and complex hierarchies
// ============================================================================

#include <iostream>
#include <cassert>
#include "test_allocator_ctors.hpp"

using namespace xbuffer;

struct InnerObject {
#if XBUFFER_TEST_ALLOCATOR_CTORS
    using allocator_type = XAllocator;

    // Primary allocator constructor.
    // Constrained to reject allocator_arg_t so that scoped_allocator_adaptor's
    // prefix-mode detection (allocator_arg, alloc, args...) does not match
    // this single-arg template, which would cause a hard error.
    template <typename Allocator>
        requires (!std::is_same_v<std::decay_t<Allocator>, std::allocator_arg_t>)
    InnerObject(Allocator allocator) : id(0), data(allocator) {}

    // Move + allocator constructor (required by uses_allocator protocol
    // when scoped_allocator_adaptor needs to move-construct elements
    // during vector reallocation).
    template <typename Allocator>
    InnerObject(InnerObject&& other, Allocator allocator)
        : id(other.id), data(std::move(other.data), allocator) {}
#endif

    int id;
    XVector<int> data;
};

struct MiddleObject {
#if XBUFFER_TEST_ALLOCATOR_CTORS
    template <typename Allocator>
    MiddleObject(Allocator allocator) 
        : name(allocator), inner(allocator) {}
#endif
    
    XString name;
    InnerObject inner;
};

struct OuterObject {
#if XBUFFER_TEST_ALLOCATOR_CTORS
    template <typename Allocator>
    OuterObject(Allocator allocator) 
        : title(allocator), middle(allocator), innerList(allocator) {}
#endif
    
    XString title;
    MiddleObject middle;
    XVector<InnerObject> innerList;
};
#if !XBUFFER_TEST_ALLOCATOR_CTORS
XBUFFER_RECORD_DERIVED(MiddleObject, (), name, inner)
#endif
#if !XBUFFER_TEST_ALLOCATOR_CTORS
XBUFFER_RECORD_DERIVED(InnerObject, (), id, data)
#endif
#if !XBUFFER_TEST_ALLOCATOR_CTORS
XBUFFER_RECORD_DERIVED(OuterObject, (), title, middle, innerList)
#endif

bool test_nested_structures() {
    std::cout << "\n[TEST] Nested Structures\n";
    std::cout << std::string(50, '-') << "\n";
    
    XUntypedBuffer xbuf(8192);
    auto* obj = xbuf.make<OuterObject>();
    
    // Test 1: Initialize nested structure
    std::cout << "Test 1: Initialize nested objects... ";
    obj->title = "OuterTitle";
    obj->middle.name = "MiddleName";
    obj->middle.inner.id = 42;
    for (int i = 0; i < 10; ++i) {
        obj->middle.inner.data.push_back(i * 2);
    }
    std::cout << "[OK]\n";
    
    // Test 2: Verify nested data
    std::cout << "Test 2: Verify nested data... ";
    assert(obj->title == "OuterTitle");
    assert(obj->middle.name == "MiddleName");
    assert(obj->middle.inner.id == 42);
    assert(obj->middle.inner.data.size() == 10);
    assert(obj->middle.inner.data[5] == 10);
    std::cout << "[OK]\n";
    
    // Test 3: Vector of nested objects
    std::cout << "Test 3: Vector of nested objects... ";
    for (int i = 0; i < 5; ++i) {
        obj->innerList.emplace_back();
        obj->innerList.back().id = i * 100;
        for (int j = 0; j < i + 1; ++j) {
            obj->innerList.back().data.push_back(j);
        }
    }
    assert(obj->innerList.size() == 5);
    assert(obj->innerList[0].data.size() == 1);
    assert(obj->innerList[4].data.size() == 5);
    assert(obj->innerList[3].id == 300);
    std::cout << "[OK]\n";
    
    // Test 4: Deep access
    std::cout << "Test 4: Deep access patterns... ";
    size_t total_elements = 0;
    for (const auto& inner : obj->innerList) {
        total_elements += inner.data.size();
    }
    assert(total_elements == 15); // 1+2+3+4+5
    std::cout << "[OK]\n";
    
    // Test 5: Persistence
    std::cout << "Test 5: Persistence of nested structures... ";
    auto buffer = xbuf.get_buffer();
    XUntypedBuffer loaded_buf(buffer.data(), buffer.size());
    auto& loaded = loaded_buf.unsafe_root<OuterObject>();
    
    assert(loaded.title == "OuterTitle");
    assert(loaded.middle.name == "MiddleName");
    assert(loaded.middle.inner.id == 42);
    assert(loaded.innerList.size() == 5);
    assert(loaded.innerList[2].data.size() == 3);
    std::cout << "[OK]\n";
    
    std::cout << "[PASS] All nested structure tests passed!\n";
    return true;
}

int main() {
    try {
        return test_nested_structures() ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] Exception: " << e.what() << "\n";
        return 1;
    }
}

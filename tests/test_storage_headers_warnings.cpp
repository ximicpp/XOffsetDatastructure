// Warning guard for the C++17 OS layer (XOffset::storage). This translation
// unit includes every header that target ships and calls the slot and page
// paths. tests/CMakeLists.txt builds it as C++17 with -Wall -Wextra
// -Wpedantic on GCC and Clang and /W3 on MSVC, warnings as errors, so a C++20
// spelling in these headers (MSVC C5051 for [[likely]], Clang
// -Wc++20-attribute-extensions, ...) fails the build instead of reaching
// C++17 users.
#include "../xoffset_version.hpp"
#include "../xoffset_config.hpp"
#include "../xoffset_error.hpp"
#include "../xoffset_slot_storage.hpp"
#include "../xoffset_virtual_memory.hpp"

#include <cstdio>
#include <cstring>
#include <string>

using namespace XOffsetDatastructure::detail;

namespace {
int failures = 0;
void need(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
} // namespace

int main() {
    const std::string bytes(3000, 'x');
    {
        // A slot owner (the destructor's slot branch).
        auto slot = VirtualMemoryStorage::for_slot(SlotGeometry::class_for(bytes.size()), 1u << 20, true);
        need(slot.is_slot(), "slot owner");
        need(slot.grow_to(bytes.size()), "grow inside the slot");
        std::memcpy(slot.data(), bytes.data(), bytes.size());
        need(slot.size() == bytes.size() && slot.data()[bytes.size() - 1] == 'x', "slot bytes");
    }
    {
        // A page owner loaded from bytes.
        auto pages = VirtualMemoryStorage::from_bytes(bytes.data(), bytes.size(), 1u << 20);
        need(!pages.empty() && pages.size() == bytes.size(), "page owner");
        need(std::memcmp(pages.data(), bytes.data(), bytes.size()) == 0, "page bytes");
    }
    need(XOFFSET_VERSION_MAJOR == 2, "version header");

    if (failures != 0) return 1;
    std::puts("test_storage_headers_warnings: passed");
    return 0;
}

// Must not compile: XBUFFER_REQUIRE_NO_PADDING on a type with interior padding.
#include "xbuffer.hpp"

#include <cstdint>

namespace pad_fail {
struct Padded { std::uint8_t tag{}; std::uint64_t value{}; };
}

XBUFFER_RECORD_DERIVED(pad_fail::Padded, (), tag, value)

XBUFFER_REQUIRE_NO_PADDING(pad_fail::Padded);

int main() { return 0; }

// Must NOT compile: the field list omits member b.
// CTest schema_describe_omitted_fail requires the diagnostic.
#include "xbuffer.hpp"
#include <cstdint>

namespace sdf { struct Neg { std::int32_t a{}; std::int32_t b{}; std::int32_t c{}; }; }
XBUFFER_RECORD(sdf::Neg, a, c)

int main() { return 0; }

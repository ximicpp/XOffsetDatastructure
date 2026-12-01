// Must NOT compile under C++26: XBUFFER_RECORD promises an ordinary record, and
// reflection sees a user-provided destructor.
// CTest schema_describe_promise_fail requires the diagnostic.
#include "xbuffer.hpp"
#include <cstdint>

namespace sdf { struct Neg { std::int32_t a{}; ~Neg() {} }; }
XBUFFER_RECORD(sdf::Neg, a)

int main() { return 0; }

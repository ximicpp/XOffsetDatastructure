// Must NOT compile: a buffer of a record with a pointer member.
// CTest schema_describe_pointer_fail requires the diagnostic.
#include "xbuffer.hpp"
#include <cstdint>

namespace sdf { struct Linked { std::int64_t id{}; Linked* next{}; }; }
XBUFFER_RECORD(sdf::Linked, id, next)

int main() {
    auto buffer = xbuffer::XBuffer<sdf::Linked>::create(1024);
    return buffer.ok() ? 0 : 1;
}

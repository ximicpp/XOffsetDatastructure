// Must NOT compile: a proxy of a record with library containers but no field
// list (field lists forced). The first error asks for XBUFFER_RECORD.
// CTest schema_describe_proxy_undescribed_fail requires the diagnostic.
#define XBUFFER_SCHEMA_BACKEND_DESCRIBE 1
#include "xbuffer.hpp"
#include <cstdint>

namespace sdf { struct Bag { std::int32_t id{}; xbuffer::XString name; }; }

int main() {
    auto buffer = xbuffer::XBuffer<sdf::Bag>::create(1024);
    return static_cast<int>(buffer.root().size());
}

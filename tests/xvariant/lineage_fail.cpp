// Must not compile (C++26, reflection backend): the lineage conversion maps
// XVariant alternatives by position, so a step that reorders two scalar
// alternatives (int32 into float) needs a hook, and the message names the
// field. The conversions that compile are in tests/test_schema_evolution.cpp.
#include "../../xoffset_evolution.hpp"

#include <cstdint>

using namespace XOffsetDatastructure;

namespace old_v { struct Msg { std::int32_t id; XVariant<std::int32_t, float> ev; }; }
namespace new_v { struct Msg { std::int32_t id; XVariant<float, std::int32_t> ev; }; }
XOFFSET_REGISTER_SCHEMA_NAME(old_v::Msg, "test.xvariant.Lineage")
XOFFSET_REGISTER_SCHEMA_NAME(new_v::Msg, "test.xvariant.Lineage")

int main() {
    TypedXBuffer<old_v::Msg> source(4096);
    (void)source.make();
    auto target = evolve<new_v::Msg>(source);
    return target.plain_root().id;
}

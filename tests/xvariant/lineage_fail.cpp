// Must not compile (C++26, reflection backend): the lineage tools do not
// convert or spell an XVariant yet, so they refuse one instead of treating it
// as a record of bytes (which would leave the index at its old offset). One
// case per build, chosen by XVARIANT_LINEAGE_FAIL_<CASE>.
#include "../../xoffset_schema_freeze.hpp"

#include <cstdint>

using namespace XOffsetDatastructure;

struct Damage { std::int32_t amount; std::int32_t source; };
struct Heal { std::int64_t amount; };
namespace old_v { struct Msg { std::int32_t id; XVariant<Damage, Heal> ev; }; }
namespace new_v { struct Msg { std::int32_t id; XVariant<Damage, Heal> ev; std::int32_t added; }; }
XOFFSET_REGISTER_SCHEMA_NAME(old_v::Msg, "test.xvariant.Lineage")
XOFFSET_REGISTER_SCHEMA_NAME(new_v::Msg, "test.xvariant.Lineage")

int main() {
#if defined(XVARIANT_LINEAGE_FAIL_EVOLVE)
    TypedXBuffer<old_v::Msg> source(4096);
    (void)source.make();
    auto target = evolve<new_v::Msg>(source);
    return target.plain_root().id;
#elif defined(XVARIANT_LINEAGE_FAIL_FREEZE)
    return detail::freeze::freeze<new_v::Msg>("v1", "lineage_v1", "lineage_v1.hpp", "lineage.lock");
#else
#error "define one XVARIANT_LINEAGE_FAIL_<CASE>"
#endif
}

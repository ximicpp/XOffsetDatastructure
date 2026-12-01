// Must not compile: XBUFFER_SCHEMA_FAMILY(Next, Base) where an XVariant's
// alternatives changed other than by appending, or its storage size changed.
// One case per build, chosen by XVARIANT_FAMILY_FAIL_<CASE>;
// tests/CMakeLists.txt checks the diagnostic. The changes that hold are in
// tests/test_xvariant.cpp.
#include "../../xbuffer.hpp"

#include <cstdint>

using namespace xbuffer;

struct Damage { std::int32_t amount{}; std::int32_t source{}; };
struct Heal { std::int64_t amount{}; };
struct Other { std::int64_t value{}; };   // Heal's layout under another name
XBUFFER_RECORD(Damage, amount, source)
XBUFFER_RECORD(Heal, amount)
XBUFFER_RECORD(Other, value)

namespace base {
using Event = XVariant<Damage, Heal, XVariantSpare<12, 8>>;
struct Root { std::uint64_t uid{}; Event ev; };
} // namespace base

namespace next {
#if defined(XVARIANT_FAMILY_FAIL_REORDER)       // the indices change meaning
using Event = XVariant<Heal, Damage, XVariantSpare<12, 8>>;
#elif defined(XVARIANT_FAMILY_FAIL_REMOVE)      // index 2 disappears
using Event = XVariant<Damage, XVariantSpare<12, 8>>;
#elif defined(XVARIANT_FAMILY_FAIL_REPLACE)     // index 2 becomes another type
using Event = XVariant<Damage, Other, XVariantSpare<12, 8>>;
#elif defined(XVARIANT_FAMILY_FAIL_STORAGE)     // the index byte moves (same size)
using Event = XVariant<Damage, Heal, XVariantSpare<13, 8>>;
#else
#error "define one XVARIANT_FAMILY_FAIL_<CASE>"
#endif
struct Root { std::uint64_t uid{}; Event ev; };
} // namespace next

XBUFFER_RECORD(base::Root, uid, ev)
XBUFFER_RECORD(next::Root, uid, ev)

XBUFFER_SCHEMA_FAMILY(next::Root, base::Root)

int main() { return 0; }

// Must NOT compile: `tag` is [[no_unique_address]] and shares storage with
// `id`. CTest ordinary_records_overlap_fail requires the diagnostic.
#include "xbuffer.hpp"
#include <cstdint>

namespace orf {
struct Tag {};
struct Overlapping {
    [[no_unique_address]] Tag tag;
    std::int64_t id{};
    xbuffer::XString name;
};
} // namespace orf

XBUFFER_ORDINARY_RECORDS(orf::Overlapping)

int main() { return 0; }

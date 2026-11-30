// describe_dump cases beyond bench/slg (checked by the describe_dump_cases
// test, and compiled under every backend by test_schema_describe):
//   - records derived from XBuffer heads still get their own line;
//   - a std::string reached through a member gets a comment, not a broken TU;
//   - overlapping [[no_unique_address]] members get a comment, not a line.
#pragma once

#include "xbuffer.hpp"

#include <cstdint>
#include <string>

namespace sdc {
    struct ExtendedString : xbuffer::XString { std::int32_t extra; };
    struct ExtendedMap : xbuffer::XMap<std::int32_t, std::int32_t> { std::int64_t version; };
    struct Named { std::string name; };
    struct DerivedNamed : Named { std::int32_t id; };
    struct CaseRoot { ExtendedString text; ExtendedMap table; DerivedNamed named; };

    struct Empty {};
    struct Overlap { std::int32_t a; [[no_unique_address]] Empty e; std::int32_t b; };
} // namespace sdc

XBUFFER_RECORD_DERIVED(sdc::ExtendedString, (xbuffer::XString), extra)
XBUFFER_RECORD_DERIVED(sdc::ExtendedMap, (xbuffer::XMap<int, int>), version)
XBUFFER_RECORD(sdc::Named, name)
XBUFFER_RECORD_DERIVED(sdc::DerivedNamed, (sdc::Named), id)
XBUFFER_RECORD(sdc::CaseRoot, text, table, named)

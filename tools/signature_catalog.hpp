#ifndef XBUFFER_SIGNATURE_CATALOG_HPP
#define XBUFFER_SIGNATURE_CATALOG_HPP

#include "signature_type_list.hpp"

#include "../xbuffer.hpp"

namespace xbuffer::signature::catalog {

enum class WireState : std::uint32_t {
    offline = 0,
    online = 1,
    archived = 2,
};

struct ScalarRecord {
    std::int32_t id{0};
    std::uint64_t ticks{0};
    double score{0.0};
};

struct NestedValue {
    template <typename Alloc>
    explicit NestedValue(const Alloc& alloc)
        : name(alloc), tags(alloc) {}

    std::int32_t id{0};
    xbuffer::XString name;
    xbuffer::XVector<std::uint16_t> tags;
};

struct WireCatalogRoot {
    template <typename Alloc>
    explicit WireCatalogRoot(const Alloc& alloc)
        : title(alloc),
          payload(alloc),
          values(alloc),
          nested(alloc),
          ids(alloc),
          by_id(alloc),
          name_to_id(alloc) {}

    WireState state{WireState::offline};
    std::int32_t matrix[2][3] = {};
    xbuffer::XString title;
    xbuffer::XBlob payload;
    xbuffer::XVector<std::int32_t> values;
    xbuffer::XVector<NestedValue> nested;
    xbuffer::XSet<std::int32_t> ids;
    xbuffer::XMap<std::int32_t, NestedValue> by_id;
    xbuffer::XMap<xbuffer::XString, std::int32_t> name_to_id;
};

// Optional values in place (XOptional): a plain record, a scalar, a string
// and a vector of optionals.
struct OptionalRecord {
    xbuffer::XOptional<ScalarRecord> stats;
    std::int32_t id{0};
    xbuffer::XOptional<std::int32_t> level;
    xbuffer::XOptional<xbuffer::XString> title;
    xbuffer::XVector<xbuffer::XOptional<std::int64_t>> history;
};

// One of several plain alternatives in place (XVariant): a record, a
// scalar, an enum, a reserve, and a vector and an optional of variants.
enum class VariantKind : std::uint8_t { none = 0, small = 1, large = 2 };
struct VariantRecord {
    std::int64_t seq{0};
    xbuffer::XVariant<ScalarRecord, std::int32_t, VariantKind, xbuffer::XVariantSpare<24, 8>> event;
    xbuffer::XVector<xbuffer::XVariant<std::int16_t, double>> log;
    xbuffer::XOptional<xbuffer::XVariant<std::uint8_t, std::int64_t>> last;
};

} // namespace xbuffer::signature::catalog

namespace xbuffer::signature {

template <class Exporter>
void add_exported_types(Exporter& exporter) {
    #define XBUFFER_ADD_TYPE(Type, Name) \
        exporter.template add_relocatable<Type>(Name);
    XBUFFER_SIGNATURE_TYPE_LIST(XBUFFER_ADD_TYPE)
    #undef XBUFFER_ADD_TYPE
}

template <class Visitor>
void visit_exported_types(Visitor&& visitor) {
    #define XBUFFER_VISIT_TYPE(Type, Name) \
        visitor.template operator()<Type>(Name);
    XBUFFER_SIGNATURE_TYPE_LIST(XBUFFER_VISIT_TYPE)
    #undef XBUFFER_VISIT_TYPE
}

} // namespace xbuffer::signature

#endif // XBUFFER_SIGNATURE_CATALOG_HPP

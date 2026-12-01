// Schema shared by test_schema_pin and the compile-fail pin_mismatch check.
#ifndef XBUFFER_TEST_PIN_SCHEMA_HPP
#define XBUFFER_TEST_PIN_SCHEMA_HPP

#include "xbuffer.hpp"

#include <cstdint>

namespace pin {
enum class Kind : std::uint8_t { a, b, c };
struct Inner {
    std::uint32_t id{};
    bool active{};
    xbuffer::XString name;
};
struct Root {
    std::uint64_t epoch{};
    xbuffer::XString title;
    xbuffer::XVector<Inner> items;
    xbuffer::XSet<std::int32_t> keys;
    xbuffer::XMap<xbuffer::XString, std::uint64_t> attrs;
    Kind kinds[3]{};
    double weight{};
    std::int16_t level{};
};
} // namespace pin
XBUFFER_RECORD_DERIVED(pin::Inner, (), id, active, name)
XBUFFER_RECORD_DERIVED(pin::Root, (), epoch, title, items, keys, attrs, kinds, weight, level)

XBUFFER_REGISTER_SCHEMA_NAME(pin::Root, "test.schema_pin.root")

#endif

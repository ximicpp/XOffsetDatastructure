#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#ifdef XBUFFER_CONSUMER_FULL
#include <xbuffer.hpp>
using namespace xbuffer;
struct ConsumerRoot { std::uint64_t marker; XVector<std::uint32_t> values; XString text; };
// The field list: needed by the C++20 / C++23 builds, checked against reflection in C++26.
XBUFFER_RECORD(ConsumerRoot, marker, values, text)
XBUFFER_REGISTER_SCHEMA_NAME(ConsumerRoot, "package.consumer.v1")
using Owner = XBuffer<ConsumerRoot>;
using Pool = XBufferPool;
#else
#include <xbuffer_virtual_memory.hpp>
using Owner = xbuffer::detail::VirtualMemoryStorage;
using Pool = xbuffer::detail::VmStoragePool;
#endif
constexpr std::size_t capacity = 1024 * 1024;
Owner make_owner(const Pool& pool);
void mutate_owner(Owner& owner);
void validate_owner(Owner& owner);
void hold_until_exit(Owner owner);

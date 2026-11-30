#ifndef XBUFFER_HPP
#define XBUFFER_HPP

// XBuffer: records that live in one relocatable arena and go on the wire
// as they are. This header includes the whole library in dependency order;
// include it rather than one of its parts. Start with docs/GETTING_STARTED.md;
// the API is in docs/USER_GUIDE.md.

#include "xbuffer_arena.hpp"
#include "xbuffer_containers.hpp"
#include "xbuffer_wire.hpp"
#include "xbuffer_schema_hash.hpp"
#include "xbuffer_buffer.hpp"
#include "xbuffer_compactor.hpp"
#include "xbuffer_registration.hpp"
#include "xbuffer_schema_family.hpp"

#include "xbuffer_verified_paths.hpp"
#include "xbuffer_core_lifetime.hpp"
#include "xbuffer_delta.hpp"

#endif

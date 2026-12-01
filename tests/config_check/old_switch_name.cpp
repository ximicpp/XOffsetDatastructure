// Must not compile: a documented switch defined under its name from before 2.0.0
// (XOFFSET_*, when the library was XOffsetDatastructure). xbuffer_config.hpp stops the
// build instead of ignoring the switch.
#define XOFFSET_CHECK_UPLINK 0
#include "xbuffer.hpp"

int main() { return 0; }

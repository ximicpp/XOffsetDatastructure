// Unit 1 of config_check_version_fail: the save unit of config_check built
// as if against another XOffset release, the next prerelease (or a stable
// release) of the same MAJOR.MINOR.PATCH, so only the prerelease differs, as
// when two previews end up in one program. Test-only: it includes the real
// xoffset_version.hpp (which defines its include guard) and redefines two of
// its macros before the library sees them; this is not a supported way to set
// the version.
#include "../../xoffset_version.hpp"

#undef XOFFSET_DETAIL_VERSION_PRERELEASE_CODE
#define XOFFSET_DETAIL_VERSION_PRERELEASE_CODE 9000001
#undef XOFFSET_VERSION_STRING
#define XOFFSET_VERSION_STRING "0.0.0-other.version"

#include "save.cpp"

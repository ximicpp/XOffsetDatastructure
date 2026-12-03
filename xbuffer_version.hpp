// The library version as macros: the value of the XBUFFER_VERSION file of this
// tree, which stays the only source of truth. CMake configure, the meta step
// of tools/local_validate.sh and tools/prepare_release.py refuse a tree whose
// header disagrees with the file; a release commit changes both together
// (docs/RELEASING.md). C++17 and C; includes nothing.
//
//   XBUFFER_VERSION_MAJOR, _MINOR, _PATCH   integers
//   XBUFFER_VERSION_PRERELEASE              ""; a prerelease names its identifier,
//                                           such as "rc.1" for 2.1.0-rc.1
//   XBUFFER_VERSION_STRING                  "2.0.0"
//   XBUFFER_VERSION_AT_LEAST(major, minor, patch)
//       compares major.minor.patch only: a prerelease of X.Y.Z answers like
//       X.Y.Z (2.1.0-rc.1 is "at least 2.1.0")
//
// The configuration check of xbuffer_config.hpp includes the version, so a
// program whose translation units see different XBuffer versions is refused.
#ifndef XBUFFER_VERSION_HPP
#define XBUFFER_VERSION_HPP

#define XBUFFER_VERSION_MAJOR 2
#define XBUFFER_VERSION_MINOR 0
#define XBUFFER_VERSION_PATCH 0
#define XBUFFER_VERSION_PRERELEASE ""
#define XBUFFER_VERSION_STRING "2.0.0"

#define XBUFFER_VERSION_AT_LEAST(major, minor, patch)                          \
    (XBUFFER_VERSION_MAJOR > (major) ||                                        \
     (XBUFFER_VERSION_MAJOR == (major) &&                                      \
      (XBUFFER_VERSION_MINOR > (minor) ||                                      \
       (XBUFFER_VERSION_MINOR == (minor) && XBUFFER_VERSION_PATCH >= (patch)))))

// Detail, for the configuration check: the prerelease as one integer, kind
// times 1000000 plus its number (alpha 1, beta 2, preview 3, rc 4, stable 9),
// so a stable release sorts above its prereleases.
#define XBUFFER_DETAIL_VERSION_PRERELEASE_CODE 9000000

#endif // XBUFFER_VERSION_HPP

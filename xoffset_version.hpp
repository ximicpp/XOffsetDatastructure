// The library version as macros: the value of the XOFFSET_VERSION file of this
// tree, which stays the only source of truth. CMake configure, the meta step
// of tools/local_validate.sh and tools/prepare_release.py refuse a tree whose
// header disagrees with the file; a release commit changes both together
// (docs/RELEASING.md). C++17 and C; includes nothing.
//
//   XOFFSET_VERSION_MAJOR, _MINOR, _PATCH   integers
//   XOFFSET_VERSION_PRERELEASE              "readiness.6"; "" for a stable release
//   XOFFSET_VERSION_STRING                  "2.0.0-readiness.6"
//   XOFFSET_VERSION_AT_LEAST(major, minor, patch)
//       compares major.minor.patch only: a prerelease of X.Y.Z answers like
//       X.Y.Z (2.0.0-readiness.6 is "at least 2.0.0")
//
// The configuration check of xoffset_config.hpp includes the version, so a
// program whose translation units see different XOffset versions is refused.
#ifndef X_OFFSET_VERSION_HPP
#define X_OFFSET_VERSION_HPP

#define XOFFSET_VERSION_MAJOR 2
#define XOFFSET_VERSION_MINOR 0
#define XOFFSET_VERSION_PATCH 0
#define XOFFSET_VERSION_PRERELEASE "readiness.6"
#define XOFFSET_VERSION_STRING "2.0.0-readiness.6"

#define XOFFSET_VERSION_AT_LEAST(major, minor, patch)                          \
    (XOFFSET_VERSION_MAJOR > (major) ||                                        \
     (XOFFSET_VERSION_MAJOR == (major) &&                                      \
      (XOFFSET_VERSION_MINOR > (minor) ||                                      \
       (XOFFSET_VERSION_MINOR == (minor) && XOFFSET_VERSION_PATCH >= (patch)))))

// Detail, for the configuration check: the prerelease as one integer, kind
// times 1000000 plus its number (alpha 1, beta 2, preview 3, rc 4, readiness 5, stable 9),
// so a stable release sorts above its prereleases.
#define XOFFSET_DETAIL_VERSION_PRERELEASE_CODE 5000006

#endif // X_OFFSET_VERSION_HPP

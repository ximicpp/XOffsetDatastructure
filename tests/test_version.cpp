// xoffset_version.hpp: the macros agree with each other and with the version
// CMake read from XOFFSET_VERSION (passed in as XOFFSET_TEST_CMAKE_VERSION_*),
// and XOFFSET_VERSION_AT_LEAST compares MAJOR.MINOR.PATCH only. Compile-time
// checks first; the program reports what it saw.
#include "../xoffsetdatastructure.hpp"

#include <cstdio>
#include <cstring>
#include <string>

#if !defined(XOFFSET_TEST_CMAKE_VERSION_FULL) || !defined(XOFFSET_TEST_CMAKE_VERSION_MAJOR) || \
    !defined(XOFFSET_TEST_CMAKE_VERSION_MINOR) || !defined(XOFFSET_TEST_CMAKE_VERSION_PATCH) || \
    !defined(XOFFSET_TEST_CMAKE_VERSION_PRERELEASE)
#error "tests/CMakeLists.txt passes the CMake version as XOFFSET_TEST_CMAKE_VERSION_*"
#endif

// The library headers carry the version without any CMake help.
static_assert(XOFFSET_VERSION_MAJOR == XOFFSET_TEST_CMAKE_VERSION_MAJOR, "major differs from XOFFSET_VERSION");
static_assert(XOFFSET_VERSION_MINOR == XOFFSET_TEST_CMAKE_VERSION_MINOR, "minor differs from XOFFSET_VERSION");
static_assert(XOFFSET_VERSION_PATCH == XOFFSET_TEST_CMAKE_VERSION_PATCH, "patch differs from XOFFSET_VERSION");

// The preprocessor can use every integer macro.
#if XOFFSET_VERSION_MAJOR < 2
#error "XOFFSET_VERSION_MAJOR is not a preprocessor integer"
#endif
#if !XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR, XOFFSET_VERSION_PATCH)
#error "XOFFSET_VERSION_AT_LEAST of the version itself is false"
#endif
#if XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR, XOFFSET_VERSION_PATCH + 1)
#error "XOFFSET_VERSION_AT_LEAST of the next patch is true"
#endif

// Truth table around the version (major.minor.patch only; the prerelease
// does not take part).
static_assert(XOFFSET_VERSION_AT_LEAST(0, 0, 0), "");
static_assert(XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR - 1, 99, 99), "an older major");
static_assert(XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR, XOFFSET_VERSION_PATCH), "itself");
static_assert(!XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR + 1, 0, 0), "a newer major");
static_assert(!XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR + 1, 0), "a newer minor");
static_assert(!XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR, XOFFSET_VERSION_PATCH + 1),
              "a newer patch");
#if XOFFSET_VERSION_PATCH > 0
static_assert(XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR, XOFFSET_VERSION_PATCH - 1),
              "an older patch");
#endif
#if XOFFSET_VERSION_MINOR > 0
static_assert(XOFFSET_VERSION_AT_LEAST(XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR - 1, 99), "an older minor");
#endif
static_assert(XOFFSET_VERSION_AT_LEAST(2, 0, 0), "this library is 2.x or later");

// The prerelease code: kind * 1000000 + number; stable is 9000000.
static_assert(XOFFSET_DETAIL_VERSION_PRERELEASE_CODE >= 1000000 && XOFFSET_DETAIL_VERSION_PRERELEASE_CODE <= 9000000,
              "prerelease code out of range");
static_assert((XOFFSET_DETAIL_VERSION_PRERELEASE_CODE == 9000000) == (sizeof(XOFFSET_VERSION_PRERELEASE) == 1),
              "stable code 9000000 exactly when the prerelease is empty");

namespace {
int failures = 0;
void need(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    const std::string full = XOFFSET_VERSION_STRING;
    const std::string prerelease = XOFFSET_VERSION_PRERELEASE;
    need(full == XOFFSET_TEST_CMAKE_VERSION_FULL, "XOFFSET_VERSION_STRING equals the XOFFSET_VERSION file");
    need(prerelease == XOFFSET_TEST_CMAKE_VERSION_PRERELEASE, "XOFFSET_VERSION_PRERELEASE equals CMake's prerelease");
    const std::string numeric = std::to_string(XOFFSET_VERSION_MAJOR) + "." + std::to_string(XOFFSET_VERSION_MINOR) +
                                "." + std::to_string(XOFFSET_VERSION_PATCH);
    need(full == (prerelease.empty() ? numeric : numeric + "-" + prerelease), "STRING is MAJOR.MINOR.PATCH[-PRERELEASE]");
    // The prerelease code agrees with the prerelease text.
    const long code = XOFFSET_DETAIL_VERSION_PRERELEASE_CODE;
    if (prerelease.empty()) {
        need(code == 9000000, "stable release: code 9000000");
    } else {
        const std::size_t dot = prerelease.find('.');
        need(dot != std::string::npos, "prerelease is KIND.NUMBER");
        const std::string kind = prerelease.substr(0, dot);
        const long number = std::stol(prerelease.substr(dot + 1));
        const long kind_code = kind == "alpha" ? 1 : kind == "beta" ? 2 :
                               kind == "preview" ? 3 : kind == "rc" ? 4 : kind == "readiness" ? 5 : 0;
        need(kind_code != 0, "prerelease kind is alpha, beta, preview, rc or readiness");
        need(code == kind_code * 1000000 + number, "code = kind * 1000000 + number");
    }
    if (failures != 0) return 1;
    std::printf("test_version: %s (major %d, minor %d, patch %d, prerelease \"%s\", code %ld)\n",
                full.c_str(), XOFFSET_VERSION_MAJOR, XOFFSET_VERSION_MINOR, XOFFSET_VERSION_PATCH,
                prerelease.c_str(), code);
    return 0;
}

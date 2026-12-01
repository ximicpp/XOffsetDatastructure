// xbuffer_version.hpp: the macros agree with each other and with the version
// CMake read from XBUFFER_VERSION (passed in as XBUFFER_TEST_CMAKE_VERSION_*),
// and XBUFFER_VERSION_AT_LEAST compares MAJOR.MINOR.PATCH only. Compile-time
// checks first; the program reports what it saw.
#include "../xbuffer.hpp"

#include <cstdio>
#include <cstring>
#include <string>

#if !defined(XBUFFER_TEST_CMAKE_VERSION_FULL) || !defined(XBUFFER_TEST_CMAKE_VERSION_MAJOR) || \
    !defined(XBUFFER_TEST_CMAKE_VERSION_MINOR) || !defined(XBUFFER_TEST_CMAKE_VERSION_PATCH) || \
    !defined(XBUFFER_TEST_CMAKE_VERSION_PRERELEASE)
#error "tests/CMakeLists.txt passes the CMake version as XBUFFER_TEST_CMAKE_VERSION_*"
#endif

// The library headers carry the version without any CMake help.
static_assert(XBUFFER_VERSION_MAJOR == XBUFFER_TEST_CMAKE_VERSION_MAJOR, "major differs from XBUFFER_VERSION");
static_assert(XBUFFER_VERSION_MINOR == XBUFFER_TEST_CMAKE_VERSION_MINOR, "minor differs from XBUFFER_VERSION");
static_assert(XBUFFER_VERSION_PATCH == XBUFFER_TEST_CMAKE_VERSION_PATCH, "patch differs from XBUFFER_VERSION");

// The preprocessor can use every integer macro.
#if XBUFFER_VERSION_MAJOR < 2
#error "XBUFFER_VERSION_MAJOR is not a preprocessor integer"
#endif
#if !XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH)
#error "XBUFFER_VERSION_AT_LEAST of the version itself is false"
#endif
#if XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH + 1)
#error "XBUFFER_VERSION_AT_LEAST of the next patch is true"
#endif

// Truth table around the version (major.minor.patch only; the prerelease
// does not take part).
static_assert(XBUFFER_VERSION_AT_LEAST(0, 0, 0), "");
static_assert(XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR - 1, 99, 99), "an older major");
static_assert(XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH), "itself");
static_assert(!XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR + 1, 0, 0), "a newer major");
static_assert(!XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR + 1, 0), "a newer minor");
static_assert(!XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH + 1),
              "a newer patch");
#if XBUFFER_VERSION_PATCH > 0
static_assert(XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH - 1),
              "an older patch");
#endif
#if XBUFFER_VERSION_MINOR > 0
static_assert(XBUFFER_VERSION_AT_LEAST(XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR - 1, 99), "an older minor");
#endif
static_assert(XBUFFER_VERSION_AT_LEAST(2, 0, 0), "this library is 2.x or later");

// The prerelease code: kind * 1000000 + number; stable is 9000000.
static_assert(XBUFFER_DETAIL_VERSION_PRERELEASE_CODE >= 1000000 && XBUFFER_DETAIL_VERSION_PRERELEASE_CODE <= 9000000,
              "prerelease code out of range");
static_assert((XBUFFER_DETAIL_VERSION_PRERELEASE_CODE == 9000000) == (sizeof(XBUFFER_VERSION_PRERELEASE) == 1),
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
    const std::string full = XBUFFER_VERSION_STRING;
    const std::string prerelease = XBUFFER_VERSION_PRERELEASE;
    need(full == XBUFFER_TEST_CMAKE_VERSION_FULL, "XBUFFER_VERSION_STRING equals the XBUFFER_VERSION file");
    need(prerelease == XBUFFER_TEST_CMAKE_VERSION_PRERELEASE, "XBUFFER_VERSION_PRERELEASE equals CMake's prerelease");
    const std::string numeric = std::to_string(XBUFFER_VERSION_MAJOR) + "." + std::to_string(XBUFFER_VERSION_MINOR) +
                                "." + std::to_string(XBUFFER_VERSION_PATCH);
    need(full == (prerelease.empty() ? numeric : numeric + "-" + prerelease), "STRING is MAJOR.MINOR.PATCH[-PRERELEASE]");
    // The prerelease code agrees with the prerelease text.
    const long code = XBUFFER_DETAIL_VERSION_PRERELEASE_CODE;
    if (prerelease.empty()) {
        need(code == 9000000, "stable release: code 9000000");
    } else {
        const std::size_t dot = prerelease.find('.');
        need(dot != std::string::npos, "prerelease is KIND.NUMBER");
        const std::string kind = prerelease.substr(0, dot);
        const long number = std::stol(prerelease.substr(dot + 1));
        const long kind_code = kind == "alpha" ? 1 : kind == "beta" ? 2 : kind == "preview" ? 3 : kind == "rc" ? 4 : 0;
        need(kind_code != 0, "prerelease kind is alpha, beta, preview or rc");
        need(code == kind_code * 1000000 + number, "code = kind * 1000000 + number");
    }
    if (failures != 0) return 1;
    std::printf("test_version: %s (major %d, minor %d, patch %d, prerelease \"%s\", code %ld)\n",
                full.c_str(), XBUFFER_VERSION_MAJOR, XBUFFER_VERSION_MINOR, XBUFFER_VERSION_PATCH,
                prerelease.c_str(), code);
    return 0;
}

# XOFFSET_VERSION is the sole complete release identifier (not named VERSION:
# on case-insensitive file systems that file shadows the standard <version> header).
# It is installed as share/XOffsetDatastructure/VERSION. A release is MAJOR.MINOR.PATCH,
# a prerelease adds -(alpha|beta|preview|rc|readiness).NUMBER. Numeric CMake versions cannot express
# prerelease identity; do not infer API/ABI compatibility from this part.
file(READ "${CMAKE_CURRENT_LIST_DIR}/../XOFFSET_VERSION" XOFFSET_VERSION_FULL)
string(STRIP "${XOFFSET_VERSION_FULL}" XOFFSET_VERSION_FULL)
if(NOT XOFFSET_VERSION_FULL MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)(-(alpha|beta|preview|rc|readiness)\\.(0|[1-9][0-9]*))?$")
    message(FATAL_ERROR "XOFFSET_VERSION must be MAJOR.MINOR.PATCH with at most one prerelease identifier -(alpha|beta|preview|rc|readiness).NUMBER, without leading zeros")
endif()
set(XOFFSET_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(XOFFSET_VERSION_MINOR "${CMAKE_MATCH_2}")
set(XOFFSET_VERSION_PATCH "${CMAKE_MATCH_3}")
set(XOFFSET_VERSION_NUMERIC "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
if(CMAKE_MATCH_4)
    set(XOFFSET_VERSION_PRERELEASE "${CMAKE_MATCH_5}.${CMAKE_MATCH_6}")
    set(XOFFSET_IS_PRERELEASE TRUE)
    set(XOFFSET_VERSION_COMPATIBILITY "exact-full-version-only")
else()
    set(XOFFSET_VERSION_PRERELEASE "")
    set(XOFFSET_IS_PRERELEASE FALSE)
    set(XOFFSET_VERSION_COMPATIBILITY "same-major-version")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../XOFFSET_VERSION")

# xoffset_version.hpp carries the same value as macros for code that does not
# go through CMake; it must agree with XOFFSET_VERSION (a release commit changes
# both, docs/RELEASING.md).
get_filename_component(_xoffset_version_header "${CMAKE_CURRENT_LIST_DIR}/../xoffset_version.hpp" ABSOLUTE)
file(READ "${_xoffset_version_header}" _xoffset_version_text)
set(_xoffset_version_kind_alpha 1)
set(_xoffset_version_kind_beta 2)
set(_xoffset_version_kind_preview 3)
set(_xoffset_version_kind_rc 4)
set(_xoffset_version_kind_readiness 5)
if(CMAKE_MATCH_4)
    math(EXPR _xoffset_version_code "${_xoffset_version_kind_${CMAKE_MATCH_5}} * 1000000 + ${CMAKE_MATCH_6}")
else()
    set(_xoffset_version_code 9000000)
endif()
foreach(_xoffset_pair
        "MAJOR=${XOFFSET_VERSION_MAJOR}" "MINOR=${XOFFSET_VERSION_MINOR}" "PATCH=${XOFFSET_VERSION_PATCH}"
        "PRERELEASE=\"${XOFFSET_VERSION_PRERELEASE}\"" "STRING=\"${XOFFSET_VERSION_FULL}\""
        "DETAIL_PRERELEASE_CODE=${_xoffset_version_code}")
    string(FIND "${_xoffset_pair}" "=" _xoffset_eq)
    string(SUBSTRING "${_xoffset_pair}" 0 ${_xoffset_eq} _xoffset_key)
    math(EXPR _xoffset_eq "${_xoffset_eq} + 1")
    string(SUBSTRING "${_xoffset_pair}" ${_xoffset_eq} -1 _xoffset_value)
    if(_xoffset_key STREQUAL "DETAIL_PRERELEASE_CODE")
        set(_xoffset_macro "XOFFSET_DETAIL_VERSION_PRERELEASE_CODE")
    else()
        set(_xoffset_macro "XOFFSET_VERSION_${_xoffset_key}")
    endif()
    string(REGEX MATCHALL "\n#define ${_xoffset_macro} [^\n]*" _xoffset_found "\n${_xoffset_version_text}")
    list(LENGTH _xoffset_found _xoffset_count)
    if(NOT _xoffset_count EQUAL 1 OR NOT _xoffset_found STREQUAL "\n#define ${_xoffset_macro} ${_xoffset_value}")
        message(FATAL_ERROR "xoffset_version.hpp disagrees with XOFFSET_VERSION (${XOFFSET_VERSION_FULL}): "
            "expected '#define ${_xoffset_macro} ${_xoffset_value}'. Update both together (docs/RELEASING.md).")
    endif()
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_xoffset_version_header}")

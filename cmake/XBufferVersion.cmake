# XBUFFER_VERSION is the sole complete release identifier (not named VERSION:
# on case-insensitive file systems that file shadows the standard <version> header).
# It is installed as share/XBuffer/VERSION. A release is MAJOR.MINOR.PATCH,
# a prerelease adds -(alpha|beta|preview|rc).NUMBER. Numeric CMake versions cannot express
# prerelease identity; do not infer API/ABI compatibility from this part.
file(READ "${CMAKE_CURRENT_LIST_DIR}/../XBUFFER_VERSION" XBUFFER_VERSION_FULL)
string(STRIP "${XBUFFER_VERSION_FULL}" XBUFFER_VERSION_FULL)
if(NOT XBUFFER_VERSION_FULL MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)(-(alpha|beta|preview|rc)\\.(0|[1-9][0-9]*))?$")
    message(FATAL_ERROR "XBUFFER_VERSION must be MAJOR.MINOR.PATCH with at most one prerelease identifier -(alpha|beta|preview|rc).NUMBER, without leading zeros")
endif()
set(XBUFFER_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(XBUFFER_VERSION_MINOR "${CMAKE_MATCH_2}")
set(XBUFFER_VERSION_PATCH "${CMAKE_MATCH_3}")
set(XBUFFER_VERSION_NUMERIC "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
if(CMAKE_MATCH_4)
    set(XBUFFER_VERSION_PRERELEASE "${CMAKE_MATCH_5}.${CMAKE_MATCH_6}")
    set(XBUFFER_IS_PRERELEASE TRUE)
    set(XBUFFER_VERSION_COMPATIBILITY "exact-full-version-only")
else()
    set(XBUFFER_VERSION_PRERELEASE "")
    set(XBUFFER_IS_PRERELEASE FALSE)
    set(XBUFFER_VERSION_COMPATIBILITY "same-major-version")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../XBUFFER_VERSION")

# xbuffer_version.hpp carries the same value as macros for code that does not
# go through CMake; it must agree with XBUFFER_VERSION (a release commit changes
# both, docs/RELEASING.md).
get_filename_component(_xbuffer_version_header "${CMAKE_CURRENT_LIST_DIR}/../xbuffer_version.hpp" ABSOLUTE)
file(READ "${_xbuffer_version_header}" _xbuffer_version_text)
set(_xbuffer_version_kind_alpha 1)
set(_xbuffer_version_kind_beta 2)
set(_xbuffer_version_kind_preview 3)
set(_xbuffer_version_kind_rc 4)
if(CMAKE_MATCH_4)
    math(EXPR _xbuffer_version_code "${_xbuffer_version_kind_${CMAKE_MATCH_5}} * 1000000 + ${CMAKE_MATCH_6}")
else()
    set(_xbuffer_version_code 9000000)
endif()
foreach(_xbuffer_pair
        "MAJOR=${XBUFFER_VERSION_MAJOR}" "MINOR=${XBUFFER_VERSION_MINOR}" "PATCH=${XBUFFER_VERSION_PATCH}"
        "PRERELEASE=\"${XBUFFER_VERSION_PRERELEASE}\"" "STRING=\"${XBUFFER_VERSION_FULL}\""
        "DETAIL_PRERELEASE_CODE=${_xbuffer_version_code}")
    string(FIND "${_xbuffer_pair}" "=" _xbuffer_eq)
    string(SUBSTRING "${_xbuffer_pair}" 0 ${_xbuffer_eq} _xbuffer_key)
    math(EXPR _xbuffer_eq "${_xbuffer_eq} + 1")
    string(SUBSTRING "${_xbuffer_pair}" ${_xbuffer_eq} -1 _xbuffer_value)
    if(_xbuffer_key STREQUAL "DETAIL_PRERELEASE_CODE")
        set(_xbuffer_macro "XBUFFER_DETAIL_VERSION_PRERELEASE_CODE")
    else()
        set(_xbuffer_macro "XBUFFER_VERSION_${_xbuffer_key}")
    endif()
    string(REGEX MATCHALL "\n#define ${_xbuffer_macro} [^\n]*" _xbuffer_found "\n${_xbuffer_version_text}")
    list(LENGTH _xbuffer_found _xbuffer_count)
    if(NOT _xbuffer_count EQUAL 1 OR NOT _xbuffer_found STREQUAL "\n#define ${_xbuffer_macro} ${_xbuffer_value}")
        message(FATAL_ERROR "xbuffer_version.hpp disagrees with XBUFFER_VERSION (${XBUFFER_VERSION_FULL}): "
            "expected '#define ${_xbuffer_macro} ${_xbuffer_value}'. Update both together (docs/RELEASING.md).")
    endif()
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_xbuffer_version_header}")

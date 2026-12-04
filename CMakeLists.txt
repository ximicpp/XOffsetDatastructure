cmake_minimum_required(VERSION 3.13)
# Renamed to XBuffer in 2.0.0 (CHANGELOG "Renamed to XBuffer"): an option or cache setting
# given under its old name XOFFSET_* would be ignored, so it stops the configure. Before
# project(), so the check needs no compiler.
foreach(xbuffer_setting STORAGE_ONLY BUILD_TESTS BUILD_TOOLS BUILD_EXAMPLES BUILD_DEMOS
        BUILD_MESH_DEMO BUILD_GAMESERVER_DEMO BUILD_TRADING_DEMO INSTALL BUILD_FUZZERS FUZZ_INJECT_CRASH
        STRESS_RELOCATE HARDENED CXX_STANDARD SCHEMA_BACKEND TEST_HOST PHONE_PROGRAMS
        ANDROID_QEMU IOS_SIM_DEVICE FUZZER_LINK_LIBS)
    if(DEFINED XOFFSET_${xbuffer_setting})
        message(FATAL_ERROR "XOFFSET_${xbuffer_setting} is the old name of XBUFFER_${xbuffer_setting}: "
            "the library is XBuffer since 2.0.0; set XBUFFER_${xbuffer_setting} instead")
    endif()
endforeach()
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/XBufferVersion.cmake")
project(XBuffer VERSION ${XBUFFER_VERSION_NUMERIC} LANGUAGES CXX)

# A dependency should contribute interface targets, not its developer programs.
set(XBUFFER_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(XBUFFER_TOP_LEVEL ON)
endif()
option(XBUFFER_STORAGE_ONLY "Configure only the independent C++17 OS layer" OFF)
option(XBUFFER_BUILD_TESTS "Build and register XBuffer tests" ${XBUFFER_TOP_LEVEL})
option(XBUFFER_BUILD_TOOLS "Build XBuffer signature and benchmark tools" ${XBUFFER_TOP_LEVEL})
option(XBUFFER_BUILD_EXAMPLES "Build XBuffer examples" ${XBUFFER_TOP_LEVEL})
option(XBUFFER_BUILD_DEMOS "Build the map state demo (demo/mapstate)" OFF)
option(XBUFFER_BUILD_MESH_DEMO "Build the device mesh demo (demo/mesh)" OFF)
option(XBUFFER_BUILD_GAMESERVER_DEMO "Build the multi-process game server demo (demo/gameserver: servers on Linux and macOS, the client also on Windows)" OFF)
option(XBUFFER_BUILD_TRADING_DEMO "Build the multi-process trading demo (demo/trading: Linux and macOS)" OFF)
option(XBUFFER_INSTALL "Generate XBuffer install/export rules" ${XBUFFER_TOP_LEVEL})
option(XBUFFER_BUILD_FUZZERS "Build libFuzzer targets (needs clang -fsanitize=fuzzer)" OFF)
option(XBUFFER_FUZZ_INJECT_CRASH "Fuzz drill builds only: inputs starting with XBUFFER-INJECT crash the fuzz harnesses" OFF)
# Growth policy stress mode (test builds only): every pin scope's end moves a
# Relocating payload and makes the old storage inaccessible; containers always
# regrow into fresh blocks and retired blocks are poisoned.
option(XBUFFER_STRESS_RELOCATE "Test builds only: force moves at pin scope exit, poison retired storage" OFF)
# Hardening (docs/V2_THREAT_MODEL.md section 4): zero vacated, freed and padding
# bytes, keep blocks retired inside edit()/read() unused until the scope ends,
# re-check the sender's own state per save. Off by default (speed first); ON
# defines XBUFFER_HARDENED=1 for every target that links XBuffer::xbuffer.
option(XBUFFER_HARDENED "Turn on every hardening switch (XBUFFER_HARDENED=1)" OFF)
# 26: P2996 reflection describes every record (no boilerplate). 20 and 23: one
# XBUFFER_RECORD line per record; no <meta>, no -freflection, no TypeLayout.
# Not given on the first configure: 26 when the toolchain has C++26 reflection,
# else 20 with a note (cmake/XBufferDefaultStandard.cmake), so a plain
# `cmake -S . -B build` works with any supported compiler.
set(xbuffer_default_cxx_standard 26)
if(NOT DEFINED XBUFFER_CXX_STANDARD AND NOT XBUFFER_STORAGE_ONLY)
    include(cmake/XBufferDefaultStandard.cmake)
    xbuffer_default_cxx_standard(xbuffer_default_cxx_standard)
endif()
set(XBUFFER_CXX_STANDARD ${xbuffer_default_cxx_standard} CACHE STRING "C++ standard of the full library targets: 20, 23 or 26")
set_property(CACHE XBUFFER_CXX_STANDARD PROPERTY STRINGS 20 23 26)
# describe: XBUFFER_RECORD field lists under every standard, also C++26 (the
# same-compiler control M26D); auto: reflection whenever the compiler has it.
set(XBUFFER_SCHEMA_BACKEND auto CACHE STRING "Schema backend of the full library: auto or describe")
set_property(CACHE XBUFFER_SCHEMA_BACKEND PROPERTY STRINGS auto describe)

if(XBUFFER_BUILD_TESTS)
    enable_testing()
endif()
# MinGW: libstdc++ as a DLL keeps its own operator new, so std::pmr and other
# library-internal allocations bypass a test's replacement operator new. Link
# the runtime statically so replacements see every allocation (project-local;
# not part of the exported interface).
if(MINGW AND XBUFFER_TOP_LEVEL)
    add_link_options(-static)
endif()
# MSVC and clang-cl: exception handling (/EHsc) and the release configurations'
# NDEBUG per target instead of in CMAKE_CXX_FLAGS[_<CONFIG>], so
# xbuffer_disable_exceptions() (/EHs-c-) and xbuffer_enable_test_assertions()
# (/UNDEBUG) do not draw cl's D9025 "overriding '/EHsc' with '/EHs-c-'".
if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    string(REGEX REPLACE "(^| )/EHsc( |$)" " " CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    add_compile_options("$<$<NOT:$<BOOL:$<TARGET_PROPERTY:XBUFFER_NO_EXCEPTIONS>>>:/EHsc>")
    foreach(config RELEASE RELWITHDEBINFO MINSIZEREL)
        string(REGEX REPLACE "(^| )[/-]DNDEBUG( |$)" " " CMAKE_CXX_FLAGS_${config} "${CMAKE_CXX_FLAGS_${config}}")
    endforeach()
    add_compile_definitions("$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>,$<NOT:$<BOOL:$<TARGET_PROPERTY:XBUFFER_TEST_ASSERTIONS>>>>:NDEBUG>")
endif()
# MSVC reads sources in the system code page unless told otherwise; the tests
# and tools are UTF-8 (a non-ASCII literal broke the build on code page 936,
# 3.2.0-rc.1 on Windows). Project-local: the public headers are ASCII and the
# exported interface does not impose a source charset on consumers.
if(MSVC)
    add_compile_options(/utf-8)
endif()
include(cmake/XBufferBuildChecks.cmake)
include(cmake/XBufferTestInventory.cmake)
include(cmake/XBufferTestHost.cmake)
if(XBUFFER_TEST_HOST)
    # the hosted program libraries link the programs' static libraries (demo)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
find_package(Threads REQUIRED)

add_library(xbuffer_storage INTERFACE)
add_library(XBuffer::storage ALIAS xbuffer_storage)
set_target_properties(xbuffer_storage PROPERTIES EXPORT_NAME storage)
target_compile_features(xbuffer_storage INTERFACE cxx_std_17)
target_link_libraries(xbuffer_storage INTERFACE Threads::Threads)
target_include_directories(xbuffer_storage INTERFACE
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>)

# This branch precedes compiler-family checks, reflection flags and dependencies.
if(NOT XBUFFER_STORAGE_ONLY)
    xbuffer_check_full_toolchain()
    get_filename_component(CLANG_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(CLANG_INSTALL_DIR "${CLANG_BIN_DIR}" DIRECTORY)

    # Build-tree convenience only. Installed consumers locate their toolchain
    # explicitly; these directories are never exported.
    # Apple clang C++20/23 builds no longer depend on system libc++ std::pmr
    # (XBUFFER_USE_PMR automatically falls back to header-only XMemoryResource
    # below macOS 14 / iOS 17). Default to macOS 12.0 if unset so projects can
    # freely target older macOS releases without hitting a std::pmr gate.
    # The C++26 build keeps the compiler's default (P2996 Clang ships its own libc++).
    # Top level only: an embedding project (FetchContent, add_subdirectory) keeps its
    # own deployment target, and the headers pick XBUFFER_USE_PMR from it (0 below
    # macOS 14 / iOS 17).
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET
       AND NOT XBUFFER_CXX_STANDARD STREQUAL "26" AND XBUFFER_TOP_LEVEL)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment version" FORCE)
    endif()
    include(cmake/XBufferDependencies.cmake)
    xbuffer_validate_dependencies()
    add_library(xbuffer_common INTERFACE)
    add_library(XBuffer::xbuffer ALIAS xbuffer_common)
    set_target_properties(xbuffer_common PROPERTIES EXPORT_NAME xbuffer)
    xbuffer_configure_full_interface(xbuffer_common)
    if(XBUFFER_STRESS_RELOCATE)
        target_compile_definitions(xbuffer_common INTERFACE XBUFFER_STRESS_RELOCATE=1)
    endif()
    if(XBUFFER_HARDENED)
        target_compile_definitions(xbuffer_common INTERFACE XBUFFER_HARDENED=1)
    endif()

    # An imported interface transfers the real settings to try_compile().
    add_library(xbuffer_probe_settings INTERFACE IMPORTED)
    xbuffer_configure_full_interface(xbuffer_probe_settings)
    if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        # try_compile() projects do not get this directory's /EHsc (see above).
        set_property(TARGET xbuffer_probe_settings APPEND PROPERTY INTERFACE_COMPILE_OPTIONS /EHsc)
    endif()
    if(XBUFFER_CXX_STANDARD STREQUAL "26")
        xbuffer_require_reflection()
    else()
        xbuffer_require_field_lists()
    endif()

    function(configure_xbuffer_target target_name)
        target_link_libraries(${target_name} PRIVATE xbuffer_common)
        set_target_properties(${target_name} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
    endfunction()

    if(XBUFFER_BUILD_EXAMPLES)
        add_subdirectory(examples)
    endif()
    if(XBUFFER_BUILD_TOOLS)
        add_subdirectory(tools)
    endif()
    if(XBUFFER_BUILD_DEMOS)
        add_subdirectory(demo/mapstate)
    endif()
    if(XBUFFER_BUILD_MESH_DEMO)
        add_subdirectory(demo/mesh)
    endif()
    if(XBUFFER_BUILD_GAMESERVER_DEMO)
        add_subdirectory(demo/gameserver)
    endif()
    if(XBUFFER_BUILD_TRADING_DEMO)
        add_subdirectory(demo/trading)
    endif()
else()
    message(STATUS "Configuring standalone C++17 OS storage layer")
endif()

include(cmake/XBufferFourPathHeaders.cmake)

if(XBUFFER_BUILD_TESTS)
    add_subdirectory(tests)
endif()
if((XBUFFER_TEST_HOST OR XBUFFER_PHONE_PROGRAMS) AND NOT XBUFFER_STORAGE_ONLY)
    add_subdirectory(tools/test_host)
endif()
if(XBUFFER_INSTALL)
    include(cmake/XBufferInstall.cmake)
endif()

add_executable(bench_compare bench_compare.cpp)
configure_xbuffer_target(bench_compare)
target_include_directories(bench_compare PRIVATE ${PROJECT_SOURCE_DIR}/tests/support)

# Exact target-matrix inventory verifier.
add_executable(check_signature_matrix check_signature_matrix.cpp)
target_compile_features(check_signature_matrix PRIVATE cxx_std_20) # designated initializers (MSVC rejects them in C++17)
target_include_directories(check_signature_matrix PRIVATE
    "${PROJECT_SOURCE_DIR}")
set_target_properties(check_signature_matrix PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
if(XBUFFER_BUILD_TESTS)
add_test(
    NAME check_signature_matrix
    COMMAND check_signature_matrix "${PROJECT_SOURCE_DIR}/tools/sigs")
set_tests_properties(check_signature_matrix PROPERTIES LABELS "tooling")
endif()

xbuffer_test_host_modules()

# Signature export and its checks use reflection and TypeLayout: C++26 with the
# reflection backend only.
if(NOT XBUFFER_CXX_STANDARD STREQUAL "26" OR XBUFFER_SCHEMA_BACKEND STREQUAL "describe")
    foreach(name export_signatures check_signature_regeneration check_compat)
        set_property(GLOBAL APPEND PROPERTY XBUFFER_CXX26_ONLY_NOT_BUILT ${name})
    endforeach()
    return()
endif()

set(XBUFFER_SIG_BASELINES
    sigs/arm64_android_clang.sig.hpp
    sigs/arm64_ios_clang.sig.hpp
    sigs/x86_64_linux_clang.sig.hpp
    sigs/x86_64_windows_clang.sig.hpp)

file(GLOB XBUFFER_SIG_BASELINES_ACTUAL
    CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
    "sigs/*.sig.hpp")
list(SORT XBUFFER_SIG_BASELINES_ACTUAL)
list(SORT XBUFFER_SIG_BASELINES)

foreach(sig_header IN LISTS XBUFFER_SIG_BASELINES)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${sig_header}")
        message(FATAL_ERROR "Missing required signature baseline: tools/${sig_header}")
    endif()
endforeach()

foreach(sig_header IN LISTS XBUFFER_SIG_BASELINES_ACTUAL)
    if(NOT sig_header IN_LIST XBUFFER_SIG_BASELINES)
        message(FATAL_ERROR
            "Unexpected signature baseline outside the target matrix: tools/${sig_header}")
    endif()
endforeach()

set(XBUFFER_CHECK_COMPAT_INCLUDES "")
set(XBUFFER_CHECK_COMPAT_ADD_PLATFORMS "")
set(XBUFFER_CHECK_COMPAT_PLATFORM_NAMES "")

foreach(sig_header IN LISTS XBUFFER_SIG_BASELINES)
    get_filename_component(sig_filename "${sig_header}" NAME)
    string(REGEX REPLACE "\\.sig\\.hpp$" "" sig_namespace "${sig_filename}")

    string(APPEND XBUFFER_CHECK_COMPAT_INCLUDES
        "#include \"tools/${sig_header}\"\n")
    string(APPEND XBUFFER_CHECK_COMPAT_ADD_PLATFORMS
        "    reporter.add_platform(::boost::typelayout::platform::${sig_namespace}::get_platform_info());\n")
    string(APPEND XBUFFER_CHECK_COMPAT_PLATFORM_NAMES
        "        \"${sig_namespace}\",\n")
endforeach()

list(LENGTH XBUFFER_SIG_BASELINES XBUFFER_CHECK_COMPAT_PLATFORM_COUNT)

configure_file(
    check_compat_baselines.hpp.in
    "${CMAKE_CURRENT_BINARY_DIR}/check_compat_baselines.hpp"
    @ONLY)

add_executable(export_signatures export_signatures.cpp)
configure_xbuffer_target(export_signatures)

if(XBUFFER_BUILD_TESTS)
add_test(
    NAME check_signature_regeneration
    COMMAND ${CMAKE_COMMAND}
        -DEXPORTER=$<TARGET_FILE:export_signatures>
        "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
        -DSOURCE_SIG_DIR=${PROJECT_SOURCE_DIR}/tools/sigs
        -DGENERATED_SIG_DIR=${PROJECT_BINARY_DIR}/generated_sigs
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_signature_regeneration.cmake)
set_tests_properties(check_signature_regeneration PROPERTIES LABELS "tooling")
endif()

# Lightweight baseline verifier: consumes committed .sig.hpp files only.
add_executable(check_compat check_compat.cpp)
target_compile_features(check_compat PRIVATE cxx_std_17)
target_include_directories(check_compat PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${PROJECT_SOURCE_DIR}")
target_include_directories(check_compat SYSTEM PRIVATE
    ${TYPELAYOUT_INCLUDE_DIRS})
set_target_properties(check_compat PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
if(XBUFFER_BUILD_TESTS)
add_test(NAME check_compat COMMAND check_compat)
set_tests_properties(check_compat PROPERTIES LABELS "tooling")
endif()

# describe_dump: prints XBUFFER_RECORD lines with reflection (C++26 only). The
# SLG instance checks that bench/slg's committed lines are its output, verbatim.
if(NOT XBUFFER_SCHEMA_BACKEND STREQUAL "describe" AND
   (NOT DEFINED XBUFFER_CXX_STANDARD OR XBUFFER_CXX_STANDARD STREQUAL "26"))
add_executable(describe_dump_slg describe_dump.cpp)
configure_xbuffer_target(describe_dump_slg)
target_include_directories(describe_dump_slg PRIVATE "${PROJECT_SOURCE_DIR}/bench/slg/include")
target_compile_definitions(describe_dump_slg PRIVATE
    "XBUFFER_DESCRIBE_DUMP_INCLUDE=\"slg/model_xbuffer.hpp\""
    "XBUFFER_DESCRIBE_DUMP_ROOTS=slg::xm::PlayerState, slg::xm::BattleMsg, slg::xm::ShardState, slg::xm::ViewSnapshot, slg::xm::D3Root, slg::xm::ViewDelta, slg::xm::PlayerPatch")
if(XBUFFER_BUILD_TESTS)
add_test(NAME describe_dump_slg
    COMMAND describe_dump_slg --check
        "${PROJECT_SOURCE_DIR}/bench/slg/include/slg/model_xbuffer.hpp")
set_tests_properties(describe_dump_slg PROPERTIES LABELS "tooling")
endif()
# Records derived from XBuffer heads, a std::string reached through a member,
# overlapping [[no_unique_address]] members.
add_executable(describe_dump_cases describe_dump.cpp)
configure_xbuffer_target(describe_dump_cases)
target_include_directories(describe_dump_cases PRIVATE "${PROJECT_SOURCE_DIR}/tests/schema_describe")
target_compile_definitions(describe_dump_cases PRIVATE
    "XBUFFER_DESCRIBE_DUMP_INCLUDE=\"dump_cases.hpp\""
    "XBUFFER_DESCRIBE_DUMP_ROOTS=sdc::CaseRoot, sdc::Overlap")
if(XBUFFER_BUILD_TESTS)
add_test(NAME describe_dump_cases
    COMMAND describe_dump_cases --check
        "${PROJECT_SOURCE_DIR}/tests/schema_describe/dump_cases.hpp")
set_tests_properties(describe_dump_cases PROPERTIES LABELS "tooling")
endif()
endif()

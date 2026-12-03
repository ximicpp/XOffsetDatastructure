set(XBUFFER_FOUR_PATH_TEST_PROGRAMS
    test_verified_paths
    test_stable_erase_if
    test_locator_soundness
)
foreach(program IN LISTS XBUFFER_FOUR_PATH_TEST_PROGRAMS)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${program}.cpp" OR TARGET ${program})
        message(FATAL_ERROR "Missing/duplicate explicit four-path test: ${program}")
    endif()
    add_xbuffer_test(${program} "reflection;four-paths")
endforeach()

# Apple Clang: the raw copy in stable erase must stay free of the
# non-trivial memcall warning with the warning promoted to an error.
if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND TARGET test_stable_erase_if)
    target_compile_options(test_stable_erase_if PRIVATE -Werror=nontrivial-memcall)
endif()

add_xbuffer_test(test_core_lifetime reflection)

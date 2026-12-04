# The tests' independent compaction oracle (XCompactor) lives in tests/support;
# it is not part of the library since 2.0.0.
include_directories(${PROJECT_SOURCE_DIR}/tests/support)

# Tests that ask P2996 reflection or TypeLayout themselves (std::meta in the
# test, TypeLayout signatures, member counts or safety levels, zero-boilerplate
# records), or whose records all need it (user constructors with custom
# lifetimes): built only with the C++26 reflection schema backend. The other
# builds (C++20/C++23, and C++26 with XBUFFER_SCHEMA_BACKEND=describe) list them
# in test-inventory.json as cxx26_only_not_built.
if(XBUFFER_CXX_STANDARD STREQUAL "26" AND NOT XBUFFER_SCHEMA_BACKEND STREQUAL "describe")
    set(XBUFFER_TESTS_REFLECTION ON)
else()
    set(XBUFFER_TESTS_REFLECTION OFF)
endif()
set(XBUFFER_CXX26_ONLY_TESTS
    test_admission_typelayout
    test_enum_support
    test_field_limit_fix
    test_reflection_advanced
    test_reflection_core
    test_schema_evolution
    test_schema_guard_slg_values
    test_schema_lineage
    test_subtree_copy
    test_type_safety
    test_type_signatures
    test_zero_boilerplate
)

function(xbuffer_cxx26_only name)
    set_property(GLOBAL APPEND PROPERTY XBUFFER_CXX26_ONLY_NOT_BUILT ${name})
endfunction()

# Tests name their target as COMMAND (not $<TARGET_FILE:...>): only then does CTest
# prefix CMAKE_CROSSCOMPILING_EMULATOR (qemu-aarch64, wine) in cross builds.
function(add_xbuffer_test test_name test_label)
    if(NOT XBUFFER_TESTS_REFLECTION AND test_name IN_LIST XBUFFER_CXX26_ONLY_TESTS)
        xbuffer_cxx26_only(${test_name})
        return()
    endif()
    add_executable(${test_name} ${test_name}.cpp)
    configure_xbuffer_target(${test_name})
    xbuffer_enable_test_assertions(${test_name})
    add_test(NAME ${test_name} COMMAND ${test_name})
    set_tests_properties(${test_name} PROPERTIES LABELS "${test_label}")
endfunction()

# These tests include only the OS header, with no full-library dependencies.
set(STORAGE_TESTS
    test_virtual_memory_storage
    test_vm_pool
)
foreach(test_name ${STORAGE_TESTS})
    add_executable(${test_name} ${test_name}.cpp)
    set_target_properties(${test_name} PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
        RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
    target_link_libraries(${test_name} PRIVATE XBuffer::storage)
    xbuffer_enable_test_assertions(${test_name})
    add_test(NAME ${test_name} COMMAND ${test_name})
    set_tests_properties(${test_name} PROPERTIES LABELS "storage")
endforeach()

# SC-8: the OS layer without exceptions (C++17, every platform).
add_executable(test_vm_storage_noexc test_vm_storage_noexc.cpp test_vm_storage_noexc_tu2.cpp)
set_target_properties(test_vm_storage_noexc PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
    RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
target_link_libraries(test_vm_storage_noexc PRIVATE XBuffer::storage)
xbuffer_enable_test_assertions(test_vm_storage_noexc)
xbuffer_disable_exceptions(test_vm_storage_noexc)
add_test(NAME test_vm_storage_noexc COMMAND test_vm_storage_noexc)
set_tests_properties(test_vm_storage_noexc PROPERTIES LABELS "storage;no-exceptions")

# Warning guard for the C++17 OS layer: the headers XBuffer::storage ships, as
# C++17 with warnings as errors (see test_public_headers_warnings below).
# -Wpedantic makes Clang report C++20 attributes in C++17
# (-Wc++20-attribute-extensions, MSVC C5051 at /W3).
add_executable(test_storage_headers_warnings test_storage_headers_warnings.cpp)
set_target_properties(test_storage_headers_warnings PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
    RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>
    COMPILE_WARNING_AS_ERROR ON)
target_link_libraries(test_storage_headers_warnings PRIVATE XBuffer::storage)
xbuffer_enable_test_assertions(test_storage_headers_warnings)
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(test_storage_headers_warnings PRIVATE /W3)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    target_compile_options(test_storage_headers_warnings PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME test_storage_headers_warnings COMMAND test_storage_headers_warnings)
set_tests_properties(test_storage_headers_warnings PROPERTIES LABELS "storage")

if(XBUFFER_STORAGE_ONLY)
    xbuffer_write_test_inventory()
    return()
endif()

# Basic library behavior (still requires the full P2996 header/toolchain).
set(BASIC_TESTS
    test_basic_types
    test_vector
    test_map_set
    test_nested
    test_compaction
    test_modify
    test_xbuffer_api
    test_public_surface
)

foreach(test_name ${BASIC_TESTS})
    add_xbuffer_test(${test_name} basic)
endforeach()

# Reflection tests (require P2996 Clang)
set(REFLECTION_TESTS
    test_assign_range
    test_scalar_resize
    test_validation_granules
    test_string_replace
    test_hot_path_constants
    test_resize_growth
    test_reflection_core
    test_reflection_advanced
    test_type_signatures
    test_field_limit_fix
    test_type_safety
    test_admission_typelayout
    test_wire_admission
    test_enum_support
    test_xstring_direct_assign
    test_string_append
    test_schema_envelope
    test_fixed_layout_containers
    test_error_paths
    test_memory_efficiency
    test_zero_boilerplate
    test_complex_nesting
    test_inheritance
    test_adaptive_reservation
    test_main_containers
    test_runtime_regressions
    test_mutation_failures
    test_wire_validation
    test_same_arena_move
    test_shift_relocate
    test_append_grow
    test_staged_insert
    test_assign_sorted
    test_first_block
    test_subtree_copy
    test_free_table_policy
    test_lower_bound_index
    test_stable_storage
    test_slot_storage
    test_relocating_storage
    test_proxy_scopes
    test_pin_scope_emit
    test_scoped_checkpoint
    test_retire_discard
    test_proxy_fuzz
    test_ordinary_records
    test_schema_describe
    test_vm_lifecycle
    test_vm_transport
    test_owner_identity
    test_owner_registry
    test_owner_map
    test_tail_expansion
    test_regrow_used_range
    test_storage_policies
    test_allocator_model
    test_allocator_failures
    test_v2_golden
    test_cross_compiler_wire
    test_schema_guard_slg_values
    test_schema_pin
    test_stability_contract
    test_wire_hole_zeroing
    test_implicit_padding
    test_v2_fuzz
    test_save_compact
    test_save_composed
    test_free_run_emission
    test_automatic_emission
    test_spare_watch
    test_root_spare
    test_wire_populate
    test_reload_reset
    test_reset_used_range
    test_clone
    test_relayout
    test_delta_sync
    test_delta_small
    test_delta_touch_levels
    test_id_index
    test_prefault
    test_stop_delta_tracking
    test_delta_format
    test_delta_capacity
    test_shared_delta
    test_shared_delta_sync
    test_shared_delta_scratch
    test_shared_delta_format
    test_shared_delta_slots
    test_shared_delta_publisher
    test_shared_delta_publisher_errors
    test_shared_delta_publisher_abandon
    test_dump
    test_engine_macros
    test_xoptional
    test_xvariant
)

foreach(test_name ${REFLECTION_TESTS})
    add_xbuffer_test(${test_name} reflection)
endforeach()

# The pre-C++26 schema pin must compile without the message extension.
if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND XBUFFER_CXX_STANDARD LESS 26 AND TARGET test_schema_pin)
    target_compile_options(test_schema_pin PRIVATE -Werror=c++26-extensions)
endif()

find_package(Threads REQUIRED)
target_link_libraries(test_owner_identity PRIVATE Threads::Threads)

# Relocating storage under the phone rule: a 4 MiB first move, then doubling.
if(TARGET test_relocating_storage)
    add_executable(test_relocating_storage_step test_relocating_storage.cpp)
    configure_xbuffer_target(test_relocating_storage_step)
    xbuffer_enable_test_assertions(test_relocating_storage_step)
    target_compile_definitions(test_relocating_storage_step PRIVATE XBUFFER_RELOCATE_STEP_BYTES=4194304u)
    add_test(NAME test_relocating_storage_step COMMAND test_relocating_storage_step)
    set_tests_properties(test_relocating_storage_step PROPERTIES LABELS "reflection")
endif()

# Schema handshake (xbuffer_handshake.hpp) and schema evolution
# (xbuffer_evolution.hpp, server side).
set(EVOLUTION_TESTS
    test_xspare            # reserved bytes of later versions (every build)
    test_schema_family     # add-only versions: one family, every pair both ways (every build)
    test_schema_family_xs  # add-only versions: shared deltas in the first version's numbering (every build)
    test_schema_handshake
    test_schema_snapshot   # a frozen snapshot used by a client (every build)
    test_schema_evolution
    test_schema_lineage
)
foreach(test_name ${EVOLUTION_TESTS})
    add_xbuffer_test(${test_name} "reflection;evolution")
endforeach()

# XBUFFER_SCHEMA_FAMILY(New, Prev) where New is not an add-only successor
# of Prev must fail the build, naming the rule (every build: the relation
# asks the schema field interface only).
set(XBUFFER_FAMILY_FAIL_CASES
    "PADDING|a new field is not inside the previous version's XSpare bytes"
    "REMOVED|a field of the previous version is missing"
    "RENAMED|a field of the previous version is missing"
    "TYPE|a field of the previous version changed its type"
    "CONTAINER|a new field taken from XSpare bytes holds a container"
    "SPARE_PADDING|spare bytes of the previous version became padding"
    "MOVED|a field of the previous version moved to another offset"
    "ELEMENT|a record or a container element changed its size"
    "SIZE|a record or a container element changed its size"
    "LIST|a new field taken from XSpare bytes holds a container"
    "NESTED_PADDING|spare bytes of the previous version became padding"
    "LIST_PADDING|spare bytes of the previous version became padding"
    "OPTIONAL_CONTAINER|a new field taken from XSpare bytes holds a container"
)
foreach(entry ${XBUFFER_FAMILY_FAIL_CASES})
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 variant)
    list(GET parts 1 expected)
    string(TOLOWER "${variant}" lower)
    add_executable(schema_family_${lower}_fail EXCLUDE_FROM_ALL schema_family/family_fail.cpp)
    configure_xbuffer_target(schema_family_${lower}_fail)
    target_compile_definitions(schema_family_${lower}_fail PRIVATE FAMILY_FAIL_${variant}=1)
    add_test(NAME schema_family_${lower}_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target schema_family_${lower}_fail --config $<CONFIG>)
    set_tests_properties(schema_family_${lower}_fail PROPERTIES
        LABELS evolution
        PASS_REGULAR_EXPRESSION "${expected}")
endforeach()

# A type that cannot be a wire type must fail the build with a diagnostic that
# names the rule it breaks (xbuffer_wire.hpp, explain_wire_admission).
set(XBUFFER_WIRE_FAIL_CASES
    "ALIGN|alignment above 8"
    "POINTER|a pointer, member pointer or reference is not a wire value"
    "BASE|a wire record has no base classes"
)
foreach(entry ${XBUFFER_WIRE_FAIL_CASES})
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 variant)
    list(GET parts 1 expected)
    string(TOLOWER "${variant}" lower)
    add_executable(wire_admission_${lower}_fail EXCLUDE_FROM_ALL wire_admission/explain_fail.cpp)
    configure_xbuffer_target(wire_admission_${lower}_fail)
    target_compile_definitions(wire_admission_${lower}_fail PRIVATE WIRE_FAIL_${variant}=1)
    add_test(NAME wire_admission_${lower}_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target wire_admission_${lower}_fail --config $<CONFIG>)
    set_tests_properties(wire_admission_${lower}_fail PROPERTIES
        LABELS schema
        PASS_REGULAR_EXPRESSION "${expected}")
endforeach()

# XOptional (xbuffer_containers.hpp): no user value converts to its state, so
# XOptional<T>{x} and brace elision into a record do not compile, and a
# built-in array value is refused.
foreach(entry
        "VALUE|XOptionalState"
        "ELISION|XOptionalState"
        "ARRAY|T is a built-in array")
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 variant)
    list(GET parts 1 expected)
    string(TOLOWER "${variant}" lower)
    add_executable(xoptional_${lower}_fail EXCLUDE_FROM_ALL xoptional/init_fail.cpp)
    configure_xbuffer_target(xoptional_${lower}_fail)
    target_compile_definitions(xoptional_${lower}_fail PRIVATE XOPTIONAL_FAIL_${variant}=1)
    add_test(NAME xoptional_${lower}_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target xoptional_${lower}_fail --config $<CONFIG>)
    set_tests_properties(xoptional_${lower}_fail PROPERTIES
        LABELS schema
        PASS_REGULAR_EXPRESSION "${expected}")
endforeach()

# XVariant (xbuffer_containers.hpp, xbuffer_wire.hpp): an alternative outside
# the scope rule (every byte pattern valid, no block), a duplicate alternative
# and a value put straight into the bytes do not compile; an XVariant whose
# alternatives change other than by appending breaks the family.
foreach(entry
        "BOOL|an XVariant alternative must be a type every byte pattern of which is valid"
        "RECORD_BOOL|an XVariant alternative must be a type every byte pattern of which is valid"
        "CONTAINER|owns no block"
        "DUPLICATE|an alternative is listed twice"
        "INIT|std::byte")
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 variant)
    list(GET parts 1 expected)
    string(TOLOWER "${variant}" lower)
    add_executable(xvariant_${lower}_fail EXCLUDE_FROM_ALL xvariant/scope_fail.cpp)
    configure_xbuffer_target(xvariant_${lower}_fail)
    target_compile_definitions(xvariant_${lower}_fail PRIVATE XVARIANT_FAIL_${variant}=1)
    add_test(NAME xvariant_${lower}_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target xvariant_${lower}_fail --config $<CONFIG>)
    set_tests_properties(xvariant_${lower}_fail PROPERTIES
        LABELS schema
        PASS_REGULAR_EXPRESSION "${expected}")
endforeach()
foreach(variant REORDER REMOVE REPLACE STORAGE)
    string(TOLOWER "${variant}" lower)
    add_executable(xvariant_family_${lower}_fail EXCLUDE_FROM_ALL xvariant/family_fail.cpp)
    configure_xbuffer_target(xvariant_family_${lower}_fail)
    target_compile_definitions(xvariant_family_${lower}_fail PRIVATE XVARIANT_FAMILY_FAIL_${variant}=1)
    add_test(NAME xvariant_family_${lower}_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target xvariant_family_${lower}_fail --config $<CONFIG>)
    set_tests_properties(xvariant_family_${lower}_fail PROPERTIES
        LABELS evolution
        PASS_REGULAR_EXPRESSION "XVariant alternatives can only be appended")
endforeach()

# Trust tiers by link type (xbuffer_receiver.hpp): XReceiver admit against
# the full check, the forced full check, and the client uplink refusing admit
# at compile time. A build with XBUFFER_CHECK_UPLINK=0 gives a client link
# the trusted links' default and lets it admit: test_receiver and
# test_receiver_view are built a second time that way as
# <name>_uplink_unchecked (the *_admit_fail programs pin the switch to 1, so
# they hold in a build that turns it off globally).
add_xbuffer_test(test_receiver reflection)
add_xbuffer_test(test_receiver_forced reflection)
# A received free directory has at least two entries: every check of one
# refuses a smaller one (docs/WIRE_FORMAT.md sections 4 and 5).
add_xbuffer_test(test_free_directory_size reflection)
# 2.0.0-preview.3 fast fresh load / save paths against the general paths.
add_xbuffer_test(test_fresh_fast_paths reflection)
add_executable(receiver_from_client_admit_fail EXCLUDE_FROM_ALL receiver/from_client_admit_fail.cpp)
configure_xbuffer_target(receiver_from_client_admit_fail)
target_compile_definitions(receiver_from_client_admit_fail PRIVATE XBUFFER_CHECK_UPLINK=1)
add_test(NAME receiver_from_client_admit_fail
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target receiver_from_client_admit_fail --config $<CONFIG>)
set_tests_properties(receiver_from_client_admit_fail PROPERTIES
    LABELS reflection
    PASS_REGULAR_EXPRESSION "data from a client is never admitted unchecked")
# Shared deltas (XReceiver::apply_sync) do not compile on a client uplink.
add_executable(receiver_from_client_sync_fail EXCLUDE_FROM_ALL receiver/from_client_sync_fail.cpp)
configure_xbuffer_target(receiver_from_client_sync_fail)
add_test(NAME receiver_from_client_sync_fail
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target receiver_from_client_sync_fail --config $<CONFIG>)
set_tests_properties(receiver_from_client_sync_fail PROPERTIES
    LABELS reflection
    PASS_REGULAR_EXPRESSION "a client's uplink is not read as one")
# Client uplinks (3.5 W4): the bounds-checked read-only view, and two programs
# that must not compile: an admit view on a client uplink, and a write
# through a view.
add_xbuffer_test(test_receiver_view reflection)
foreach(test_name test_receiver test_receiver_view)
    if(NOT XBUFFER_TESTS_REFLECTION AND test_name IN_LIST XBUFFER_CXX26_ONLY_TESTS)
        xbuffer_cxx26_only(${test_name}_uplink_unchecked)
        continue()
    endif()
    add_executable(${test_name}_uplink_unchecked ${test_name}.cpp)
    configure_xbuffer_target(${test_name}_uplink_unchecked)
    xbuffer_enable_test_assertions(${test_name}_uplink_unchecked)
    target_compile_definitions(${test_name}_uplink_unchecked PRIVATE XBUFFER_CHECK_UPLINK=0)
    add_test(NAME ${test_name}_uplink_unchecked COMMAND ${test_name}_uplink_unchecked)
    set_tests_properties(${test_name}_uplink_unchecked PROPERTIES LABELS "reflection")
endforeach()
add_executable(receiver_from_client_view_admit_fail EXCLUDE_FROM_ALL receiver/from_client_view_admit_fail.cpp)
configure_xbuffer_target(receiver_from_client_view_admit_fail)
target_compile_definitions(receiver_from_client_view_admit_fail PRIVATE XBUFFER_CHECK_UPLINK=1)
add_test(NAME receiver_from_client_view_admit_fail
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target receiver_from_client_view_admit_fail --config $<CONFIG>)
set_tests_properties(receiver_from_client_view_admit_fail PROPERTIES
    LABELS reflection
    PASS_REGULAR_EXPRESSION "view it with XCheck::bounds")
add_executable(receiver_view_write_fail EXCLUDE_FROM_ALL receiver/view_write_fail.cpp)
configure_xbuffer_target(receiver_view_write_fail)
add_test(NAME receiver_view_write_fail
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target receiver_view_write_fail --config $<CONFIG>)
set_tests_properties(receiver_view_write_fail PROPERTIES
    LABELS reflection
    PASS_REGULAR_EXPRESSION "VIEW_WRITE_MARKER|C2662|C3490|C3892")

# Fixed messages (xbuffer_fixed_message.hpp): records with no arena
# container, sent as their own bytes and read in place.
add_xbuffer_test(test_fixed_message reflection)

# Server side (xbuffer_evolution.hpp, xbuffer_schema_freeze.hpp): reflection
# backend only.
if(XBUFFER_TESTS_REFLECTION)
    # tools/schema_freeze: snapshots and lock file against the checked-in copies.
    add_executable(test_schema_freeze test_schema_freeze.cpp)
    configure_xbuffer_target(test_schema_freeze)
    xbuffer_enable_test_assertions(test_schema_freeze)
    add_test(NAME test_schema_freeze COMMAND test_schema_freeze "${CMAKE_CURRENT_SOURCE_DIR}/schema_freeze")
    set_tests_properties(test_schema_freeze PROPERTIES LABELS "reflection;evolution")

    # Schema evolution: conversions the default rules do not cover, hooks that
    # name a field neither version has, and lineages whose versions share a
    # schema_hash must fail the build, naming the field or the versions.
    foreach(variant type_change container_kind unknown_handle lineage_same_hash)
        add_executable(schema_evolution_${variant}_fail EXCLUDE_FROM_ALL schema_evolution/${variant}_fail.cpp)
        configure_xbuffer_target(schema_evolution_${variant}_fail)
        add_test(NAME schema_evolution_${variant}_fail
            COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target schema_evolution_${variant}_fail --config $<CONFIG>)
    endforeach()
    set_tests_properties(schema_evolution_type_change_fail PROPERTIES
        LABELS "reflection;evolution"
        PASS_REGULAR_EXPRESSION "field 'gold' changed type from int to long")
    set_tests_properties(schema_evolution_container_kind_fail PROPERTIES
        LABELS "reflection;evolution"
        PASS_REGULAR_EXPRESSION "field 'items' changed type from [A-Za-z:]*XVector<int> to [A-Za-z:]*XSet<int>")
    set_tests_properties(schema_evolution_unknown_handle_fail PROPERTIES
        LABELS "reflection;evolution"
        PASS_REGULAR_EXPRESSION "handles names 'glod', which neither version has")
    set_tests_properties(schema_evolution_lineage_same_hash_fail PROPERTIES
        LABELS "reflection;evolution"
        PASS_REGULAR_EXPRESSION "v1::Stats and v2::Stats have the same schema_hash")
    # XVariant alternatives convert by position: reordered scalar alternatives
    # need a hook, and the message names the field.
    add_executable(xvariant_lineage_reorder_fail EXCLUDE_FROM_ALL xvariant/lineage_fail.cpp)
    configure_xbuffer_target(xvariant_lineage_reorder_fail)
    add_test(NAME xvariant_lineage_reorder_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target xvariant_lineage_reorder_fail --config $<CONFIG>)
    set_tests_properties(xvariant_lineage_reorder_fail PROPERTIES
        LABELS "reflection;evolution"
        PASS_REGULAR_EXPRESSION "field 'ev' changed type from")
else()
    xbuffer_cxx26_only(test_schema_freeze)
    foreach(variant type_change container_kind unknown_handle lineage_same_hash)
        xbuffer_cxx26_only(schema_evolution_${variant}_fail)
    endforeach()
    xbuffer_cxx26_only(xvariant_lineage_reorder_fail)
endif()

# SC-8: the library without exceptions. test_no_exceptions checks the
# non-throwing receive entries against the throwing ones; it and every test
# program that needs no exception of its own are built a second time with
# exceptions off as <name>_noexc (test_v2_fuzz then runs typed load, reload
# and direct reload through the non-throwing entries; raw and verified
# receive have none yet).
add_xbuffer_test(test_no_exceptions reflection)
set(NO_EXCEPTIONS_TESTS
    test_no_exceptions
    test_automatic_emission
    test_spare_watch
    test_root_spare
    test_enum_support
    test_free_run_emission
    test_hot_path_constants
    test_implicit_padding
    test_inheritance
    test_lower_bound_index
    test_memory_efficiency
    test_ordinary_records
    test_reflection_advanced
    test_reflection_core
    test_regrow_used_range
    test_save_compact
    test_schema_pin
    test_shift_relocate
    test_stability_contract
    test_string_append
    test_type_safety
    test_type_signatures
    test_v2_fuzz
    test_wire_populate
    test_public_surface
    test_xstring_direct_assign
    test_schema_handshake
    test_xspare
    test_schema_family
    test_schema_family_xs
    test_delta_sync
    test_delta_format
    test_delta_small
    test_delta_touch_levels
    test_id_index
    test_prefault
    test_stop_delta_tracking
    test_relayout
    test_fixed_message
    test_receiver
    test_receiver_forced
    test_free_directory_size
    test_fresh_fast_paths
    test_receiver_view
    test_shared_delta
    test_shared_delta_sync
    test_shared_delta_format
    test_shared_delta_slots
    test_shared_delta_publisher
    test_shared_delta_publisher_abandon
    test_relocating_storage
    test_proxy_scopes
    test_pin_scope_emit
    test_scoped_checkpoint
    test_retire_discard
    test_proxy_fuzz
    test_dump
    test_engine_macros
    test_xoptional
    test_xvariant
)
foreach(test_name ${NO_EXCEPTIONS_TESTS})
    if(NOT XBUFFER_TESTS_REFLECTION AND test_name IN_LIST XBUFFER_CXX26_ONLY_TESTS)
        xbuffer_cxx26_only(${test_name}_noexc)
        continue()
    endif()
    add_executable(${test_name}_noexc ${test_name}.cpp)
    configure_xbuffer_target(${test_name}_noexc)
    xbuffer_enable_test_assertions(${test_name}_noexc)
    xbuffer_disable_exceptions(${test_name}_noexc)
    add_test(NAME ${test_name}_noexc COMMAND ${test_name}_noexc)
    set_tests_properties(${test_name}_noexc PROPERTIES LABELS "reflection;no-exceptions")
endforeach()
# Shared memory publication (xbuffer_shm_publish.hpp): Linux and macOS only
# (POSIX shared memory, fork). A writer and readers in processes and in
# threads; the thread case is the one the tsan step checks.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    foreach(variant "" "_noexc")
        set(shm_test test_shm_publish${variant})
        add_executable(${shm_test} test_shm_publish.cpp)
        configure_xbuffer_target(${shm_test})
        xbuffer_enable_test_assertions(${shm_test})
        target_link_libraries(${shm_test} PRIVATE Threads::Threads)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_libraries(${shm_test} PRIVATE rt)
        endif()
        add_test(NAME ${shm_test} COMMAND ${shm_test})
        if(variant STREQUAL "_noexc")
            xbuffer_disable_exceptions(${shm_test})
            set_tests_properties(${shm_test} PROPERTIES LABELS "reflection;no-exceptions")
        else()
            set_tests_properties(${shm_test} PROPERTIES LABELS "reflection")
        endif()
    endforeach()
endif()
# Hardening switches (docs/V2_THREAT_MODEL.md 4.1) are off by default. The tests
# of what the switches guarantee (zeroed spare capacity and padding, the pin
# scope quarantine, a reset that zeroes) and of the paths they change are
# built a second time as <name>_hardened with XBUFFER_HARDENED=1, so one CTest run
# covers both settings. A build configured with XBUFFER_HARDENED=ON is that
# build already and adds none.
set(HARDENED_TESTS
    test_wire_hole_zeroing
    test_implicit_padding
    test_subtree_copy
    test_assign_range
    test_proxy_scopes
    test_pin_scope_emit
    test_scoped_checkpoint
    test_runtime_regressions
    test_resize_growth
    test_string_append
    test_xstring_direct_assign
    test_save_composed
    test_verified_paths
    test_vector
    test_map_set
    test_main_containers
    test_fixed_layout_containers
    test_shift_relocate
    test_ordinary_records
    test_reset_used_range
    test_reload_reset
    test_regrow_used_range
    test_slot_storage
    test_relayout
    test_free_directory_size
)
if(NOT XBUFFER_HARDENED)
    foreach(test_name ${HARDENED_TESTS})
        if(NOT XBUFFER_TESTS_REFLECTION AND test_name IN_LIST XBUFFER_CXX26_ONLY_TESTS)
            xbuffer_cxx26_only(${test_name}_hardened)
            continue()
        endif()
        add_executable(${test_name}_hardened ${test_name}.cpp)
        configure_xbuffer_target(${test_name}_hardened)
        xbuffer_enable_test_assertions(${test_name}_hardened)
        target_compile_definitions(${test_name}_hardened PRIVATE XBUFFER_HARDENED=1)
        add_test(NAME ${test_name}_hardened COMMAND ${test_name}_hardened)
        set_tests_properties(${test_name}_hardened PROPERTIES LABELS "reflection;hardened")
    endforeach()
endif()
# The try_* entries' refusal inside a pin scope, and the scoped checkpoints'
# returned failures, with the pin quarantine and without exceptions (a build
# configured with XBUFFER_HARDENED=ON has them as <name>_noexc already).
foreach(test_name test_pin_scope_emit test_scoped_checkpoint)
    if(NOT XBUFFER_HARDENED AND TARGET ${test_name}_hardened)
        add_executable(${test_name}_hardened_noexc ${test_name}.cpp)
        configure_xbuffer_target(${test_name}_hardened_noexc)
        xbuffer_enable_test_assertions(${test_name}_hardened_noexc)
        xbuffer_disable_exceptions(${test_name}_hardened_noexc)
        target_compile_definitions(${test_name}_hardened_noexc PRIVATE XBUFFER_HARDENED=1)
        add_test(NAME ${test_name}_hardened_noexc COMMAND ${test_name}_hardened_noexc)
        set_tests_properties(${test_name}_hardened_noexc PROPERTIES LABELS "reflection;hardened;no-exceptions")
    endif()
endforeach()
# xbuffer_version.hpp against the version CMake read from XBUFFER_VERSION.
add_xbuffer_test(test_version basic)
if(TARGET test_version)
    target_compile_definitions(test_version PRIVATE
        "XBUFFER_TEST_CMAKE_VERSION_FULL=\"${XBUFFER_VERSION_FULL}\""
        "XBUFFER_TEST_CMAKE_VERSION_MAJOR=${XBUFFER_VERSION_MAJOR}"
        "XBUFFER_TEST_CMAKE_VERSION_MINOR=${XBUFFER_VERSION_MINOR}"
        "XBUFFER_TEST_CMAKE_VERSION_PATCH=${XBUFFER_VERSION_PATCH}"
        "XBUFFER_TEST_CMAKE_VERSION_PRERELEASE=\"${XBUFFER_VERSION_PRERELEASE}\"")
endif()
# Warning guard: one translation unit with every public header, a field list,
# a schema pin and a family, built with -Wall -Wextra on GCC and Clang (Apple
# clang included) and /W3 on MSVC, so a header that makes user code warn fails
# here. Warnings are errors through COMPILE_WARNING_AS_ERROR (CMake 3.24+), not
# -Werror or /WX: tests/ ships in the release archive, and a warning a future
# compiler adds must not break a user's test build for good;
# `cmake --compile-no-warning-as-error` turns it off. Older CMake ignores the
# property and the test only shows the warnings. clang-cl builds it at its
# default warning level.
add_xbuffer_test(test_public_headers_warnings basic)
if(TARGET test_public_headers_warnings)
    if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(test_public_headers_warnings PRIVATE /W3)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        target_compile_options(test_public_headers_warnings PRIVATE -Wall -Wextra)
    endif()
    set_target_properties(test_public_headers_warnings PROPERTIES COMPILE_WARNING_AS_ERROR ON)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(test_public_headers_warnings PRIVATE rt)  # shm_open before glibc 2.34
    endif()
endif()
# GCC 13 at -O3 reported -Wstringop-overflow inside XSyncMessage::give only
# where this test's pinned() inlines it (the guard above does not reach that
# context), so GCC builds this test with warnings as errors too. MSVC is left
# out: it warns about the test's own code (C4267, C4996).
if(TARGET test_shared_delta_publisher AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_target_properties(test_shared_delta_publisher PROPERTIES COMPILE_WARNING_AS_ERROR ON)
endif()
# A failure without a caller to return it to goes to the fatal handler.
add_test(NAME test_no_exceptions_fatal COMMAND test_no_exceptions --fatal)
add_test(NAME test_no_exceptions_noexc_fatal COMMAND test_no_exceptions_noexc --fatal)
set_tests_properties(test_no_exceptions_fatal test_no_exceptions_noexc_fatal PROPERTIES
    LABELS "reflection;no-exceptions"
    PASS_REGULAR_EXPRESSION "fatal no_root: root<T>\\(\\): typed root access requires")
add_test(NAME test_no_exceptions_fatal_save COMMAND test_no_exceptions --fatal-save)
add_test(NAME test_no_exceptions_noexc_fatal_save COMMAND test_no_exceptions_noexc --fatal-save)
set_tests_properties(test_no_exceptions_fatal_save test_no_exceptions_noexc_fatal_save PROPERTIES
    LABELS "reflection;no-exceptions"
    PASS_REGULAR_EXPRESSION "fatal capacity_exceeded: the buffer has a recorded failure \\(capacity_exceeded\\)")
add_test(NAME test_no_exceptions_noexc_fatal_default COMMAND test_no_exceptions_noexc --fatal-default)
set_tests_properties(test_no_exceptions_noexc_fatal_default PROPERTIES
    LABELS "reflection;no-exceptions"
    PASS_REGULAR_EXPRESSION "XBuffer fatal error \\(out_of_storage\\): default handler message")

# G5/F4: the libFuzzer harnesses linked with fuzz/replay_main.cpp instead of
# libFuzzer, so every compiler builds them (independent of XBUFFER_BUILD_FUZZERS).
#   fuzz_<target>_replay          replays fuzz/regressions/<target>/: crash
#                                 inputs kept by fix PRs (see its README.md)
#   fuzz_<target>_replay_corpus   replays the harness's own seed corpus, written
#                                 by fuzz_<target>_replay_seeds
# Names start with the target name so tools/validate_vm.py --targets selects all three.
set(XBUFFER_REPLAY_TARGETS v2_wire wire_schemas delta_sync shared_delta schema_family id_index)
if(XBUFFER_TESTS_REFLECTION)
    list(APPEND XBUFFER_REPLAY_TARGETS schema_evolution)  # server side, reflection only
else()
    xbuffer_cxx26_only(fuzz_schema_evolution_replay)
endif()
foreach(fuzz_target ${XBUFFER_REPLAY_TARGETS})
    set(replay fuzz_${fuzz_target}_replay)
    add_executable(${replay} fuzz/fuzz_${fuzz_target}.cpp fuzz/replay_main.cpp)
    configure_xbuffer_target(${replay})
    xbuffer_enable_test_assertions(${replay})
    if(XBUFFER_FUZZ_INJECT_CRASH)
        target_compile_definitions(${replay} PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
    endif()
    add_test(NAME ${replay}
        COMMAND ${replay} "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/${fuzz_target}")
    set(replay_seeds "${CMAKE_CURRENT_BINARY_DIR}/replay-seeds/${fuzz_target}")
    add_test(NAME ${replay}_seeds COMMAND ${replay} --write-seeds "${replay_seeds}")
    add_test(NAME ${replay}_corpus COMMAND ${replay} "${replay_seeds}")
    set_tests_properties(${replay} ${replay}_seeds ${replay}_corpus PROPERTIES LABELS "reflection;replay")
    set_tests_properties(${replay}_seeds PROPERTIES FIXTURES_SETUP ${replay}_seeds)
    set_tests_properties(${replay}_corpus PROPERTIES FIXTURES_REQUIRED ${replay}_seeds)
endforeach()
# The same replays without exceptions (SC-8): fuzz_<target>_replay_noexc. The
# nightly (tools/fuzz_outcome_diff.sh) also compares their outcome lines with
# the build with exceptions.
foreach(fuzz_target v2_wire wire_schemas)
    set(replay fuzz_${fuzz_target}_replay_noexc)
    add_executable(${replay} fuzz/fuzz_${fuzz_target}.cpp fuzz/replay_main.cpp)
    configure_xbuffer_target(${replay})
    xbuffer_enable_test_assertions(${replay})
    xbuffer_disable_exceptions(${replay})
    add_test(NAME ${replay}
        COMMAND ${replay} "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/${fuzz_target}")
    add_test(NAME ${replay}_corpus COMMAND ${replay} "${CMAKE_CURRENT_BINARY_DIR}/replay-seeds/${fuzz_target}")
    set_tests_properties(${replay} ${replay}_corpus PROPERTIES LABELS "reflection;replay;no-exceptions")
    set_tests_properties(${replay}_corpus PROPERTIES FIXTURES_REQUIRED fuzz_${fuzz_target}_replay_seeds)
endforeach()

# test_v2_fuzz --replay reruns one case alone; it must match the full run.
add_test(NAME test_v2_fuzz_replay COMMAND test_v2_fuzz --replay 20261021 17)
add_test(NAME test_v2_fuzz_replay_boundary COMMAND test_v2_fuzz --replay 20261021 b302)
set_tests_properties(test_v2_fuzz_replay test_v2_fuzz_replay_boundary PROPERTIES LABELS "reflection")

# Observe process exit after main() returns: these exercise global/static
# destructor order, which an ordinary in-process assertion cannot cover.
set(VM_EXIT_MODES
    empty-globals
    global-assigned
    static-before-registry
    static-after-registry
    shutdown-transfers
)
foreach(exit_mode ${VM_EXIT_MODES})
    add_test(NAME test_vm_lifecycle_${exit_mode}
        COMMAND test_vm_lifecycle --exit-${exit_mode})
    set_tests_properties(test_vm_lifecycle_${exit_mode} PROPERTIES LABELS "reflection;lifecycle")
endforeach()

# A SHIFT rebase that would overflow a rel32 delta ends the program. Fresh processes.
set(SHIFT_OVERFLOW_MODES
    up
    down
    mid
)
foreach(overflow_mode ${SHIFT_OVERFLOW_MODES})
    add_test(NAME test_shift_relocate_overflow-${overflow_mode}
        COMMAND test_shift_relocate --overflow-${overflow_mode})
    set_tests_properties(test_shift_relocate_overflow-${overflow_mode} PROPERTIES LABELS "reflection")
endforeach()

# Real host allocation failure of an ordinary owner's identity record,
# independently of the pre-registration fault hook, and the check that an
# ordinary owner allocates nothing else (it is not indexed). Fresh processes.
set(REGISTRY_FAILURE_MODES
    fail-record
    record-only
)
foreach(failure_mode ${REGISTRY_FAILURE_MODES})
    add_test(NAME test_owner_registry_${failure_mode}
        COMMAND test_owner_registry --${failure_mode})
    set_tests_properties(test_owner_registry_${failure_mode} PROPERTIES LABELS "reflection;registry")
endforeach()

# K7: a schema pin that disagrees with the compiled layout must fail the build.
add_executable(schema_pin_mismatch EXCLUDE_FROM_ALL schema_pin/pin_mismatch.cpp)
configure_xbuffer_target(schema_pin_mismatch)
add_test(NAME schema_pin_mismatch
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target schema_pin_mismatch --config $<CONFIG>)
set_tests_properties(schema_pin_mismatch PROPERTIES
    LABELS "reflection"
    PASS_REGULAR_EXPRESSION "XBuffer schema pin mismatch \\(K7\\)")

# G5: coverage-guided fuzzers, in their own directory (not test programs).
if(XBUFFER_BUILD_FUZZERS)
    add_subdirectory(fuzz)
endif()
# M6: XBUFFER_REQUIRE_NO_PADDING on a padded type must fail the build.
add_executable(require_no_padding_fail EXCLUDE_FROM_ALL padding/require_no_padding_fail.cpp)
configure_xbuffer_target(require_no_padding_fail)
add_test(NAME require_no_padding_fail
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target require_no_padding_fail --config $<CONFIG>)
set_tests_properties(require_no_padding_fail PROPERTIES
    LABELS "reflection"
    PASS_REGULAR_EXPRESSION "has implicit padding bytes")

# XBUFFER_ORDINARY_RECORDS on a record that is not ordinary must fail the build.
# The macro is the C++26 zero-boilerplate declaration; XBUFFER_RECORD carries
# the same promises in the C++20/C++23 builds.
if(XBUFFER_TESTS_REFLECTION)
    foreach(variant overlap base bit_field)
        add_executable(ordinary_records_${variant}_fail EXCLUDE_FROM_ALL ordinary_records/${variant}_fail.cpp)
        configure_xbuffer_target(ordinary_records_${variant}_fail)
        add_test(NAME ordinary_records_${variant}_fail
            COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target ordinary_records_${variant}_fail --config $<CONFIG>)
    endforeach()
    set_tests_properties(ordinary_records_overlap_fail PROPERTIES
        LABELS "reflection" PASS_REGULAR_EXPRESSION "has overlapping members")
    set_tests_properties(ordinary_records_base_fail PROPERTIES
        LABELS "reflection" PASS_REGULAR_EXPRESSION "must not have base classes")
    set_tests_properties(ordinary_records_bit_field_fail PROPERTIES
        LABELS "reflection" PASS_REGULAR_EXPRESSION "must not have bit-fields")
else()
    foreach(variant overlap base bit_field)
        xbuffer_cxx26_only(ordinary_records_${variant}_fail)
    endforeach()
endif()

# XBUFFER_RECORD lists that are wrong, and uses the field-list backend cannot
# serve, must fail the build with these diagnostics. promise_fail needs
# reflection to see the destructor, so a forced field-list build skips it.
set(XBUFFER_SCHEMA_DESCRIBE_FAIL_TESTS
    "omitted|the list does not name every non-static data member"
    "order|list every member once, in declaration order"
    "duplicate|list every member once, in declaration order"
    "array|the list does not name every non-static data member"
    "padding|the list does not name every non-static data member"
    "undescribed|this record has no field list"
    "namespace|XBUFFER_RECORD must be used at global namespace scope"
    "std_string|is a std::string or std::string_view: use XString"
    "pointer|holds a pointer or smart pointer"
    "proxy_undescribed|but no field list: add XBUFFER_RECORD")
if(NOT XBUFFER_SCHEMA_BACKEND STREQUAL "describe" AND
   (NOT DEFINED XBUFFER_CXX_STANDARD OR XBUFFER_CXX_STANDARD STREQUAL "26"))
    list(APPEND XBUFFER_SCHEMA_DESCRIBE_FAIL_TESTS
        "promise|declares a destructor, copy/move constructor or assignment")
endif()
foreach(entry IN LISTS XBUFFER_SCHEMA_DESCRIBE_FAIL_TESTS)
    string(REGEX REPLACE "\\|.*$" "" variant "${entry}")
    string(REGEX REPLACE "^[^|]*\\|" "" diagnostic "${entry}")
    add_executable(schema_describe_${variant}_fail EXCLUDE_FROM_ALL schema_describe/${variant}_fail.cpp)
    configure_xbuffer_target(schema_describe_${variant}_fail)
    add_test(NAME schema_describe_${variant}_fail
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target schema_describe_${variant}_fail --config $<CONFIG>)
    set_tests_properties(schema_describe_${variant}_fail PROPERTIES
        LABELS "schema" PASS_REGULAR_EXPRESSION "${diagnostic}")
endforeach()
# MSVC stops at the duplicate's redefinition of the generated field type,
# before the static assertion; that error names the duplicated member.
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set_tests_properties(schema_describe_duplicate_fail PROPERTIES PASS_REGULAR_EXPRESSION
        "list every member once, in declaration order;fields<sdf::Neg>::field_a': 'struct' type redefinition")
endif()

# Wire schemas whose meaning or layout differs between 64-bit little-endian
# platforms fail the build: a set or map key ordered by plain char, an enum
# without a fixed underlying type, a non-portable scalar (long double,
# wchar_t), a record without the natural layout (#pragma pack, alignas on a
# member, an unnamed bit-field) and std::array<E, 0>. The portable spellings
# must build.
foreach(entry
        "set_char|a set or map key orders by plain char"
        "map_char|a set or map key orders by plain char"
        "char_enum|a set or map key orders by plain char"
        "record_member|a set or map key orders by plain char"
        "array_member|a set or map key orders by plain char"
        "unfixed_enum|an enum without a fixed underlying type has a compiler-chosen representation"
        "long_double|encountered a non-admitted v1 type"
        "wchar|encountered a non-admitted v1 type"
        "pragma_pack|does not have the natural layout"
        "member_alignas|does not have the natural layout"
        "unnamed_bit_field|does not have the natural layout"
        "empty_std_array|std::array<E, 0> is an empty class"
        "portable|")
    string(REGEX REPLACE "\\|.*$" "" case "${entry}")
    string(REGEX REPLACE "^[^|]*\\|" "" diagnostic "${entry}")
    set(name portable_schema_${case}_fail)
    if(case STREQUAL "portable")
        set(name portable_schema_portable_build)
    endif()
    add_executable(${name} EXCLUDE_FROM_ALL portable_schema/key_fail.cpp)
    configure_xbuffer_target(${name})
    target_compile_definitions(${name} PRIVATE XBUFFER_TEST_CASE_${case})
    add_test(NAME ${name}
        COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target ${name} --config $<CONFIG>)
    if(diagnostic)
        set_tests_properties(${name} PROPERTIES LABELS "schema" PASS_REGULAR_EXPRESSION "${diagnostic}")
    else()
        set_tests_properties(${name} PROPERTIES LABELS "schema")
    endif()
endforeach()

# Explicit new common programs; no source glob or handwritten total.
include("${PROJECT_SOURCE_DIR}/cmake/XBufferFourPathTests.cmake")
# These are mandatory configure-time checks, not runtime test programs.
xbuffer_check_polymorphic_rejection()
xbuffer_write_test_inventory()


# Configuration check (xbuffer_config.hpp): two translation units that set a
# hardening switch, the client uplink check or a storage size differently, or
# that see different XBuffer versions (config_check_version_fail), are refused, at link time (ELF, MSVC: the build of the program fails;
# lld-link says /failifmismatch instead of LNK2038) or,
# on Apple, at startup (the program aborts before main). config_check_same
# links the same two units configured alike, one of them spelling a size
# differently (MSVC compares the macro text, so there both spell it the same
# way).
function(xbuffer_config_check name save_definitions load_definitions)
    set(save_source config_check/save.cpp)
    if(ARGC GREATER 3)
        set(save_source ${ARGV3})
    endif()
    add_library(${name}_save OBJECT EXCLUDE_FROM_ALL ${save_source})
    configure_xbuffer_target(${name}_save)
    target_compile_definitions(${name}_save PRIVATE ${save_definitions})
    add_executable(${name} EXCLUDE_FROM_ALL config_check/load.cpp $<TARGET_OBJECTS:${name}_save>)
    configure_xbuffer_target(${name})
    target_compile_definitions(${name} PRIVATE ${load_definitions})
endfunction()
if(MSVC)
    xbuffer_config_check(config_check_same "XBUFFER_SLOT_MAX_BYTES=262144u" "XBUFFER_SLOT_MAX_BYTES=262144u")
else()
    xbuffer_config_check(config_check_same "XBUFFER_SLOT_MAX_BYTES=262144u" "XBUFFER_SLOT_MAX_BYTES=(256u*1024u)")
endif()
set_target_properties(config_check_same PROPERTIES EXCLUDE_FROM_ALL OFF)
set_target_properties(config_check_same_save PROPERTIES EXCLUDE_FROM_ALL OFF)
add_test(NAME config_check_same COMMAND config_check_same)
set_tests_properties(config_check_same PROPERTIES LABELS "config_check" PASS_REGULAR_EXPRESSION "^OK")
# MinGW and Cygwin builds have no check (XBUFFER_NO_CONFIG_CHECK).
set(xbuffer_config_check_variants scrub uplink slot version)
if(MINGW OR CYGWIN)
    set(xbuffer_config_check_variants "")
endif()
foreach(variant IN LISTS xbuffer_config_check_variants)
    if(variant STREQUAL "scrub")
        set(save_definitions XBUFFER_SCRUB_POPPED=1)
        set(load_definitions XBUFFER_SCRUB_POPPED=0)
    elseif(variant STREQUAL "uplink")
        set(save_definitions XBUFFER_CHECK_UPLINK=0)
        set(load_definitions XBUFFER_CHECK_UPLINK=1)
    elseif(variant STREQUAL "slot")
        set(save_definitions XBUFFER_SLOT_MAX_BYTES=65536u)
        set(load_definitions XBUFFER_SLOT_MAX_BYTES=262144u)
    endif()
    if(variant STREQUAL "version")
        # Two XBuffer versions in one program: the save unit sees another
        # prerelease of the same MAJOR.MINOR.PATCH (save_other_version.cpp).
        xbuffer_config_check(config_check_version_fail "" "" config_check/save_other_version.cpp)
    else()
        xbuffer_config_check(config_check_${variant}_fail "${save_definitions}" "${load_definitions}")
    endif()
    if(APPLE)
        set_target_properties(config_check_${variant}_fail config_check_${variant}_fail_save
            PROPERTIES EXCLUDE_FROM_ALL OFF)
        # The program aborts, and CTest fails a test killed by a signal whatever
        # its output; cmake -E env turns the abort into an exit status. Under an
        # emulator (xcrun simctl spawn) the target name is needed and the
        # emulator already does that.
        if(CMAKE_CROSSCOMPILING_EMULATOR)
            add_test(NAME config_check_${variant}_fail COMMAND config_check_${variant}_fail)
        else()
            add_test(NAME config_check_${variant}_fail
                COMMAND ${CMAKE_COMMAND} -E env $<TARGET_FILE:config_check_${variant}_fail>)
        endif()
        set(expected "XBuffer configuration mismatch")
    else()
        add_test(NAME config_check_${variant}_fail
            COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target config_check_${variant}_fail --config $<CONFIG>)
        # The names the check uses across releases are frozen from 2.0.0
        # (xbuffer_config.hpp): the ELF symbol in full, and on MSVC the
        # version's detect_mismatch key.
        if(MSVC AND variant STREQUAL "version")
            set(expected "(LNK2038|failifmismatch): mismatch detected for 'XBUFFER_VERSION'")
        elseif(MSVC)
            set(expected "LNK2038|failifmismatch")
        else()
            set(expected "XBUFFER_CONFIG_MISMATCH__same_XBuffer_version_and_XBUFFER_switches_in_every_translation_unit")
        endif()
    endif()
    set_tests_properties(config_check_${variant}_fail PROPERTIES
        LABELS "config_check"
        PASS_REGULAR_EXPRESSION "${expected}")
endforeach()
# A documented switch defined under its name from before 2.0.0 (XOFFSET_*) stops the
# build (xbuffer_config.hpp) instead of being ignored.
add_executable(config_check_old_name_fail EXCLUDE_FROM_ALL config_check/old_switch_name.cpp)
configure_xbuffer_target(config_check_old_name_fail)
add_test(NAME config_check_old_name_fail
    COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR} --target config_check_old_name_fail --config $<CONFIG>)
set_tests_properties(config_check_old_name_fail PROPERTIES
    LABELS "config_check"
    PASS_REGULAR_EXPRESSION "a switch is defined under its old name")
# The same on the CMake side: a configure that sets an option under its old name stops
# (CMakeLists.txt, before project()).
add_test(NAME config_check_old_cmake_option_fail
    COMMAND ${CMAKE_COMMAND} -S ${PROJECT_SOURCE_DIR} -B ${CMAKE_CURRENT_BINARY_DIR}/config_check_old_cmake_option
            -DXOFFSET_HARDENED=ON)
set_tests_properties(config_check_old_cmake_option_fail PROPERTIES
    LABELS "config_check"
    PASS_REGULAR_EXPRESSION "XOFFSET_HARDENED is the old name of XBUFFER_HARDENED")

# Test host builds (XBUFFER_TEST_HOST): every program above, the Apple configuration
# checks included, also becomes a test host module.
xbuffer_test_host_modules()

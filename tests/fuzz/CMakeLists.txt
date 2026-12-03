# G5: libFuzzer targets. Configure with -DXBUFFER_BUILD_FUZZERS=ON and a clang
# whose resource directory has the fuzzer runtime; add ASan/UBSan through
# CMAKE_CXX_FLAGS. CTest runs a short smoke over the seed corpus; CI runs the
# long sessions (.github/workflows/fuzz.yml).
# A libFuzzer runtime built against libstdc++ (the apt.llvm.org compiler-rt
# package) needs it at link time even though the library itself uses libc++;
# the two standard libraries share no symbols and libFuzzer's API is C.
set(XBUFFER_FUZZER_LINK_LIBS "" CACHE STRING
    "Extra link libraries for the libFuzzer runtime, e.g. -l:libstdc++.so.6")

add_executable(fuzz_v2_wire fuzz_v2_wire.cpp)
configure_xbuffer_target(fuzz_v2_wire)
xbuffer_enable_test_assertions(fuzz_v2_wire)
target_compile_options(fuzz_v2_wire PRIVATE -fsanitize=fuzzer)
target_link_options(fuzz_v2_wire PRIVATE -fsanitize=fuzzer)
target_link_libraries(fuzz_v2_wire PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
if(XBUFFER_FUZZ_INJECT_CRASH)
    target_compile_definitions(fuzz_v2_wire PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
endif()

set(XBUFFER_FUZZ_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/v2_wire")
add_test(NAME fuzz_v2_wire_seeds
    COMMAND $<TARGET_FILE:test_v2_fuzz> --write-corpus "${XBUFFER_FUZZ_SEEDS}")
set_tests_properties(fuzz_v2_wire_seeds PROPERTIES
    LABELS "fuzz" FIXTURES_SETUP fuzz_v2_wire_seeds)
# Fixed seed and run count, so the smoke is reproducible. A failure leaves
# crash-* in the test working directory.
add_test(NAME fuzz_v2_wire_smoke
    COMMAND $<TARGET_FILE:fuzz_v2_wire> -seed=1 -runs=20000 -max_len=262144
            -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_SEEDS}")
set_tests_properties(fuzz_v2_wire_smoke PROPERTIES
    LABELS "fuzz" FIXTURES_REQUIRED fuzz_v2_wire_seeds)

# Five more schemas (fixed arrays/enums/blobs, nested maps, nested vectors,
# optional values, one-of values); the first input byte picks the schema.
add_executable(fuzz_wire_schemas fuzz_wire_schemas.cpp)
configure_xbuffer_target(fuzz_wire_schemas)
xbuffer_enable_test_assertions(fuzz_wire_schemas)
target_compile_options(fuzz_wire_schemas PRIVATE -fsanitize=fuzzer)
target_link_options(fuzz_wire_schemas PRIVATE -fsanitize=fuzzer)
target_link_libraries(fuzz_wire_schemas PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
if(XBUFFER_FUZZ_INJECT_CRASH)
    target_compile_definitions(fuzz_wire_schemas PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
endif()

add_executable(fuzz_wire_schemas_seeds fuzz_wire_schemas.cpp)
configure_xbuffer_target(fuzz_wire_schemas_seeds)
xbuffer_enable_test_assertions(fuzz_wire_schemas_seeds)
target_compile_definitions(fuzz_wire_schemas_seeds PRIVATE XBUFFER_FUZZ_SEED_MAIN)

set(XBUFFER_FUZZ_SCHEMA_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/wire_schemas")
add_test(NAME fuzz_wire_schemas_seeds
    COMMAND $<TARGET_FILE:fuzz_wire_schemas_seeds> "${XBUFFER_FUZZ_SCHEMA_SEEDS}")
set_tests_properties(fuzz_wire_schemas_seeds PROPERTIES
    LABELS "fuzz" FIXTURES_SETUP fuzz_wire_schemas_seeds)
add_test(NAME fuzz_wire_schemas_smoke
    COMMAND $<TARGET_FILE:fuzz_wire_schemas> -seed=1 -runs=20000 -max_len=262144
            -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_SCHEMA_SEEDS}")
set_tests_properties(fuzz_wire_schemas_smoke PROPERTIES
    LABELS "fuzz" FIXTURES_REQUIRED fuzz_wire_schemas_seeds)

# Add-only type evolution, the in-place pair (docs/SCHEMA_EVOLUTION.md):
# three versions of one family read the same wire or shared delta body and
# must agree. Field lists: both backends.
add_executable(fuzz_schema_family fuzz_schema_family.cpp)
configure_xbuffer_target(fuzz_schema_family)
xbuffer_enable_test_assertions(fuzz_schema_family)
target_compile_options(fuzz_schema_family PRIVATE -fsanitize=fuzzer)
target_link_options(fuzz_schema_family PRIVATE -fsanitize=fuzzer)
target_link_libraries(fuzz_schema_family PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
if(XBUFFER_FUZZ_INJECT_CRASH)
    target_compile_definitions(fuzz_schema_family PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
endif()

add_executable(fuzz_schema_family_seeds fuzz_schema_family.cpp)
configure_xbuffer_target(fuzz_schema_family_seeds)
xbuffer_enable_test_assertions(fuzz_schema_family_seeds)
target_compile_definitions(fuzz_schema_family_seeds PRIVATE XBUFFER_FUZZ_SEED_MAIN)

set(XBUFFER_FUZZ_FAMILY_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/schema_family")
add_test(NAME fuzz_schema_family_seeds
    COMMAND $<TARGET_FILE:fuzz_schema_family_seeds> "${XBUFFER_FUZZ_FAMILY_SEEDS}")
set_tests_properties(fuzz_schema_family_seeds PROPERTIES
    LABELS "fuzz" FIXTURES_SETUP fuzz_schema_family_seeds)
add_test(NAME fuzz_schema_family_smoke
    COMMAND $<TARGET_FILE:fuzz_schema_family> -seed=1 -runs=20000 -max_len=65536
            -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_FAMILY_SEEDS}")
set_tests_properties(fuzz_schema_family_smoke PROPERTIES
    LABELS "fuzz" FIXTURES_REQUIRED fuzz_schema_family_seeds)

# Delta sync receiver (xbuffer_delta.hpp): try_apply_delta_verified against
# the full verification of a cloned replica; the first byte picks schema and
# mode. Seeds come from the replay build (--write-seeds).
add_executable(fuzz_delta_sync fuzz_delta_sync.cpp)
configure_xbuffer_target(fuzz_delta_sync)
xbuffer_enable_test_assertions(fuzz_delta_sync)
target_compile_options(fuzz_delta_sync PRIVATE -fsanitize=fuzzer)
target_link_options(fuzz_delta_sync PRIVATE -fsanitize=fuzzer)
target_link_libraries(fuzz_delta_sync PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
if(XBUFFER_FUZZ_INJECT_CRASH)
    target_compile_definitions(fuzz_delta_sync PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
endif()
set(XBUFFER_FUZZ_DELTA_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/delta_sync")
add_test(NAME fuzz_delta_sync_seeds
    COMMAND $<TARGET_FILE:fuzz_delta_sync_replay> --write-seeds "${XBUFFER_FUZZ_DELTA_SEEDS}")
set_tests_properties(fuzz_delta_sync_seeds PROPERTIES
    LABELS "fuzz" FIXTURES_SETUP fuzz_delta_sync_seeds)
add_test(NAME fuzz_delta_sync_smoke
    COMMAND $<TARGET_FILE:fuzz_delta_sync> -seed=1 -runs=20000 -max_len=65536
            -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_DELTA_SEEDS}")
set_tests_properties(fuzz_delta_sync_smoke PROPERTIES
    LABELS "fuzz" FIXTURES_REQUIRED fuzz_delta_sync_seeds)

# Shared delta receiver (XS 1.0, XReceiver::apply_sync): XCheck::admit against
# XCheck::full on a client view; the first byte picks the mode. Seeds come
# from the replay build (--write-seeds).
add_executable(fuzz_shared_delta fuzz_shared_delta.cpp)
configure_xbuffer_target(fuzz_shared_delta)
xbuffer_enable_test_assertions(fuzz_shared_delta)
target_compile_options(fuzz_shared_delta PRIVATE -fsanitize=fuzzer)
target_link_options(fuzz_shared_delta PRIVATE -fsanitize=fuzzer)
target_link_libraries(fuzz_shared_delta PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
if(XBUFFER_FUZZ_INJECT_CRASH)
    target_compile_definitions(fuzz_shared_delta PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
endif()
set(XBUFFER_FUZZ_SHARED_DELTA_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/shared_delta")
add_test(NAME fuzz_shared_delta_seeds
    COMMAND $<TARGET_FILE:fuzz_shared_delta_replay> --write-seeds "${XBUFFER_FUZZ_SHARED_DELTA_SEEDS}")
set_tests_properties(fuzz_shared_delta_seeds PROPERTIES
    LABELS "fuzz" FIXTURES_SETUP fuzz_shared_delta_seeds)
add_test(NAME fuzz_shared_delta_smoke
    COMMAND $<TARGET_FILE:fuzz_shared_delta> -seed=1 -runs=20000 -max_len=4096
            -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_SHARED_DELTA_SEEDS}")
set_tests_properties(fuzz_shared_delta_smoke PROPERTIES
    LABELS "fuzz" FIXTURES_REQUIRED fuzz_shared_delta_seeds)

# XIdIndex (xbuffer_id_index.hpp): any bytes as its table and counter, then any
# operations; the seeds come from its replay build.
add_executable(fuzz_id_index fuzz_id_index.cpp)
configure_xbuffer_target(fuzz_id_index)
xbuffer_enable_test_assertions(fuzz_id_index)
target_compile_options(fuzz_id_index PRIVATE -fsanitize=fuzzer)
target_link_options(fuzz_id_index PRIVATE -fsanitize=fuzzer)
target_link_libraries(fuzz_id_index PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
set(XBUFFER_FUZZ_ID_INDEX_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/id_index")
add_test(NAME fuzz_id_index_seeds
    COMMAND $<TARGET_FILE:fuzz_id_index_replay> --write-seeds "${XBUFFER_FUZZ_ID_INDEX_SEEDS}")
set_tests_properties(fuzz_id_index_seeds PROPERTIES
    LABELS "fuzz" FIXTURES_SETUP fuzz_id_index_seeds)
add_test(NAME fuzz_id_index_smoke
    COMMAND $<TARGET_FILE:fuzz_id_index> -seed=1 -runs=20000 -max_len=8192
            -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_ID_INDEX_SEEDS}")
set_tests_properties(fuzz_id_index_smoke PROPERTIES
    LABELS "fuzz" FIXTURES_REQUIRED fuzz_id_index_seeds)

# Schema evolution (xbuffer_evolution.hpp): receive of every lineage version,
# send to every version, handshake; the first input byte picks the mode.
# Server side: reflection backend only.
if(XBUFFER_TESTS_REFLECTION)
    add_executable(fuzz_schema_evolution fuzz_schema_evolution.cpp)
    configure_xbuffer_target(fuzz_schema_evolution)
    xbuffer_enable_test_assertions(fuzz_schema_evolution)
    target_compile_options(fuzz_schema_evolution PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_schema_evolution PRIVATE -fsanitize=fuzzer)
    target_link_libraries(fuzz_schema_evolution PRIVATE ${XBUFFER_FUZZER_LINK_LIBS})
    if(XBUFFER_FUZZ_INJECT_CRASH)
        target_compile_definitions(fuzz_schema_evolution PRIVATE XBUFFER_FUZZ_INJECT_CRASH)
    endif()

    add_executable(fuzz_schema_evolution_seeds fuzz_schema_evolution.cpp)
    configure_xbuffer_target(fuzz_schema_evolution_seeds)
    xbuffer_enable_test_assertions(fuzz_schema_evolution_seeds)
    target_compile_definitions(fuzz_schema_evolution_seeds PRIVATE XBUFFER_FUZZ_SEED_MAIN)

    set(XBUFFER_FUZZ_EVOLUTION_SEEDS "${CMAKE_CURRENT_BINARY_DIR}/seeds/schema_evolution")
    add_test(NAME fuzz_schema_evolution_seeds
        COMMAND $<TARGET_FILE:fuzz_schema_evolution_seeds> "${XBUFFER_FUZZ_EVOLUTION_SEEDS}")
    set_tests_properties(fuzz_schema_evolution_seeds PROPERTIES
        LABELS "fuzz" FIXTURES_SETUP fuzz_schema_evolution_seeds)
    add_test(NAME fuzz_schema_evolution_smoke
        COMMAND $<TARGET_FILE:fuzz_schema_evolution> -seed=1 -runs=20000 -max_len=65536
                -rss_limit_mb=2048 -timeout=30 "${XBUFFER_FUZZ_EVOLUTION_SEEDS}")
    set_tests_properties(fuzz_schema_evolution_smoke PROPERTIES
        LABELS "fuzz" FIXTURES_REQUIRED fuzz_schema_evolution_seeds)
endif()

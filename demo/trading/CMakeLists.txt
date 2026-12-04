# Trading demo (demo/trading/README.md). Built only with
# -DXBUFFER_BUILD_TRADING_DEMO=ON, on Linux and macOS (POSIX sockets and
# shared memory).
#
#   td_gateway   the feed gateway: a synthetic exchange as fixed-size message
#                packets, fencing by epoch, gap fills, the feed recording
#   td_state     the shard's state service: --role primary or replica; the
#                replica publishes into shared memory, writes checkpoints,
#                serves subscribers and takes over
#   td_state_v2  the same, built with version 2 of the state's schema
#                (include/td/schema_v2.hpp): the rolling upgrade drill
#   td_strategy  a shared memory reader (lease reads)
#   td_risk      a late joiner on the replica's shared deltas
#   td_replay    checkpoints + the recording: jump to any sequence number
#
# The schema is examples/trading/trading_schema.hpp.
if(WIN32)
    message(STATUS "trading demo: Linux and macOS only")
    return()
endif()

add_library(td_common STATIC src/net.cpp)
target_include_directories(td_common PUBLIC include "${PROJECT_SOURCE_DIR}/examples")
target_link_libraries(td_common PUBLIC xbuffer_common)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(td_common PUBLIC rt)  # shm_open before glibc 2.34
endif()

foreach(program gateway state strategy risk replay state_v2)
    if(program STREQUAL "state_v2")
        add_executable(td_state_v2 src/state.cpp)
        target_compile_definitions(td_state_v2 PRIVATE TD_SCHEMA_V2=1)
    else()
        add_executable(td_${program} src/${program}.cpp)
    endif()
    target_link_libraries(td_${program} PRIVATE td_common)
    set_target_properties(td_${program} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
endforeach()
# A long-running state service on Linux keeps the pages of a retired block
# (docs/USER_GUIDE.md section 9, storage tuning): it prefaulted them before the
# open, and a page given back would fault again when the block is reused.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(td_state PRIVATE XBUFFER_RETIRE_DISCARD_BYTES=0)
    target_compile_definitions(td_state_v2 PRIVATE XBUFFER_RETIRE_DISCARD_BYTES=0)
endif()

# The whole demo in about 35 seconds (tools/run_demo.sh): a primary killed, a
# controlled handover, a stalled primary fenced, each followed by a takeover;
# a rolling upgrade to version 2 of the schema; then the session's end checked
# in every process and every checkpoint replayed. Serial: it takes ports from
# 7480.
if(XBUFFER_BUILD_TESTS)
    add_test(NAME trading_demo
             COMMAND ${CMAKE_COMMAND} -E env PORT_BASE=7480 CHECKPOINT_MS=2000 PHASE_S=3
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh $<TARGET_FILE_DIR:td_state>
                     ${CMAKE_CURRENT_BINARY_DIR}/run)
    set_tests_properties(trading_demo PROPERTIES LABELS "demo" TIMEOUT 180 RUN_SERIAL TRUE)
endif()

# Game server demo (demo/gameserver/README.md). Built only with
# -DXBUFFER_BUILD_GAMESERVER_DEMO=ON. The servers use POSIX sockets: epoll on
# Linux, poll() elsewhere. On Windows only the client builds.
#
#   gs_logic    a logic node: shard threads with an event loop each, an IO thread,
#               write-behind saves to Redis
#   gs_logic_v1 the same source as the previous release (game_v1::Player), for
#               the rolling-upgrade scenario
#   gs_gateway  client connections, handshake, sessions, routing
#   gs_bot      load generator and end-to-end checks, on the client core
#   gs_client   a console game client on the client core (client_core.hpp):
#               POSIX or Winsock; gs_client_noexc builds it without exceptions
#               (-fno-exceptions, MSVC /EHs-c-)
#
# The schema is examples/game_server/game_schema.hpp.

# The client and the client core's unit tests: they compile auth.cpp and a
# transport themselves instead of linking gs_common, so the no-exception
# builds share no object with the servers' build (the library's configuration
# check refuses a mix of XBUFFER_NO_EXCEPTIONS values in one program).
function(gs_client_targets suffix)
    if(WIN32)
        set(transport src/transport_winsock.cpp)
    else()
        set(transport src/transport_posix.cpp)
    endif()
    add_executable(gs_client${suffix} src/client.cpp src/auth.cpp ${transport})
    add_executable(gs_client_tests${suffix} tests/client_tests.cpp src/auth.cpp)
    foreach(t gs_client${suffix} gs_client_tests${suffix})
        target_include_directories(${t} PRIVATE include "${PROJECT_SOURCE_DIR}/examples")
        target_link_libraries(${t} PRIVATE xbuffer_common)
        if(WIN32)
            target_link_libraries(${t} PRIVATE ws2_32)
            target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
        endif()
        if(suffix STREQUAL "_noexc")
            xbuffer_disable_exceptions(${t})
        endif()
        set_target_properties(${t} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
    endforeach()
    if(XBUFFER_BUILD_TESTS)
        add_test(NAME gameserver_client${suffix} COMMAND gs_client_tests${suffix})
        set_tests_properties(gameserver_client${suffix} PROPERTIES LABELS "demo")
    endif()
endfunction()

if(WIN32)
    # The game engine's build: no exceptions (tools/windows_client.sh).
    gs_client_targets(_noexc)
    message(STATUS "gameserver demo: Windows builds only gs_client_noexc and its unit tests")
    return()
endif()

gs_client_targets("")
gs_client_targets(_noexc)

add_library(gs_common STATIC src/net.cpp src/redis.cpp src/store.cpp src/admin.cpp src/auth.cpp)
target_include_directories(gs_common PUBLIC include "${PROJECT_SOURCE_DIR}/examples")
target_link_libraries(gs_common PUBLIC xbuffer_common)

foreach(program logic gateway bot)
    add_executable(gs_${program} src/${program}.cpp)
    target_link_libraries(gs_${program} PRIVATE gs_common)
    set_target_properties(gs_${program} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
endforeach()
add_executable(gs_logic_v1 src/logic.cpp)
target_compile_definitions(gs_logic_v1 PRIVATE GS_LOGIC_V1=1)
target_link_libraries(gs_logic_v1 PRIVATE gs_common)
set_target_properties(gs_logic_v1 PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)

# Unit tests of the building blocks (frames, RESP, metrics, admin requests,
# SHA-256 and the login tickets).
if(XBUFFER_BUILD_TESTS)
    add_executable(gs_unit_tests tests/unit_tests.cpp)
    target_link_libraries(gs_unit_tests PRIVATE gs_common)
    set_target_properties(gs_unit_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
    add_test(NAME gameserver_unit COMMAND gs_unit_tests)
    set_tests_properties(gameserver_unit PROPERTIES LABELS "demo")
endif()

# With redis-server installed: an end-to-end run (Redis, two logic nodes, a
# gateway and 100 bots for 5 seconds, with session resumes, migrations and
# the hostile-client checks), and the fault scenarios of tools/run_faults.sh
# (the ones in tools/faults_required.txt must pass).
find_program(GS_REDIS_SERVER redis-server)
if(GS_REDIS_SERVER)
    get_filename_component(gs_redis_dir "${GS_REDIS_SERVER}" DIRECTORY)
    find_program(GS_REDIS_CLI redis-cli HINTS "${gs_redis_dir}")
endif()
# run_demo.sh's startup (tools/test_run_demo.sh): it refuses a Redis it did not
# start, skips a port where one answers and gives the servers loopback; with
# redis-server and redis-cli, also a whole run beside a foreign Redis whose keys
# must stay. Serial: it takes ports from run_demo.sh's own range.
if(XBUFFER_BUILD_TESTS)
    set(gs_run_demo_redis "")
    if(GS_REDIS_SERVER AND GS_REDIS_CLI)
        set(gs_run_demo_redis ${GS_REDIS_SERVER} ${GS_REDIS_CLI})
    endif()
    add_test(NAME gameserver_run_demo_startup
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_run_demo.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh ${gs_run_demo_redis})
    set_tests_properties(gameserver_run_demo_startup PROPERTIES LABELS "demo" TIMEOUT 120 RUN_SERIAL TRUE)
endif()
if(XBUFFER_BUILD_TESTS AND GS_REDIS_SERVER AND GS_REDIS_CLI)
    # run_demo.sh picks a free port for its own Redis (from 6390).
    add_test(NAME gameserver_demo
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     GATEWAY_PORT=7195 NODE_PORT=7295 RECONNECTS=5 MIGRATIONS=5
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh $<TARGET_FILE_DIR:gs_bot> 100 5 10 2 2)
    set_tests_properties(gameserver_demo PROPERTIES LABELS "demo" TIMEOUT 120)
    # The bot's save check: a Redis it cannot reach fails a requested check,
    # --verify 0 never contacts Redis. Serial: run_demo.sh's Redis port range.
    add_test(NAME gameserver_bot_save_check
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     GATEWAY_PORT=7197 NODE_PORT=7297
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_bot_save_check.sh $<TARGET_FILE_DIR:gs_bot>)
    set_tests_properties(gameserver_bot_save_check PROPERTIES LABELS "demo" TIMEOUT 120 RUN_SERIAL TRUE)
    add_test(NAME gameserver_faults
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     GS_FAULTS_PORT=17000 OUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/faults
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_faults.sh $<TARGET_FILE_DIR:gs_bot> all)
    # Runs alone: 40,000 bots and the servers fill the machine.
    set_tests_properties(gameserver_faults PROPERTIES LABELS "demo" TIMEOUT 1800 RUN_SERIAL TRUE)
elseif(XBUFFER_BUILD_TESTS)
    message(STATUS "gameserver demo: redis-server and redis-cli not found, the end-to-end and fault tests are not registered")
endif()

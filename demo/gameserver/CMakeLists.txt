# Game server demo (demo/gameserver/README.md). Built only with
# -DXOFFSET_BUILD_GAMESERVER_DEMO=ON. POSIX sockets: epoll on Linux, poll() elsewhere.
#
#   gs_logic    a logic node: IO thread, shard threads, write-behind saves to Redis
#   gs_logic_v1 the same source as the previous release (game_v1::Player), for
#               the rolling-upgrade scenario
#   gs_gateway  client connections, handshake, sessions, routing
#   gs_bot      load generator and end-to-end checks
#
# The schema is examples/game_server/game_schema.hpp.

if(WIN32)
    message(STATUS "gameserver demo: POSIX only, skipped on Windows")
    return()
endif()

add_library(gs_common STATIC src/net.cpp src/redis.cpp src/store.cpp src/admin.cpp src/auth.cpp)
target_include_directories(gs_common PUBLIC include "${PROJECT_SOURCE_DIR}/examples")
target_link_libraries(gs_common PUBLIC xoffset_common)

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
if(XOFFSET_BUILD_TESTS)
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
if(XOFFSET_BUILD_TESTS AND GS_REDIS_SERVER)
    get_filename_component(gs_redis_dir "${GS_REDIS_SERVER}" DIRECTORY)
    find_program(GS_REDIS_CLI redis-cli HINTS "${gs_redis_dir}")
    add_test(NAME gameserver_demo
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_PORT=6395 GATEWAY_PORT=7195
                     NODE_PORT=7295 RECONNECTS=5 MIGRATIONS=5
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh $<TARGET_FILE_DIR:gs_bot> 100 5 10 2 2)
    set_tests_properties(gameserver_demo PROPERTIES LABELS "demo" TIMEOUT 120)
    add_test(NAME gameserver_faults
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     GS_FAULTS_PORT=17000 OUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/faults
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_faults.sh $<TARGET_FILE_DIR:gs_bot> all)
    # Runs alone: 40,000 bots and the servers fill the machine.
    set_tests_properties(gameserver_faults PROPERTIES LABELS "demo" TIMEOUT 1800 RUN_SERIAL TRUE)
elseif(XOFFSET_BUILD_TESTS)
    message(STATUS "gameserver demo: redis-server not found, the end-to-end and fault tests are not registered")
endif()

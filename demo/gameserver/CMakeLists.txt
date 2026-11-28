# Game server demo (demo/gameserver/README.md). Built only with
# -DXOFFSET_BUILD_GAMESERVER_DEMO=ON. POSIX sockets: epoll on Linux, poll() elsewhere.
#
#   gs_logic    a logic node: IO thread, shard threads, write-behind saves to Redis
#   gs_gateway  client connections, handshake, sessions, routing
#   gs_bot      load generator and end-to-end checks
#
# The schema is examples/game_server/game_schema.hpp.

if(WIN32)
    message(STATUS "gameserver demo: POSIX only, skipped on Windows")
    return()
endif()

add_library(gs_common STATIC src/net.cpp src/redis.cpp src/persister.cpp)
target_include_directories(gs_common PUBLIC include "${PROJECT_SOURCE_DIR}/examples")
target_link_libraries(gs_common PUBLIC xoffset_common)

foreach(program logic gateway bot)
    add_executable(gs_${program} src/${program}.cpp)
    target_link_libraries(gs_${program} PRIVATE gs_common)
    set_target_properties(gs_${program} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin/$<CONFIG>)
endforeach()

if(XOFFSET_BUILD_TESTS)
    add_test(NAME gameserver_redis_startup
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_run_demo.sh
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh)
    set_tests_properties(gameserver_redis_startup PROPERTIES LABELS "demo" TIMEOUT 20)
endif()

# An end-to-end run under CTest with Redis and its client: Redis, two
# logic nodes, a gateway and 100 bots for 5 seconds, with session resumes,
# migrations and the hostile-client checks.
find_program(GS_REDIS_SERVER redis-server)
find_program(GS_REDIS_CLI redis-cli)
if(XOFFSET_BUILD_TESTS AND GS_REDIS_SERVER AND GS_REDIS_CLI)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(gs_persistence_test tools/test_persistence.cpp)
    target_link_libraries(gs_persistence_test PRIVATE gs_common)
    add_test(NAME gameserver_persistence_recovery
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_persistence.py
                     ${GS_REDIS_SERVER} ${GS_REDIS_CLI} $<TARGET_FILE:gs_persistence_test> $<TARGET_FILE:gs_logic>)
    set_tests_properties(gameserver_persistence_recovery PROPERTIES LABELS "demo" TIMEOUT 90)
    add_test(NAME gameserver_migration_storage
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     REDIS_PORT=6397 GATEWAY_PORT=7197 NODE_PORT=7300
                     ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_migration_storage.py
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh $<TARGET_FILE_DIR:gs_bot>)
    set_tests_properties(gameserver_migration_storage PROPERTIES LABELS "demo" TIMEOUT 90)
    add_test(NAME gameserver_demo
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     REDIS_PORT=6395 GATEWAY_PORT=7195
                     NODE_PORT=7295 RECONNECTS=5 MIGRATIONS=5
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_demo.sh $<TARGET_FILE_DIR:gs_bot> 100 5 10 2 2)
    set_tests_properties(gameserver_demo PROPERTIES LABELS "demo" TIMEOUT 120)
    add_test(NAME gameserver_bot_save_check
             COMMAND ${CMAKE_COMMAND} -E env REDIS_SERVER=${GS_REDIS_SERVER} REDIS_CLI=${GS_REDIS_CLI}
                     REDIS_PORT=6396 GATEWAY_PORT=7196 NODE_PORT=7298
                     bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_bot_save_check.sh $<TARGET_FILE_DIR:gs_bot>)
    set_tests_properties(gameserver_bot_save_check PROPERTIES LABELS "demo" TIMEOUT 90)
elseif(XOFFSET_BUILD_TESTS)
    message(STATUS "gameserver demo: the end-to-end test needs redis-server and redis-cli")
endif()

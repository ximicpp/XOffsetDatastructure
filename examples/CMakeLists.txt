add_executable(helloworld helloworld.cpp)
configure_xbuffer_target(helloworld)

add_executable(stable_storage stable_storage.cpp)
configure_xbuffer_target(stable_storage)

add_executable(schema_handshake schema_handshake.cpp)
configure_xbuffer_target(schema_handshake)

add_executable(delta_sync_example delta_sync.cpp)
configure_xbuffer_target(delta_sync_example)

add_executable(shared_delta_example shared_delta.cpp)
configure_xbuffer_target(shared_delta_example)

# The demo prints std::meta and TypeLayout signatures and has no field lists:
# C++26 with the reflection backend only.
if(XBUFFER_CXX_STANDARD STREQUAL "26" AND NOT XBUFFER_SCHEMA_BACKEND STREQUAL "describe")
    add_executable(xbuffer_demo demo.cpp)
    configure_xbuffer_target(xbuffer_demo)
endif()

# The examples above run under CTest too, with assert() on, so an example that
# no longer matches the library fails the test run instead of going unnoticed.
if(XBUFFER_BUILD_TESTS)
    set(xbuffer_example_programs helloworld stable_storage schema_handshake
        delta_sync_example shared_delta_example)
    if(TARGET xbuffer_demo)
        list(APPEND xbuffer_example_programs xbuffer_demo)
    endif()
    foreach(example IN LISTS xbuffer_example_programs)
        xbuffer_enable_test_assertions(${example})
        add_test(NAME example_${example} COMMAND ${example})
        set_tests_properties(example_${example} PROPERTIES LABELS "examples")
    endforeach()
endif()

# Getting-started use cases (docs/GETTING_STARTED.md). Each is also built
# without exceptions (-fno-exceptions, MSVC /EHs-c-), as client engines are,
# and runs under CTest.
foreach(use_case server_to_client client_uplink server_to_server)
    add_executable(${use_case} ${use_case}.cpp)
    configure_xbuffer_target(${use_case})
    add_executable(${use_case}_noexc ${use_case}.cpp)
    configure_xbuffer_target(${use_case}_noexc)
    xbuffer_disable_exceptions(${use_case}_noexc)
    if(XBUFFER_BUILD_TESTS)
        add_test(NAME example_${use_case} COMMAND ${use_case})
        add_test(NAME example_${use_case}_noexc COMMAND ${use_case}_noexc)
        set_tests_properties(example_${use_case} example_${use_case}_noexc PROPERTIES LABELS "examples")
    endif()
endforeach()

# A game server in one process: gateway, logic shards on their own threads,
# storage and clients (docs/GAME_SERVER_ARCHITECTURE.md).
add_executable(game_server game_server/game_server.cpp)
configure_xbuffer_target(game_server)
if(XBUFFER_BUILD_TESTS)
    add_test(NAME example_game_server COMMAND game_server)
    set_tests_properties(example_game_server PROPERTIES LABELS "examples")
endif()

# A trading state service in one process: feed gateway, state primary,
# replica, a shared memory reader and a late joiner (examples/trading).
# The shared memory publication runs on Linux and macOS; elsewhere the
# example leaves it out (XBUFFER_SHM_PUBLISH=0).
add_executable(trading_state trading/trading_state.cpp)
configure_xbuffer_target(trading_state)
xbuffer_enable_test_assertions(trading_state)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(trading_state PRIVATE rt)  # shm_open before glibc 2.34
elseif(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    target_compile_definitions(trading_state PRIVATE XBUFFER_SHM_PUBLISH=0)
endif()
if(XBUFFER_BUILD_TESTS)
    add_test(NAME example_trading_state COMMAND trading_state)
    set_tests_properties(example_trading_state PROPERTIES LABELS "examples")
endif()

# Test host builds (XBUFFER_TEST_HOST): the examples also become test host modules.
xbuffer_test_host_modules()

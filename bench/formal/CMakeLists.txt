cmake_minimum_required(VERSION 3.30)
project(XBufferFormalHarness LANGUAGES CXX)

# XBuffer part of the R3 formal acceptance harness (meta-r3 serialization_comparison).
# Same compile settings as the R3 tree: GNU++26 for every translation unit,
# -O3 -DNDEBUG for the driver; competitor adapters stay out of the repository.
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
find_package(Threads REQUIRED)
option(SC_ENABLE_SANITIZERS "Separate adapter/header ASan+UBSan correctness profile" OFF)
if(SC_ENABLE_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()
# Instruction-count build for the CI performance gate (SC_IR_PHASE, see README.md).
# OFF leaves the timed region unchanged.
option(SC_IR_COUNT "Toggle callgrind collection around one run phase" OFF)

# In the repository the library is two levels up (bench/formal -> root).
get_filename_component(_sc_repo_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(SC_XBUFFER_SOURCE "${_sc_repo_root}" CACHE PATH "XBuffer source directory")
if(NOT EXISTS "${SC_XBUFFER_SOURCE}/xbuffer.hpp")
  message(FATAL_ERROR "SC_XBUFFER_SOURCE must name an XBuffer source directory")
endif()

set(XBUFFER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(XBUFFER_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(XBUFFER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(XBUFFER_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${SC_XBUFFER_SOURCE}" "${CMAKE_BINARY_DIR}/xbuffer-interface" EXCLUDE_FROM_ALL)
# The library declares strict c++26 in its interface. The harness deliberately
# selects GNU++26 for every runtime; keep reflection, expansion and runtime
# options, remove only the conflicting dialect spelling.
get_target_property(_sc_xbuffer_options xbuffer_common INTERFACE_COMPILE_OPTIONS)
if(_sc_xbuffer_options)
  list(REMOVE_ITEM _sc_xbuffer_options "-std=c++26")
  set_property(TARGET xbuffer_common PROPERTY INTERFACE_COMPILE_OPTIONS "${_sc_xbuffer_options}")
endif()

add_executable(sc_xbuffer driver.cpp)
target_include_directories(sc_xbuffer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(sc_xbuffer PRIVATE "SC_ADAPTER_HEADER=\"adapters/xbuffer/adapter.hpp\"" "SC_ADAPTER_TYPE=sc::XBufferAdapter")
target_compile_options(sc_xbuffer PRIVATE -O3 -DNDEBUG -Wall -Wextra -Wpedantic)
target_link_libraries(sc_xbuffer PRIVATE Threads::Threads XBuffer::xbuffer)
set_target_properties(sc_xbuffer PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
if(SC_IR_COUNT)
  find_path(VALGRIND_INCLUDE valgrind/callgrind.h REQUIRED)
  target_include_directories(sc_xbuffer SYSTEM PRIVATE ${VALGRIND_INCLUDE})
  target_compile_definitions(sc_xbuffer PRIVATE SC_IR_COUNT=1)
endif()

enable_testing()
add_executable(sc_model_contract tests/contracts/model_contract.cpp)
target_include_directories(sc_model_contract PRIVATE include)
target_compile_options(sc_model_contract PRIVATE -O2 -Wall -Wextra -Wpedantic)
set_target_properties(sc_model_contract PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME model_contract COMMAND sc_model_contract)
add_executable(sc_view_contract tests/view_contract.cpp)
target_include_directories(sc_view_contract PRIVATE include)
target_compile_options(sc_view_contract PRIVATE -O2 -Wall -Wextra -Wpedantic)
set_target_properties(sc_view_contract PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME view_contract COMMAND sc_view_contract)

function(sc_driver_contract name source)
  add_executable(${name} ${source})
  foreach(prop IN ITEMS INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES)
    get_target_property(settings sc_xbuffer ${prop})
    if(settings)
      set_property(TARGET ${name} PROPERTY ${prop} "${settings}")
    endif()
  endforeach()
  set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME ${name} COMMAND ${name})
endfunction()
sc_driver_contract(sc_xbuffer_contract tests/contracts/adapter_contract.cpp)
sc_driver_contract(sc_xbuffer_resource tests/contracts/resource_failure.cpp)

# Windows x64 cross build on Linux with MinGW-w64 GCC (posix threads, libstdc++).
# GCC 16 builds the C++26 reflection library; older MinGW GCC (12 and newer)
# builds it with XBUFFER_CXX_STANDARD=20 or 23 (the XBUFFER_RECORD field lists).
# The top-level build links programs statically on MinGW, so CTest runs them
# through wine when it is installed.
#
#   cmake -S . -B build/mingw -G Ninja [-DXBUFFER_CXX_STANDARD=20] \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64-x86_64.cmake
#
# The compiler is searched in $XBUFFER_MINGW_ROOT/bin, then /opt/mingw-gcc16/bin
# (the toolchain tools/build_mingw_toolchain.sh builds), then PATH. Debian and
# Ubuntu name their posix-thread compiler with a -posix suffix; the win32-thread
# one lacks std::thread. Distribution MinGW GCC older than 16 has no reflection.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(XBUFFER_MINGW_TRIPLE x86_64-w64-mingw32)
set(XBUFFER_MINGW_HINTS "")
if(DEFINED ENV{XBUFFER_MINGW_ROOT})
    list(APPEND XBUFFER_MINGW_HINTS "$ENV{XBUFFER_MINGW_ROOT}/bin")
endif()
list(APPEND XBUFFER_MINGW_HINTS /opt/mingw-gcc16/bin)
find_program(XBUFFER_MINGW_CXX NAMES ${XBUFFER_MINGW_TRIPLE}-g++-posix ${XBUFFER_MINGW_TRIPLE}-g++
    HINTS ${XBUFFER_MINGW_HINTS} REQUIRED)
set(CMAKE_CXX_COMPILER "${XBUFFER_MINGW_CXX}")
get_filename_component(XBUFFER_MINGW_BIN "${XBUFFER_MINGW_CXX}" DIRECTORY)
find_program(XBUFFER_MINGW_WINDRES NAMES ${XBUFFER_MINGW_TRIPLE}-windres HINTS "${XBUFFER_MINGW_BIN}")
if(XBUFFER_MINGW_WINDRES)
    set(CMAKE_RC_COMPILER "${XBUFFER_MINGW_WINDRES}")
endif()
get_filename_component(XBUFFER_MINGW_PREFIX "${XBUFFER_MINGW_BIN}" DIRECTORY)
set(CMAKE_FIND_ROOT_PATH "${XBUFFER_MINGW_PREFIX}/${XBUFFER_MINGW_TRIPLE}" /usr/${XBUFFER_MINGW_TRIPLE})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
find_program(XBUFFER_WINE NAMES wine wine64)
if(XBUFFER_WINE)
    set(CMAKE_CROSSCOMPILING_EMULATOR "${XBUFFER_WINE}")
endif()

# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.24)
project(gt6mac LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

# gt6vol has zero external library requirements (auto-uses ZLIB when present, built-in RFC 1951 fallback otherwise).
add_subdirectory(tools/gt6vol)

# gt6unpack requires ZLIB (desktop CLI tool; skipped when cross-compiling for iOS or on Windows without zlib).
if(NOT IOS)
    find_package(ZLIB QUIET)
    if(ZLIB_FOUND)
        add_subdirectory(tools/gt6unpack)
    endif()
endif()

# The game port: the translated program plus ps3recomp's runtime, built into one native
# executable. Needs a translated tree outside the repository (port/CMakeLists.txt).
option(GT6_BUILD_PORT "Build the game port (needs GT6_TREE)" OFF)
if(GT6_BUILD_PORT)
    add_subdirectory(port)
endif()

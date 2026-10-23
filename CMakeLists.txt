cmake_minimum_required(VERSION 3.20)

project(blazedb LANGUAGES CXX)

# Without a build type, CMake compiles with no optimizations at all. A database server
# should be fast by default: -O2, with debug symbols for profiling and crash reports.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Lets editors and clangd find include paths and compiler flags.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(blazedb
    src/access_control.cpp
    src/acl_commands.cpp
    src/aof.cpp
    src/blocked_clients.cpp
    src/command_helpers.cpp
    src/commands.cpp
    src/config.cpp
    src/connection.cpp
    src/database.cpp
    src/files.cpp
    src/geo.cpp
    src/geo_commands.cpp
    src/glob.cpp
    src/listpack.cpp
    src/main.cpp
    src/rdb.cpp
    src/replication.cpp
    src/resp.cpp
    src/server.cpp
    src/sha256.cpp
    src/sorted_set.cpp
    src/stream.cpp
)

target_compile_options(blazedb PRIVATE -Wall -Wextra -Wpedantic)

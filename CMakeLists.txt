cmake_minimum_required(VERSION 3.20)

project(blazedb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Lets editors and clangd find include paths and compiler flags.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(blazedb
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
    src/main.cpp
    src/rdb.cpp
    src/replication.cpp
    src/resp.cpp
    src/server.cpp
    src/sorted_set.cpp
    src/stream.cpp
)

target_compile_options(blazedb PRIVATE -Wall -Wextra -Wpedantic)

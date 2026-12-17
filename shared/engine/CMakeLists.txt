# Shared C++17 simulation + game protocol core.
# Compiled into the Android native engine, the Web WASM target (future) and
# linked by server/src as the authoritative game server.
cmake_minimum_required(VERSION 3.16)
project(infinityedge-core LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(ZLIB REQUIRED)

add_library(ie_core STATIC
  src/json.cpp
  src/gzip.cpp
  src/proto.cpp
  src/sim_octree.cpp
  src/sim_objects.cpp
  src/sim_game.cpp
  src/ai.cpp
  src/match.cpp
  src/config_loader.cpp
)
target_include_directories(ie_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(ie_core PUBLIC ZLIB::ZLIB)
target_compile_options(ie_core PRIVATE -Wall -Wextra)

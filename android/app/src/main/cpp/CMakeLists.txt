cmake_minimum_required(VERSION 3.22.1)
project(infinityedge LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

find_package(game-activity REQUIRED CONFIG)
find_library(ANDROID_LIB android)
find_library(LOG_LIB log)
find_library(JNI_LIB jnigraphics)
find_library(VULKAN_LIB vulkan)

set(SHARED_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../../../shared)
set(IE_ASSET_STAGE ${CMAKE_CURRENT_LIST_DIR}/../../../../build/generated/ieAssets)

add_subdirectory(${SHARED_ROOT}/engine ${CMAKE_CURRENT_BINARY_DIR}/ie_core)

add_library(infinityedge SHARED
  native_main.cpp
  vulkan_renderer.cpp
  asset_loader.cpp
  engine_host.cpp
)
target_include_directories(infinityedge PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}
  ${SHARED_ROOT}/engine/include
  ${SHARED_ROOT}/engine/src
  ${SHARED_ROOT}/third_party
)
target_compile_options(infinityedge PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(infinityedge PRIVATE
  ie_core
  game-activity::game-activity_static
  ${ANDROID_LIB}
  ${LOG_LIB}
  ${JNI_LIB}
  ${VULKAN_LIB}
)
# GameActivity's native glue exports GameActivity_onCreate and calls our
# android_main(); force the archive symbol in so Java's dlsym succeeds.
target_link_options(infinityedge PRIVATE
  "-Wl,-u,GameActivity_onCreate"
  "-Wl,-u,Java_com_google_androidgamesdk_GameActivity_initializeNativeCode")

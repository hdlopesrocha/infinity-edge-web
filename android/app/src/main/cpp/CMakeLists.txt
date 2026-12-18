cmake_minimum_required(VERSION 3.22.1)
project(infinityedge LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

find_package(game-activity REQUIRED CONFIG)
find_package(games-frame-pacing REQUIRED CONFIG)
find_library(ANDROID_LIB android)
find_library(LOG_LIB log)
find_library(JNI_LIB jnigraphics)
find_library(VULKAN_LIB vulkan)
find_library(DL_LIB dl)

set(SHARED_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../../../shared)
set(IE_ASSET_STAGE ${CMAKE_CURRENT_LIST_DIR}/../../../../build/generated/ieAssets)

add_subdirectory(${SHARED_ROOT}/engine ${CMAKE_CURRENT_BINARY_DIR}/ie_core)

# ---------------------------------------------------------------- WebRTC (host + guest)
# Browser-hosted multiplayer rooms use WebRTC data channels. mbedTLS (DTLS
# backend) and libdatachannel (data channels only: no media, no built-in
# WebSocket) are fetched once into android/app/build/webrtc-deps by
# tools/prepare-android-webrtc.mjs (Gradle prepareWebRtcDeps task) and built
# per ABI as static libraries. No third-party binaries are committed.
set(IE_WEBRTC_DEPS "${CMAKE_CURRENT_LIST_DIR}/../../build/webrtc-deps" CACHE PATH
    "Shared mbedtls/libdatachannel source cache")
if(NOT EXISTS "${IE_WEBRTC_DEPS}/mbedtls/CMakeLists.txt" OR
   NOT EXISTS "${IE_WEBRTC_DEPS}/datachannel/CMakeLists.txt")
  message(FATAL_ERROR "WebRTC deps missing: run node tools/prepare-android-webrtc.mjs ${IE_WEBRTC_DEPS}")
endif()
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
# libdatachannel's MbedTLS DTLS transport references the DTLS-SRTP API even
# when media is disabled; enable it in mbedTLS's default config before build.
file(READ "${IE_WEBRTC_DEPS}/mbedtls/include/mbedtls/mbedtls_config.h" _ie_mbed_cfg)
string(REPLACE "//#define MBEDTLS_SSL_DTLS_SRTP" "#define MBEDTLS_SSL_DTLS_SRTP" _ie_mbed_cfg "${_ie_mbed_cfg}")
file(WRITE "${IE_WEBRTC_DEPS}/mbedtls/include/mbedtls/mbedtls_config.h" "${_ie_mbed_cfg}")
add_subdirectory("${IE_WEBRTC_DEPS}/mbedtls" "${CMAKE_CURRENT_BINARY_DIR}/mbedtls" EXCLUDE_FROM_ALL)
if(NOT TARGET MbedTLS::MbedTLS)
  add_library(MbedTLS::MbedTLS INTERFACE IMPORTED)
  target_link_libraries(MbedTLS::MbedTLS INTERFACE mbedtls mbedx509 mbedcrypto)
  target_include_directories(MbedTLS::MbedTLS INTERFACE "${IE_WEBRTC_DEPS}/mbedtls/include")
endif()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(NO_MEDIA ON CACHE BOOL "" FORCE)
set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(USE_SYSTEM_USRSCTP OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_JUICE OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_PLOG OFF CACHE BOOL "" FORCE)
add_subdirectory("${IE_WEBRTC_DEPS}/datachannel" "${CMAKE_CURRENT_BINARY_DIR}/datachannel" EXCLUDE_FROM_ALL)
target_link_libraries(datachannel PRIVATE MbedTLS::MbedTLS)
target_link_libraries(datachannel-static PRIVATE MbedTLS::MbedTLS)

add_library(infinityedge SHARED
  native_main.cpp
  vulkan_renderer.cpp
  asset_loader.cpp
  engine_host.cpp
  performance_hint.cpp
  webrtc_guest.cpp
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
  games-frame-pacing::swappy_static
  datachannel
  MbedTLS::MbedTLS
  ${ANDROID_LIB}
  ${LOG_LIB}
  ${JNI_LIB}
  ${DL_LIB}
  ${VULKAN_LIB}
)
# GameActivity's native glue exports GameActivity_onCreate and calls our
# android_main(); force the archive symbol in so Java's dlsym succeeds.
target_link_options(infinityedge PRIVATE
  "-Wl,-u,GameActivity_onCreate"
  "-Wl,-u,Java_com_google_androidgamesdk_GameActivity_initializeNativeCode")

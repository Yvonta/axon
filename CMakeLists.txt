cmake_minimum_required(VERSION 3.16)
project(axon C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(AXON_ASAN "Build with AddressSanitizer/UBSan" OFF)

find_package(Threads REQUIRED)

find_library(WEBSOCKETS_LIBRARY NAMES websockets REQUIRED)
find_library(CJSON_LIBRARY NAMES cjson REQUIRED)
find_path(CJSON_INCLUDE_DIR NAMES cjson/cJSON.h REQUIRED)
find_library(CURL_LIB NAMES curl REQUIRED)
find_library(SSL_LIB NAMES ssl REQUIRED)
find_library(CRYPTO_LIB NAMES crypto REQUIRED)
find_library(ARGON2_LIB NAMES argon2 REQUIRED)
find_library(NGHTTP2_LIB NAMES nghttp2)

add_executable(axon
  src/main.c
  src/app.c
  src/config.c
  src/commons.c
  src/linkedlist.c
  src/log.c
  src/buspackage.c
  src/packagering.c
  src/wssession.c
  src/wssessionmanager.c
  src/websocketserver.c
  src/yvontaapi.c
  src/speech.c
  src/map.c
  src/physics.c
  src/reality.c
)

target_include_directories(axon PRIVATE src ${CJSON_INCLUDE_DIR})
target_compile_options(axon PRIVATE -Wall -Wextra)
target_link_libraries(axon PRIVATE
  Threads::Threads
  ${WEBSOCKETS_LIBRARY}
  ${CURL_LIB}
  ${CJSON_LIBRARY}
  ${SSL_LIB} ${CRYPTO_LIB}
  m z
)
# nghttp2 only when found: a NOTFOUND variable on the link
# line is a hard CMake error on machines without the
# nghttp2 dev library (adaptation of Dirk's fix, 2026-12-26).
if(NGHTTP2_LIB)
  target_link_libraries(axon PRIVATE ${NGHTTP2_LIB})
endif()

if(AXON_ASAN)
  target_compile_options(axon PRIVATE -fsanitize=address,undefined -g)
  target_link_options(axon PRIVATE -fsanitize=address,undefined)
endif()

install(TARGETS axon RUNTIME DESTINATION bin)

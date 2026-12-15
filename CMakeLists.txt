cmake_minimum_required(VERSION 3.16)
project(axon C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(AXON_ASAN "Build with AddressSanitizer/UBSan" OFF)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)

find_library(WEBSOCKETS_LIBRARY NAMES websockets REQUIRED)
find_library(CURL_LIBRARY NAMES curl REQUIRED)
find_library(NGHTTP2_LIBRARY NAMES nghttp2 REQUIRED)
find_library(CJSON_LIBRARY NAMES cjson REQUIRED)
find_path(CJSON_INCLUDE_DIR NAMES cjson/cJSON.h REQUIRED)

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
  src/reality.c
)

target_include_directories(axon PRIVATE src ${CJSON_INCLUDE_DIR})
target_compile_options(axon PRIVATE -Wall -Wextra)
target_link_libraries(axon PRIVATE
  Threads::Threads
  ${WEBSOCKETS_LIBRARY}
  ${CURL_LIBRARY}
  ${NGHTTP2_LIBRARY}
  OpenSSL::SSL
  OpenSSL::Crypto
  ${CJSON_LIBRARY}
  ZLIB::ZLIB
  z
  m
)

if(AXON_ASAN)
  target_compile_options(axon PRIVATE -fsanitize=address,undefined -g)
  target_link_options(axon PRIVATE -fsanitize=address,undefined)
endif()

install(TARGETS axon RUNTIME DESTINATION bin)

set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGE_NAME "yvonta-axon")
set(CPACK_PACKAGE_VERSION "0.0.1")
set(CPACK_PACKAGE_CONTACT "dirkjan@yvonta.com")
include(CPack)

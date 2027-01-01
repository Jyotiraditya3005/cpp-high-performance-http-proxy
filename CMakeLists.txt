cmake_minimum_required(VERSION 3.20)
project(HighPerformanceHTTPProxy VERSION 2.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "Linux only (epoll). On Windows use WSL2; on macOS use Docker.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(SANITIZE "" CACHE STRING "Sanitizers, e.g. address,undefined or thread")
option(REQUIRE_TESTS "Fail configuration if GoogleTest is missing (use in CI)" OFF)
option(COVERAGE "Build with gcov instrumentation" OFF)
option(FUZZ "Build libFuzzer harnesses (Clang only)" OFF)
option(WERROR "Treat warnings as errors" OFF)

if(SANITIZE)
  add_compile_options(-fsanitize=${SANITIZE} -g -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${SANITIZE})
endif()
if(COVERAGE)
  add_compile_options(--coverage -fprofile-update=atomic -O0 -g)  # atomic: the code is multithreaded, plain counters go negative
  add_link_options(--coverage)
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

add_library(proxy_core
  src/util.cpp src/logger.cpp src/metrics.cpp src/socket_manager.cpp src/http_common.cpp
  src/chunked.cpp src/request_parser.cpp src/response_parser.cpp src/cache_manager.cpp
  src/toml.cpp src/config.cpp src/thread_pool.cpp src/resolver.cpp src/limiter.cpp
  src/auth.cpp src/upstream.cpp src/gateway.cpp src/shared.cpp src/http_forwarder.cpp
  src/connection_handler.cpp src/event_loop.cpp src/admin_server.cpp src/proxy_server.cpp)
target_include_directories(proxy_core PUBLIC include)
target_compile_definitions(proxy_core PUBLIC _GNU_SOURCE)
target_compile_options(proxy_core PRIVATE -Wall -Wextra -Wpedantic)
if(WERROR)
  target_compile_options(proxy_core PRIVATE -Werror)
endif()
target_link_libraries(proxy_core PUBLIC Threads::Threads OpenSSL::Crypto)

add_executable(http_proxy src/main.cpp)
target_link_libraries(http_proxy PRIVATE proxy_core)
install(TARGETS http_proxy RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
  find_package(GTest)
  if(GTest_FOUND)
    include(GoogleTest)
    file(GLOB TEST_SOURCES CONFIGURE_DEPENDS tests/test_*.cpp)
    add_executable(proxy_tests ${TEST_SOURCES} tests/support.cpp)
    target_link_libraries(proxy_tests PRIVATE proxy_core GTest::gtest_main)
    gtest_discover_tests(proxy_tests DISCOVERY_TIMEOUT 60)
  elseif(REQUIRE_TESTS)
    message(FATAL_ERROR "GoogleTest not found and REQUIRE_TESTS=ON (sudo apt install libgtest-dev)")
  else()
    message(WARNING "GoogleTest not found; tests skipped (sudo apt install libgtest-dev)")
  endif()
endif()

if(FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "FUZZ=ON needs Clang (cmake -DCMAKE_CXX_COMPILER=clang++)")
  endif()
  foreach(target IN ITEMS request_parser response_parser chunked toml cache_control)
    add_executable(fuzz_${target} fuzz/fuzz_${target}.cpp)
    target_link_libraries(fuzz_${target} PRIVATE proxy_core)
    target_compile_options(fuzz_${target} PRIVATE -fsanitize=fuzzer,address,undefined -g)
    target_link_options(fuzz_${target} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()

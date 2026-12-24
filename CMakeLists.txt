cmake_minimum_required(VERSION 3.24)
project(creator_exchange CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(CX_NATIVE "Tune for this machine's CPU" OFF)
set(CX_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")

find_package(Threads REQUIRED)

add_library(cx src/engine.cpp src/journal.cpp src/feed.cpp src/server.cpp src/market.cpp)
target_include_directories(cx PUBLIC include)
target_link_libraries(cx PUBLIC Threads::Threads)
target_compile_options(cx PUBLIC -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  target_compile_options(cx PUBLIC $<IF:$<BOOL:${CX_NATIVE}>,-march=native,-march=x86-64-v3>)
endif()
if(CX_SANITIZE)
  target_compile_options(cx PUBLIC -fsanitize=${CX_SANITIZE} -fno-sanitize-recover=all -g)
  target_link_options(cx PUBLIC -fsanitize=${CX_SANITIZE})
endif()

foreach(app server loadgen viewer simulate)
  add_executable(cx_${app} apps/${app}.cpp)
  target_link_libraries(cx_${app} PRIVATE cx)
endforeach()

add_executable(cx_bench bench/bench.cpp)
target_link_libraries(cx_bench PRIVATE cx)

include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926)
FetchContent_MakeAvailable(googletest)

enable_testing()
include(GoogleTest)
add_executable(cx_tests
  tests/test_components.cpp tests/test_engine.cpp tests/test_fuzz.cpp
  tests/test_journal.cpp tests/test_network.cpp)
target_link_libraries(cx_tests PRIVATE cx GTest::gtest_main)
gtest_discover_tests(cx_tests)

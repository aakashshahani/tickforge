cmake_minimum_required(VERSION 3.20)
project(tickforge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(tickforge INTERFACE)
target_include_directories(tickforge INTERFACE include)
target_compile_options(tickforge INTERFACE -Wall -Wextra -Wpedantic
                       $<$<CONFIG:Release>:-O3 -march=native>)

add_library(doctest INTERFACE)
target_include_directories(doctest SYSTEM INTERFACE third_party)

enable_testing()
add_executable(tests tests/main.cpp tests/test_matching.cpp tests/test_itch.cpp)
target_link_libraries(tests PRIVATE tickforge doctest)
add_test(NAME tests COMMAND tests)

add_executable(bench_match bench/bench_match.cpp)
target_link_libraries(bench_match PRIVATE tickforge)

find_package(ZLIB REQUIRED)
add_executable(itch_replay tools/itch_replay.cpp)
target_link_libraries(itch_replay PRIVATE tickforge ZLIB::ZLIB)

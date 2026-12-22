cmake_minimum_required(VERSION 3.20)
project(tickforge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Release code is tuned for the CPU it is built on, which the README's benchmarks assume.
# Turn this off for a binary that has to run on another machine.
option(TICKFORGE_NATIVE "Tune release builds for this CPU (-march=native)" ON)
set(TICKFORGE_ARCH "")
if(TICKFORGE_NATIVE)
  set(TICKFORGE_ARCH -march=native)
endif()

add_library(tickforge INTERFACE)
target_include_directories(tickforge INTERFACE include)
target_compile_options(tickforge INTERFACE -Wall -Wextra -Wpedantic
                       $<$<CONFIG:Release>:-O3 ${TICKFORGE_ARCH}>)

add_library(doctest INTERFACE)
target_include_directories(doctest SYSTEM INTERFACE third_party)

enable_testing()
add_executable(tests tests/main.cpp tests/test_matching.cpp tests/test_itch.cpp tests/test_level_book.cpp tests/test_queue_sim.cpp tests/test_surveillance.cpp tests/test_journal.cpp tests/test_coinbase.cpp tests/test_agents.cpp)
target_link_libraries(tests PRIVATE tickforge doctest simdjson ZLIB::ZLIB)
add_test(NAME tests COMMAND tests)

add_executable(bench_match bench/bench_match.cpp)
target_link_libraries(bench_match PRIVATE tickforge)

find_package(ZLIB REQUIRED)
add_executable(itch_replay tools/itch_replay.cpp)
target_link_libraries(itch_replay PRIVATE tickforge ZLIB::ZLIB)

# simdjson is vendored as its single-header release; built once as a static library
add_library(simdjson STATIC third_party/simdjson/simdjson.cpp)
target_include_directories(simdjson SYSTEM PUBLIC third_party/simdjson)
target_compile_options(simdjson PRIVATE $<$<CONFIG:Release>:-O3 ${TICKFORGE_ARCH}>)

add_executable(cb_replay tools/cb_replay.cpp)
target_link_libraries(cb_replay PRIVATE tickforge simdjson ZLIB::ZLIB)

add_executable(backtest tools/backtest.cpp)
target_link_libraries(backtest PRIVATE tickforge simdjson ZLIB::ZLIB)

add_executable(surveil tools/surveil.cpp)
target_link_libraries(surveil PRIVATE tickforge simdjson ZLIB::ZLIB)

add_executable(agent_sim tools/agent_sim.cpp)
target_link_libraries(agent_sim PRIVATE tickforge simdjson ZLIB::ZLIB)

add_executable(failover tools/failover.cpp)
target_link_libraries(failover PRIVATE tickforge)

# Python module (optional): cmake -DTICKFORGE_PYTHON=ON -DPython_EXECUTABLE=.venv/bin/python
option(TICKFORGE_PYTHON "Build the Python extension" OFF)
if(TICKFORGE_PYTHON)
  find_package(Python 3.8 COMPONENTS Interpreter Development.Module REQUIRED)
  if(NOT pybind11_DIR)
    # pass -Dpybind11_DIR=$(python -m pybind11 --cmakedir) when using a virtualenv:
    # CMake resolves the venv's python symlink to the system one
    execute_process(COMMAND "${Python_EXECUTABLE}" -m pybind11 --cmakedir
                    OUTPUT_VARIABLE pybind11_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
  endif()
  find_package(pybind11 CONFIG REQUIRED)
  set_target_properties(simdjson PROPERTIES POSITION_INDEPENDENT_CODE ON)
  pybind11_add_module(_tickforge python/bindings.cpp)
  target_link_libraries(_tickforge PRIVATE tickforge simdjson ZLIB::ZLIB)
  set_target_properties(_tickforge PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/python/tickforge)
endif()

# Fuzz targets (optional): -DTICKFORGE_FUZZ=ON. With clang they are real libFuzzer
# binaries; with GCC they link fuzz/driver.cpp, a simple random mutator, instead.
option(TICKFORGE_FUZZ "Build the fuzz targets" OFF)
if(TICKFORGE_FUZZ)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(fuzz_flags -fsanitize=fuzzer,address,undefined)
  else()
    set(fuzz_flags -fsanitize=address,undefined)
  endif()
  foreach(t itch coinbase engine)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      add_executable(fuzz_${t} fuzz/fuzz_${t}.cpp)
    else()
      add_executable(fuzz_${t} fuzz/fuzz_${t}.cpp fuzz/driver.cpp)
    endif()
    target_compile_options(fuzz_${t} PRIVATE ${fuzz_flags} -fno-sanitize-recover=all -g)
    target_link_options(fuzz_${t} PRIVATE ${fuzz_flags})
    target_link_libraries(fuzz_${t} PRIVATE tickforge simdjson ZLIB::ZLIB)
  endforeach()
endif()

add_executable(replicate tools/replicate.cpp)
target_link_libraries(replicate PRIVATE tickforge)

add_executable(bench_compare bench/bench_compare.cpp)
target_link_libraries(bench_compare PRIVATE tickforge)

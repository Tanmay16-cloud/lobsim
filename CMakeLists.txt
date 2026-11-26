cmake_minimum_required(VERSION 3.20)
project(lobsim VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LOBSIM_BUILD_TESTS "Build the unit tests" ON)
option(LOBSIM_BUILD_BENCH "Build the benchmarks" ON)

# The engine is header-only so the listener and hot paths inline across
# what would otherwise be translation-unit boundaries.
add_library(lobsim INTERFACE)
add_library(lobsim::lobsim ALIAS lobsim)
target_include_directories(lobsim INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(lobsim INTERFACE cxx_std_20)
find_package(Threads REQUIRED)
target_link_libraries(lobsim INTERFACE Threads::Threads)

add_library(lobsim_warnings INTERFACE)
if(MSVC)
  target_compile_options(lobsim_warnings INTERFACE /W4 /permissive- /utf-8)
else()
  target_compile_options(lobsim_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                                                   -Wno-sign-conversion)
endif()

if(LOBSIM_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(lobsim_tests
    tests/order_book_test.cpp
    tests/differential_test.cpp
    tests/order_types_test.cpp
    tests/perf_structures_test.cpp
    tests/pipeline_test.cpp
    tests/sim_test.cpp
    tests/pool_test.cpp)
  target_link_libraries(lobsim_tests PRIVATE lobsim lobsim_warnings GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(lobsim_tests DISCOVERY_TIMEOUT 60)

  # Replaces the global operator new, so it needs a binary of its own.
  add_executable(lobsim_alloc_tests tests/alloc_test.cpp)
  target_link_libraries(lobsim_alloc_tests PRIVATE lobsim lobsim_warnings GTest::gtest_main)
  gtest_discover_tests(lobsim_alloc_tests DISCOVERY_TIMEOUT 60)
endif()

if(LOBSIM_BUILD_BENCH)
  add_executable(bench_book bench/bench_book.cpp)
  target_link_libraries(bench_book PRIVATE lobsim lobsim_warnings)
  add_executable(bench_pipeline bench/bench_pipeline.cpp)
  target_link_libraries(bench_pipeline PRIVATE lobsim lobsim_warnings)
endif()

add_executable(lobsim_replay tools/lobsim_replay.cpp)
target_link_libraries(lobsim_replay PRIVATE lobsim lobsim_warnings)

add_executable(lobsim_sim tools/lobsim_sim.cpp)
target_link_libraries(lobsim_sim PRIVATE lobsim lobsim_warnings)
add_executable(lobsim_experiments tools/lobsim_experiments.cpp)
target_link_libraries(lobsim_experiments PRIVATE lobsim lobsim_warnings)

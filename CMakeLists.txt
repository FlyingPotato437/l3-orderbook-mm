cmake_minimum_required(VERSION 3.20)
project(l3_orderbook_mm LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

include(CheckCXXCompilerFlag)
set(LOB_ARCH_FLAG "")
check_cxx_compiler_flag("-mcpu=native" LOB_HAS_MCPU_NATIVE)
check_cxx_compiler_flag("-march=native" LOB_HAS_MARCH_NATIVE)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" AND LOB_HAS_MCPU_NATIVE)
  set(LOB_ARCH_FLAG -mcpu=native)
elseif(LOB_HAS_MARCH_NATIVE)
  set(LOB_ARCH_FLAG -march=native)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")

# Warning flags travel on this INTERFACE target (kept off third-party code).
add_library(lob_warnings INTERFACE)
target_compile_options(lob_warnings INTERFACE -Wall -Wextra -Wpedantic)
target_compile_options(lob_warnings INTERFACE $<$<CONFIG:Release>:-O3> ${LOB_ARCH_FLAG})

include(FetchContent)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_Declare(googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.15.2)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(benchmark
  GIT_REPOSITORY https://github.com/google/benchmark.git
  GIT_TAG v1.9.1)
FetchContent_MakeAvailable(googletest benchmark)

add_library(lob_core STATIC cpp/src/lob_core.cpp)
target_include_directories(lob_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include)
target_compile_features(lob_core PUBLIC cxx_std_20)
set_target_properties(lob_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(lob_core PUBLIC lob_warnings)
add_library(lob::core ALIAS lob_core)

option(LOB_BUILD_TESTS "Build C++ unit tests" ON)
option(LOB_BUILD_BENCHMARKS "Build C++ benchmarks" ON)
option(LOB_BUILD_BINDINGS "Build Python nanobind bindings" ON)

if(LOB_BUILD_TESTS)
  enable_testing()
  add_subdirectory(cpp/tests)
endif()

if(LOB_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/benchmarks/CMakeLists.txt")
  add_subdirectory(cpp/benchmarks)
endif()
if(LOB_BUILD_BINDINGS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cpp/bindings/CMakeLists.txt")
  add_subdirectory(cpp/bindings)
endif()

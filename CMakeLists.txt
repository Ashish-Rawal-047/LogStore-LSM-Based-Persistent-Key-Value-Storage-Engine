cmake_minimum_required(VERSION 3.16)
project(lsm_lite VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(lsm_lite STATIC
    src/utilities.cpp
    src/wal.cpp
    src/memtable.cpp
    src/bloom_filter.cpp
    src/sstable.cpp
    src/manifest.cpp
    src/compaction.cpp
    src/kvstore.cpp
)

target_include_directories(lsm_lite PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(lsm_lite PUBLIC
    Threads::Threads
)

if(MSVC)
    target_compile_options(lsm_lite PRIVATE /W4 /permissive-)
else()
    target_compile_options(lsm_lite PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Example application
add_executable(basic_usage examples/basic_usage.cpp)
target_link_libraries(basic_usage PRIVATE lsm_lite)

# Benchmark suite
add_executable(lsm_benchmark benchmarks/benchmark.cpp)
target_link_libraries(lsm_benchmark PRIVATE lsm_lite)

# Testing
enable_testing()

add_executable(lsm_crash_worker tests/crash_worker.cpp)
target_link_libraries(lsm_crash_worker PRIVATE lsm_lite)

set(LSM_TEST_TARGETS
    wal_test
    memtable_test
    bloom_filter_test
    sstable_test
    compaction_test
    recovery_test
    concurrency_test
    integration_test
)

foreach(test_name ${LSM_TEST_TARGETS})
    add_executable(${test_name} tests/${test_name}.cpp)
    target_link_libraries(${test_name} PRIVATE lsm_lite)
    target_compile_definitions(${test_name} PRIVATE
        LSM_CRASH_WORKER_PATH="$<TARGET_FILE:lsm_crash_worker>"
    )
    if(MSVC)
        target_compile_options(${test_name} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${test_name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

add_dependencies(recovery_test lsm_crash_worker)

cmake_minimum_required(VERSION 3.16)
project(KestrelDB VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(KESTRELDB_BUILD_TESTS "Build unit and integration tests" ON)
option(KESTRELDB_BUILD_BENCHMARKS "Build benchmark suite" ON)
option(KESTRELDB_BUILD_CLI "Build interactive CLI REPL" ON)

find_package(Threads REQUIRED)

set(KESTRELDB_SOURCES
  src/util/arena.cc
  src/util/bloom.cc
  src/util/coding.cc
  src/util/compression.cc
  src/util/crc32c.cc
  src/util/lru_cache.cc
  src/table/block.cc
  src/table/block_builder.cc
  src/table/format.cc
  src/table/merger.cc
  src/table/table.cc
  src/table/table_builder.cc
  src/db/compaction.cc
  src/db/db_impl.cc
  src/db/memtable.cc
  src/db/version_set.cc
  src/db/wal.cc
)

add_library(kestreldb STATIC ${KESTRELDB_SOURCES})
add_library(KestrelDB::kestreldb ALIAS kestreldb)
target_compile_features(kestreldb PUBLIC cxx_std_20)
target_include_directories(kestreldb
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(kestreldb PUBLIC Threads::Threads)

if(MSVC)
  target_compile_options(kestreldb PRIVATE /W4 /permissive- /utf-8)
  target_compile_definitions(kestreldb PUBLIC _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(kestreldb PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(KESTRELDB_BUILD_CLI)
  add_executable(kestreldb-cli cli/main.cc)
  target_link_libraries(kestreldb-cli PRIVATE kestreldb)
endif()

if(KESTRELDB_BUILD_BENCHMARKS)
  add_executable(kestreldb-bench benchmarks/bench_main.cc)
  target_link_libraries(kestreldb-bench PRIVATE kestreldb)
endif()

if(KESTRELDB_BUILD_TESTS)
  enable_testing()
  foreach(test_name util table wal_memtable db recovery)
    add_executable(test_${test_name} tests/test_${test_name}.cc)
    target_link_libraries(test_${test_name} PRIVATE kestreldb)
    target_include_directories(test_${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME test_${test_name} COMMAND test_${test_name})
    set_tests_properties(test_${test_name} PROPERTIES TIMEOUT 90)
  endforeach()
  add_test(NAME process_write COMMAND test_recovery --write-and-exit)
  add_test(NAME process_reopen COMMAND test_recovery --check-after-exit)
  set_tests_properties(process_write PROPERTIES FIXTURES_SETUP crashed_db TIMEOUT 30)
  set_tests_properties(process_reopen PROPERTIES FIXTURES_REQUIRED crashed_db TIMEOUT 30)
endif()

if(EMSCRIPTEN)
  add_executable(kestrel-lab lab/bridge.cc)
  target_link_libraries(kestrel-lab PRIVATE kestreldb)
  target_link_options(kestrel-lab PRIVATE
    --bind -sMODULARIZE=1 -sEXPORT_NAME=createKestrel -sSINGLE_FILE=1
    -sSINGLE_FILE_BINARY_ENCODE=0 -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576
    -sENVIRONMENT=web,node)
endif()

cmake_minimum_required(VERSION 3.13)
project(lsmkv CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(LSMKV_SANITIZE "" CACHE STRING "Sanitizer: address, thread, or empty")
add_compile_options(-Wall -Wextra -Wpedantic -Wshadow)
if(LSMKV_SANITIZE STREQUAL "address")
  set(san -fsanitize=address,undefined -fno-sanitize-recover=all)
elseif(LSMKV_SANITIZE STREQUAL "thread")
  set(san -fsanitize=thread)
endif()
add_compile_options(${san} -fno-omit-frame-pointer)
add_link_options(${san})
find_package(Threads REQUIRED)

add_library(lsmkv STATIC src/crc32c.cpp src/posix_env.cpp src/fault_env.cpp
                         src/write_batch.cpp src/wal.cpp
                         src/lsm/memtable.cpp src/lsm/bloom.cpp src/lsm/block_cache.cpp src/lsm/sstable.cpp
                         src/lsm/version.cpp src/lsm/db.cpp
                         src/btree/page.cpp src/btree/log_manager.cpp src/btree/buffer_pool.cpp
                         src/btree/btree_db.cpp)
target_include_directories(lsmkv PUBLIC include)
target_link_libraries(lsmkv PUBLIC Threads::Threads)

add_executable(lsmkv_cli tools/cli.cpp)
target_link_libraries(lsmkv_cli PRIVATE lsmkv)
add_executable(lsmkv_bench tools/bench.cpp)
target_link_libraries(lsmkv_bench PRIVATE lsmkv)

enable_testing()
foreach(t test_wal test_memtable test_sstable test_engines test_crash test_aries test_concurrency)
  add_executable(${t} tests/${t}.cpp)
  target_link_libraries(${t} PRIVATE lsmkv)
  add_test(NAME ${t} COMMAND ${t})
endforeach()

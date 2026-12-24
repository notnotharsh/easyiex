cmake_minimum_required(VERSION 3.16)
project(easyiex VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(EASYIEX_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(EASYIEX_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(EASYIEX_ENABLE_COVERAGE "Enable code coverage instrumentation" OFF)
option(EASYIEX_BUILD_TESTS "Build GTest unit and E2E test suite" ON)
option(EASYIEX_BUILD_BENCHMARKS "Build benchmark executables" ON)
option(EASYIEX_BUILD_FUZZERS "Build libFuzzer targets (requires Clang)" OFF)

if(EASYIEX_ENABLE_ASAN AND EASYIEX_ENABLE_TSAN)
    message(FATAL_ERROR "EASYIEX_ENABLE_ASAN and EASYIEX_ENABLE_TSAN cannot be enabled together")
endif()
if(EASYIEX_ENABLE_COVERAGE AND (EASYIEX_ENABLE_ASAN OR EASYIEX_ENABLE_TSAN))
    message(FATAL_ERROR "EASYIEX_ENABLE_COVERAGE cannot be enabled together with EASYIEX_ENABLE_ASAN or EASYIEX_ENABLE_TSAN")
endif()

add_library(easyiex_warnings INTERFACE)
target_compile_options(easyiex_warnings INTERFACE
    -Wall
    -Wextra
)

add_library(easyiex_sanitizers INTERFACE)
if(EASYIEX_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "EASYIEX_BUILD_FUZZERS requires Clang (e.g. -DCMAKE_CXX_COMPILER=clang++)")
    endif()
    target_compile_options(easyiex_sanitizers INTERFACE -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    target_link_options(easyiex_sanitizers INTERFACE -fsanitize=address,undefined)
elseif(EASYIEX_ENABLE_ASAN)
    target_compile_options(easyiex_sanitizers INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(easyiex_sanitizers INTERFACE -fsanitize=address,undefined)
elseif(EASYIEX_ENABLE_TSAN)
    target_compile_options(easyiex_sanitizers INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(easyiex_sanitizers INTERFACE -fsanitize=thread)
endif()

add_library(easyiex_coverage INTERFACE)
add_library(easyiex_coverage_link INTERFACE)
if(EASYIEX_ENABLE_COVERAGE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(easyiex_coverage INTERFACE -O0 -g -fprofile-instr-generate -fcoverage-mapping)
        target_link_options(easyiex_coverage_link INTERFACE -fprofile-instr-generate -fcoverage-mapping)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(easyiex_coverage INTERFACE -O0 -g --coverage)
        target_link_options(easyiex_coverage_link INTERFACE --coverage)
    else()
        message(FATAL_ERROR "EASYIEX_ENABLE_COVERAGE requires GCC or Clang (found ${CMAKE_CXX_COMPILER_ID})")
    endif()
    target_link_libraries(easyiex_coverage INTERFACE easyiex_coverage_link)
endif()

find_library(PCAP_LIB pcap REQUIRED)
find_package(Arrow REQUIRED)
find_package(Parquet REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)

add_library(easyiex_lib STATIC
    include/book/order_book.h
    include/utils/structures.h
    include/utils/worker_pool.h
    include/persistence/table_builder_base.h
    include/processors/deep_processor.h
    include/processors/iex_tp_processor.h
    include/processors/deep_workers/deep_shard_worker.h
    include/processors/deep_workers/price_level_update_worker.h
    include/processors/tops_workers/symbol_dict_worker.h
    include/processors/tops_workers/quote_update_worker.h
    include/processors/tops_workers/trade_report_worker.h
    include/processors/tops_workers/trade_break_worker.h
    include/processors/tops_workers/official_price_worker.h
    src/processors/deep_processor.cc
    src/processors/tops_processor.cc
    src/utils/endian_utils.cc
    src/utils/time_utils.cc
    src/persistence/book_l2_table_builder.cc
    src/persistence/price_level_update_table_builder.cc
    src/persistence/quote_update_table_builder.cc
    src/persistence/trade_report_table_builder.cc
    src/persistence/trade_break_table_builder.cc
    src/persistence/official_price_table_builder.cc
)
target_include_directories(easyiex_lib PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(easyiex_lib
    PUBLIC
        ${PCAP_LIB}
        Arrow::arrow_shared
        Parquet::parquet_shared
        Boost::boost
        Threads::Threads
        easyiex_coverage_link
    PRIVATE
        easyiex_warnings
        easyiex_sanitizers
        easyiex_coverage
)

add_executable(main src/main.cc)
target_link_libraries(main PRIVATE easyiex_lib easyiex_warnings easyiex_sanitizers)

if(EASYIEX_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    include(GoogleTest)

    add_executable(easyiex_tests
        tests/test_cli_e2e.cc
        tests/test_deep_fuzz_corpus.cc
        tests/test_deep_processor.cc
        tests/test_deep_shard_worker.cc
        tests/test_endian_utils.cc
        tests/test_iex_tp_processor.cc
        tests/test_order_book.cc
        tests/test_pcap_processor.cc
        tests/test_symbol_dict_worker.cc
        tests/test_table_builders.cc
        tests/test_time_utils.cc
        tests/test_tops_bounds.cc
        tests/test_tops_e2e.cc
        tests/test_tops_fuzz_corpus.cc
        tests/test_tops_processor.cc
        tests/test_tops_workers.cc
    )
    add_dependencies(easyiex_tests main)
    target_compile_definitions(easyiex_tests PRIVATE
        EASYIEX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        EASYIEX_MAIN_BIN="$<TARGET_FILE:main>"
    )
    target_link_libraries(easyiex_tests
        PRIVATE
            easyiex_lib
            GTest::gtest
            GTest::gtest_main
            easyiex_warnings
            easyiex_sanitizers
            easyiex_coverage
    )
    gtest_discover_tests(easyiex_tests)

    add_executable(easyiex_stress_tests tests/test_worker_pool_stress.cc)
    target_link_libraries(easyiex_stress_tests
        PRIVATE easyiex_lib GTest::gtest GTest::gtest_main easyiex_warnings easyiex_sanitizers)
    set(_stress_props LABELS "stress")
    if(EASYIEX_ENABLE_TSAN)
        list(APPEND _stress_props ENVIRONMENT "ARROW_DEFAULT_MEMORY_POOL=system")
    endif()
    gtest_discover_tests(easyiex_stress_tests PROPERTIES ${_stress_props})

    add_executable(test_shard_map tests/test_shard_map.cc)
    target_link_libraries(test_shard_map
        PRIVATE
            easyiex_lib
            GTest::gtest
            GTest::gtest_main
            easyiex_warnings
            easyiex_sanitizers
            easyiex_coverage
    )
    gtest_discover_tests(test_shard_map)
endif()

if(EASYIEX_BUILD_BENCHMARKS)
    add_executable(bench_tops_pcap benchmarks/bench_tops_pcap.cc)
    target_link_libraries(bench_tops_pcap PRIVATE easyiex_lib easyiex_warnings easyiex_sanitizers)

    if(EASYIEX_BUILD_TESTS)
        add_test(
            NAME bench_tops_pcap_smoke
            COMMAND ${CMAKE_COMMAND}
                -DBENCH_BIN=$<TARGET_FILE:bench_tops_pcap>
                -P ${CMAKE_SOURCE_DIR}/tests/check_bench_smoke.cmake
        )
        set(_bench_props LABELS "bench")
        if(EASYIEX_ENABLE_TSAN)
            list(APPEND _bench_props ENVIRONMENT "ARROW_DEFAULT_MEMORY_POOL=system")
        endif()
        set_tests_properties(bench_tops_pcap_smoke PROPERTIES ${_bench_props})
    endif()
endif()

if(EASYIEX_BUILD_FUZZERS)
    set(EASYIEX_FUZZ_LINK_OPTIONS -fsanitize=fuzzer,address,undefined)
    if(UNIX AND NOT APPLE)
        list(APPEND EASYIEX_FUZZ_LINK_OPTIONS
            "-Wl,--exclude-libs,libclang_rt.fuzzer-${CMAKE_SYSTEM_PROCESSOR}.a:libclang_rt.fuzzer.a")
    endif()

    add_executable(fuzz_iex_header tests/fuzz/fuzz_iex_header.cc)
    target_link_libraries(fuzz_iex_header PRIVATE easyiex_lib)
    target_compile_options(fuzz_iex_header PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(fuzz_iex_header PRIVATE ${EASYIEX_FUZZ_LINK_OPTIONS})

    add_executable(fuzz_tops_packet tests/fuzz/fuzz_tops_packet.cc)
    target_link_libraries(fuzz_tops_packet PRIVATE easyiex_lib easyiex_warnings)
    target_compile_options(fuzz_tops_packet PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(fuzz_tops_packet PRIVATE ${EASYIEX_FUZZ_LINK_OPTIONS})

    add_executable(fuzz_deep_packet tests/fuzz/fuzz_deep_packet.cc)
    target_link_libraries(fuzz_deep_packet PRIVATE easyiex_lib easyiex_warnings)
    target_compile_options(fuzz_deep_packet PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(fuzz_deep_packet PRIVATE ${EASYIEX_FUZZ_LINK_OPTIONS})
endif()

cmake_minimum_required(VERSION 3.20)
project(market-data-engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# MySQL layer (persistence, analytics, DB benchmarks, DB tests) is optional so
# the parser/order-book/concurrency code builds on a plain Linux/WSL toolchain
# (no vcpkg, no MySQL server) for sanitizer runs. Default ON preserves the
# original Windows build exactly.
option(MDE_WITH_MYSQL "Build the MySQL persistence/analytics layer" ON)

if(MDE_WITH_MYSQL)
    # --- MySQL connector (X DevAPI / JDBC-style API) via vcpkg ---
    find_package(unofficial-mysql-connector-cpp CONFIG REQUIRED)
endif()

# --- ITCH 5.0 binary parser ---
add_library(parser STATIC
    src/parser/itch_parser.cpp
)
target_include_directories(parser PUBLIC src)

# --- In-memory order-book engine ---
# Defined before persistence: SnapshotWriter (persistence) writes from an
# OrderBook (orderbook), so persistence depends on this target.
add_library(orderbook STATIC
    src/orderbook/order_book.cpp
    src/orderbook/book_manager.cpp
)
target_include_directories(orderbook PUBLIC src)
target_link_libraries(orderbook PUBLIC parser)

# --- Stage 6: SPSC ring buffer + two-thread pipeline ---
find_package(Threads REQUIRED)
add_library(pipeline STATIC
    src/pipeline/pipeline.cpp
)
target_include_directories(pipeline PUBLIC src)
target_link_libraries(pipeline PUBLIC parser orderbook Threads::Threads)

# --- Stage 9: shared-memory seqlock IPC (header-only seqlock/snapshot code plus
# the platform shared-memory wrapper; both platform files are #if-guarded) ---
add_library(ipc STATIC
    src/ipc/shared_memory_common.cpp
    src/ipc/shared_memory_posix.cpp
    src/ipc/shared_memory_win32.cpp
)
target_include_directories(ipc PUBLIC src)
target_link_libraries(ipc PUBLIC Threads::Threads)
if(UNIX AND NOT APPLE)
    target_link_libraries(ipc PUBLIC rt)
endif()

# Child process for the multi-process tests/benchmark (reader role, plus a
# "writer-torn" fault-injection role). Spawned via fork+exec / CreateProcess.
add_executable(ipc_reader_helper tests/ipc/ipc_reader_helper.cpp)
target_link_libraries(ipc_reader_helper PRIVATE ipc)
target_include_directories(ipc_reader_helper PRIVATE tests/ipc)

# --- Stage 10: MoldUDP64-format feed handler (sender, receiver, in-memory
# fault-injection channel, loopback UDP socket). Depends on parser only (not
# pipeline); tests and the benchmark depend on both. ---
add_library(feed STATIC
    src/feed/packet_ring.cpp
    src/feed/faulty_channel.cpp
    src/feed/mold_sender.cpp
    src/feed/mold_receiver.cpp
    src/feed/retransmit.cpp
    src/feed/loopback_udp_socket_posix.cpp
    src/feed/loopback_udp_socket_win32.cpp
)
target_include_directories(feed PUBLIC src)
target_link_libraries(feed PUBLIC parser Threads::Threads)
if(WIN32)
    target_link_libraries(feed PUBLIC ws2_32)
endif()

if(MDE_WITH_MYSQL)
    # --- MySQL persistence layer ---
    add_library(persistence STATIC
        src/persistence/db_connection.cpp
        src/persistence/ingest_writer.cpp
        src/persistence/snapshot_writer.cpp
        src/persistence/loader.cpp
    )
    target_include_directories(persistence PUBLIC src)
    target_link_libraries(persistence PUBLIC parser orderbook unofficial::mysql-connector-cpp::connector)

    # --- SQL analytics layer ---
    # Depends on persistence for DbConnection/DbConfig (query_runner executes
    # against an already-open DbConnection; it doesn't open its own).
    add_library(analytics STATIC
        src/analytics/query_runner.cpp
    )
    target_include_directories(analytics PUBLIC src)
    target_link_libraries(analytics PUBLIC persistence unofficial::mysql-connector-cpp::connector)

    # --- Performance benchmarks ---
    add_executable(bench_inserts bench/bench_inserts.cpp)
    target_link_libraries(bench_inserts PRIVATE persistence unofficial::mysql-connector-cpp::connector)

    add_executable(bench_queries bench/bench_queries.cpp)
    target_link_libraries(bench_queries PRIVATE persistence analytics unofficial::mysql-connector-cpp::connector)
    # Needs an absolute path to sql/002_indexes.sql regardless of the binary's
    # working directory when run -- same pattern as mde_tests below.
    target_compile_definitions(bench_queries PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")
endif()

add_executable(bench_throughput bench/bench_throughput.cpp)
target_link_libraries(bench_throughput PRIVATE parser orderbook)
# Needs an absolute path to data/itch_sample_12302019_100mb.bin regardless
# of the binary's working directory when run. No DB link needed -- Part C
# is pure in-memory parsing/order-book work.
target_compile_definitions(bench_throughput PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")

add_executable(bench_pipeline bench/bench_pipeline.cpp)
target_link_libraries(bench_pipeline PRIVATE pipeline)
target_compile_definitions(bench_pipeline PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")

# --- Stage 7: pool-allocator benchmark ---
# The global operator new counting hook is excluded from sanitizer builds
# (they interpose the allocator; counts would be wrong). Detected from the
# compiler flags, or force off with -DMDE_ALLOC_COUNTER=OFF.
option(MDE_ALLOC_COUNTER "Link the operator new counting hook into bench_pool" ON)
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize" OR CMAKE_C_FLAGS MATCHES "-fsanitize")
    set(MDE_ALLOC_COUNTER OFF)
endif()
set(BENCH_POOL_SOURCES bench/bench_pool.cpp)
if(MDE_ALLOC_COUNTER)
    list(APPEND BENCH_POOL_SOURCES bench/alloc_counter.cpp)
endif()
add_executable(bench_pool ${BENCH_POOL_SOURCES})
target_link_libraries(bench_pool PRIVATE pipeline)
target_include_directories(bench_pool PRIVATE bench)
target_compile_definitions(bench_pool PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")
if(MDE_ALLOC_COUNTER)
    target_compile_definitions(bench_pool PRIVATE MDE_ALLOC_COUNTER_ENABLED=1)
endif()

# Stage 8a: where do the remaining allocations come from (phase/thread/size)?
if(MDE_ALLOC_COUNTER)
    add_executable(bench_alloc_attribution bench/bench_alloc_attribution.cpp bench/alloc_counter.cpp)
    target_link_libraries(bench_alloc_attribution PRIVATE pipeline)
    target_include_directories(bench_alloc_attribution PRIVATE bench)
    target_compile_definitions(bench_alloc_attribution PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")
endif()

# Stage 8b: latency histogram + instrumented pipeline benchmark (no DB).
add_executable(bench_latency bench/bench_latency.cpp)
target_link_libraries(bench_latency PRIVATE pipeline)
target_compile_definitions(bench_latency PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")

# Stage 9: shared-memory snapshot publisher benchmark (needs the helper binary
# as the reader process, and the real ITCH sample).
add_executable(bench_ipc bench/bench_ipc.cpp)
target_link_libraries(bench_ipc PRIVATE pipeline ipc)
add_dependencies(bench_ipc ipc_reader_helper)
target_include_directories(bench_ipc PRIVATE bench tests/ipc)
target_compile_definitions(bench_ipc PRIVATE
    MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}"
    MDE_IPC_HELPER_PATH="$<TARGET_FILE:ipc_reader_helper>")

# Stage 10: feed handler benchmark (clean-channel throughput, recovery vs loss).
add_executable(bench_feed bench/bench_feed.cpp)
target_link_libraries(bench_feed PRIVATE feed pipeline)
target_include_directories(bench_feed PRIVATE bench)
target_compile_definitions(bench_feed PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")

# --- Tests ---
enable_testing()
if(MDE_WITH_MYSQL)
    find_package(GTest CONFIG REQUIRED)
else()
    # No vcpkg on the Linux/WSL sanitizer path: fetch a pinned GoogleTest.
    include(FetchContent)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.15.2)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endif()
include(GoogleTest)

# DB-free tests (parser, binary reader, order book, and later the concurrency
# stages). This is the target the TSan/ASan presets build and run.
add_executable(core_tests
    tests/test_binary_reader.cpp
    tests/test_parser.cpp
    tests/test_order_book.cpp
    tests/test_spsc_queue.cpp
    tests/test_pipeline.cpp
    tests/test_order_pool.cpp
    tests/test_flat_order_map.cpp
    tests/test_latency_histogram.cpp
    tests/ipc/test_seqlock.cpp
    tests/ipc/test_shared_memory.cpp
    tests/ipc/test_ipc_snapshot.cpp
    tests/test_mold_wire.cpp
    tests/test_packet_ring.cpp
    tests/test_faulty_channel.cpp
    tests/test_mold_sender.cpp
    tests/test_mold_receiver.cpp
    tests/test_feed_integration.cpp
    tests/test_loopback_socket.cpp
)
target_link_libraries(core_tests PRIVATE parser orderbook pipeline ipc feed GTest::gtest GTest::gtest_main)
# Stage 9: multi-process tests spawn this binary.
add_dependencies(core_tests ipc_reader_helper)
target_include_directories(core_tests PRIVATE tests/ipc tests/feed)
target_compile_definitions(core_tests PRIVATE MDE_IPC_HELPER_PATH="$<TARGET_FILE:ipc_reader_helper>")
# test_pipeline.cpp's real-sample test locates data/ via this.
target_compile_definitions(core_tests PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")
# Stage 8a: the zero-allocation tests need the operator new counting hook in
# this binary. Off under sanitizers (the structural growth-counter tests still
# run there) -- same switch as bench_pool.
if(MDE_ALLOC_COUNTER)
    target_sources(core_tests PRIVATE bench/alloc_counter.cpp)
    target_include_directories(core_tests PRIVATE bench)
    target_compile_definitions(core_tests PRIVATE MDE_ALLOC_COUNTER_ENABLED=1)
endif()
# PRE_TEST: discover at ctest time, so the TSan binary runs under setarch -R
# (a build-time POST_BUILD discovery run aborts on this WSL2 kernel).
gtest_discover_tests(core_tests DISCOVERY_MODE PRE_TEST)

if(MDE_WITH_MYSQL)
    add_executable(mde_tests
        tests/test_binary_reader.cpp
        tests/test_parser.cpp
        tests/test_persistence.cpp
        tests/test_order_book.cpp
        tests/test_analytics.cpp
        tests/test_spsc_queue.cpp
        tests/test_pipeline.cpp
        tests/test_order_pool.cpp
        tests/test_flat_order_map.cpp
        tests/test_latency_histogram.cpp
    )
    target_link_libraries(mde_tests PRIVATE persistence parser orderbook pipeline analytics GTest::gtest GTest::gtest_main)

    # test_persistence.cpp applies sql/001_schema.sql against the live database;
    # it needs an absolute path to that file regardless of ctest's working directory.
    target_compile_definitions(mde_tests PRIVATE MDE_PROJECT_ROOT="${CMAKE_SOURCE_DIR}")

    gtest_discover_tests(mde_tests DISCOVERY_MODE PRE_TEST)
endif()

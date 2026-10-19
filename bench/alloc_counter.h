#pragma once

#include <cstdint>

// Global operator new/delete counting hook. Linked into bench_pool,
// bench_alloc_attribution and core_tests, and only when no sanitizer is active
// (MDE_ALLOC_COUNTER_ENABLED defined by CMake): sanitizers interpose the
// allocator themselves, so overriding operator new there would produce wrong
// numbers.
namespace alloc_counter {

// Total calls to any replaced operator new (all threads) since reset().
uint64_t count();
void reset();

// Calling-thread-only counters (thread_local). Use these on the SPSC consumer
// thread: the global counter also sees the producer's parser allocations.
uint64_t thread_count();
void thread_reset();

// Calling-thread histogram of requested sizes: bucket i = calls of exactly i
// bytes (i < kMaxTrackedSize); bucket kMaxTrackedSize = everything larger.
constexpr unsigned kMaxTrackedSize = 512;
uint64_t thread_size_count(unsigned bytes);
void thread_size_reset();

} // namespace alloc_counter

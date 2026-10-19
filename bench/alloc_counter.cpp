#include "alloc_counter.h"

#include <atomic>
#include <cstdlib>
#include <new>

namespace {
// Global (all-thread) relaxed counter: counts every thread. The thread_local
// counter below counts only the calling thread; the SPSC consumer is measured
// with that one, because the producer's parser allocations pollute the global.
std::atomic<uint64_t> g_new_calls{0};
thread_local uint64_t t_new_calls = 0;
thread_local uint64_t t_size_hist[alloc_counter::kMaxTrackedSize + 1] = {};

void note_alloc(std::size_t n) {
    g_new_calls.fetch_add(1, std::memory_order_relaxed);
    ++t_new_calls;
    ++t_size_hist[n < alloc_counter::kMaxTrackedSize ? n : alloc_counter::kMaxTrackedSize];
}

void* checked_malloc(std::size_t n) {
    note_alloc(n);
    if (n == 0) {
        n = 1;
    }
    void* p = std::malloc(n);
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

void* checked_aligned(std::size_t n, std::size_t align) {
    note_alloc(n);
    if (n == 0) {
        n = 1;
    }
#ifdef _WIN32
    void* p = _aligned_malloc(n, align);
#else
    // aligned_alloc requires size to be a multiple of alignment
    void* p = std::aligned_alloc(align, (n + align - 1) / align * align);
#endif
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

void aligned_release(void* p) {
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}
} // namespace

namespace alloc_counter {
uint64_t count() { return g_new_calls.load(std::memory_order_relaxed); }
void reset() { g_new_calls.store(0, std::memory_order_relaxed); }
uint64_t thread_count() { return t_new_calls; }
void thread_reset() { t_new_calls = 0; }
uint64_t thread_size_count(unsigned bytes) { return t_size_hist[bytes < kMaxTrackedSize ? bytes : kMaxTrackedSize]; }
void thread_size_reset() {
    for (auto& b : t_size_hist) {
        b = 0;
    }
}
} // namespace alloc_counter

void* operator new(std::size_t n) { return checked_malloc(n); }
void* operator new[](std::size_t n) { return checked_malloc(n); }
void* operator new(std::size_t n, std::align_val_t a) { return checked_aligned(n, static_cast<std::size_t>(a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return checked_aligned(n, static_cast<std::size_t>(a)); }

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { aligned_release(p); }
void operator delete[](void* p, std::align_val_t) noexcept { aligned_release(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { aligned_release(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { aligned_release(p); }

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mde {

// Bounded single-producer / single-consumer ring buffer (Rigtorp-style
// cached indices). Exactly one thread may call try_push() and exactly one
// (other) thread may call try_pop(); that contract is not checked.
//
// - Capacity must be a power of two (index masking, no modulo).
// - Indices are uint64_t and only ever grow; occupancy is head - tail, so
//   wraparound of the index itself is not a practical concern.
// - head_ is written only by the producer, tail_ only by the consumer. Each
//   side reads its own index relaxed, and the other side's index with
//   acquire only when its cached copy says full/empty.
// - Producer-side and consumer-side fields live on separate 64-byte lines.
//
// Statistics (full_spins, empty_polls, max_occupancy) are plain members of
// the side that updates them: no shared atomics on the hot path. Read them
// only after both threads have been joined (or from the owning thread).
// max_occupancy is sampled by the consumer when it refreshes its cached
// head, so it is a lower bound on the true peak.
template <typename T, size_t Capacity>
class SpscQueue {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");
    static_assert(std::is_default_constructible_v<T>, "T must be default constructible");

public:
    static constexpr size_t capacity() { return Capacity; }

    // Producer thread only. Returns false if the queue is full.
    bool try_push(const T& value) {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        if (head - tail_cache_ == Capacity) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head - tail_cache_ == Capacity) {
                ++full_spins_;
                return false;
            }
        }
        buffer_[head & kMask] = value;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only. Returns false if the queue is empty.
    bool try_pop(T& out) {
        const uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_cache_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail == head_cache_) {
                ++empty_polls_;
                return false;
            }
            const uint64_t occupancy = head_cache_ - tail;
            if (occupancy > max_occupancy_) {
                max_occupancy_ = occupancy;
            }
        }
        out = buffer_[tail & kMask];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Producer-local counter: failed try_push() calls.
    uint64_t full_spins() const { return full_spins_; }
    // Consumer-local counters.
    uint64_t empty_polls() const { return empty_polls_; }
    uint64_t max_occupancy() const { return max_occupancy_; }

private:
    static constexpr uint64_t kMask = Capacity - 1;

    alignas(64) std::atomic<uint64_t> head_{0};
    uint64_t tail_cache_ = 0;
    uint64_t full_spins_ = 0;

    alignas(64) std::atomic<uint64_t> tail_{0};
    uint64_t head_cache_ = 0;
    uint64_t empty_polls_ = 0;
    uint64_t max_occupancy_ = 0;

    alignas(64) T buffer_[Capacity];
};

} // namespace mde

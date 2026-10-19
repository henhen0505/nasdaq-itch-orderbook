#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace mde {

// A resting order in pool storage. Separate from `Order` (order.h) on purpose:
// the StdPolicy std::list<Order> node layout is untouched. prev/next are
// pool indices forming the per-price-level FIFO list; while a slot is free,
// `next` is reused as the free-list link.
struct PoolOrder {
    uint64_t order_ref;
    uint32_t price_raw;
    uint32_t remaining_qty;
    uint32_t prev;
    uint32_t next;
    char side;
    bool live; // double-free / stale-index detection
};

// Slab of PoolOrder slots addressed by uint32_t index. Single-owner and not
// thread-safe by design: one pool per BookManager (or per standalone
// OrderBook), touched only by the thread that applies messages.
//
// Growth: when the free list and the unused tail of the last chunk are both
// exhausted, a new chunk of the same size is allocated. Slots are never
// dropped and existing indices stay valid (chunks never move). Growth is a
// heap allocation on the hot path, so growth_count() is expected to be 0
// after startup; the default capacity assumes the parser's ticker allowlist
// is active (5 symbols, one shared pool per BookManager).
//
// Chunk memory is allocated uninitialised and slots are handed out lazily
// (bump index), so a large default capacity does not touch memory up front.
class OrderPool {
public:
    static constexpr uint32_t kNull = std::numeric_limits<uint32_t>::max();
    static constexpr size_t kDefaultCapacity = 65536;

    // initial_capacity is rounded up to a power of two (minimum 1); it is also
    // the size of every later growth chunk.
    explicit OrderPool(size_t initial_capacity = kDefaultCapacity) {
        size_t c = 1;
        shift_ = 0;
        while (c < initial_capacity) {
            c <<= 1;
            ++shift_;
        }
        chunk_size_ = c;
        add_chunk();
    }

    OrderPool(const OrderPool&) = delete;
    OrderPool& operator=(const OrderPool&) = delete;

    // Returns the index of a live slot with fields uninitialised except
    // prev/next (kNull) and live (true).
    uint32_t alloc() {
        uint32_t idx;
        if (free_head_ != kNull) {
            idx = free_head_;
            free_head_ = (*this)[idx].next;
        } else {
            if (bump_ == chunks_.size() * chunk_size_) {
                add_chunk();
                ++growth_count_;
            }
            idx = static_cast<uint32_t>(bump_++);
        }
        PoolOrder& s = (*this)[idx];
        s.prev = kNull;
        s.next = kNull;
        s.live = true;
        ++alloc_count_;
        ++live_;
        if (live_ > peak_live_) {
            peak_live_ = live_;
        }
        return idx;
    }

    // Throws std::logic_error on an out-of-range index or a double free.
    void free(uint32_t idx) {
        if (idx >= bump_) {
            throw std::logic_error("OrderPool::free: index out of range");
        }
        PoolOrder& s = (*this)[idx];
        if (!s.live) {
            throw std::logic_error("OrderPool::free: double free");
        }
        s.live = false;
        s.next = free_head_;
        free_head_ = idx;
        ++free_count_;
        --live_;
    }

    PoolOrder& operator[](uint32_t idx) { return chunks_[idx >> shift_][idx & (chunk_size_ - 1)]; }
    const PoolOrder& operator[](uint32_t idx) const { return chunks_[idx >> shift_][idx & (chunk_size_ - 1)]; }

    size_t capacity() const { return chunks_.size() * chunk_size_; }
    size_t chunk_size() const { return chunk_size_; }
    size_t live() const { return live_; }
    size_t peak_live() const { return peak_live_; }
    uint64_t alloc_count() const { return alloc_count_; }
    uint64_t free_count() const { return free_count_; }
    uint64_t growth_count() const { return growth_count_; }

private:
    void add_chunk() {
        if (chunks_.size() * chunk_size_ + chunk_size_ > std::numeric_limits<uint32_t>::max()) {
            throw std::length_error("OrderPool: exceeds 32-bit index space");
        }
        chunks_.emplace_back(new PoolOrder[chunk_size_]);
    }

    std::vector<std::unique_ptr<PoolOrder[]>> chunks_;
    size_t chunk_size_ = 0;
    unsigned shift_ = 0;
    size_t bump_ = 0; // slots handed out at least once
    uint32_t free_head_ = kNull;
    size_t live_ = 0;
    size_t peak_live_ = 0;
    uint64_t alloc_count_ = 0;
    uint64_t free_count_ = 0;
    uint64_t growth_count_ = 0;
};

} // namespace mde

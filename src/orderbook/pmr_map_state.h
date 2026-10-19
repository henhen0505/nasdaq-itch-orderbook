#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>

namespace mde {

// memory_resource decorator that counts the calls and bytes that pass through
// it, then forwards to `upstream`. Used twice per book (see PoolMapState).
class CountingResource final : public std::pmr::memory_resource {
public:
    explicit CountingResource(std::pmr::memory_resource* upstream) : upstream_(upstream) {}
    CountingResource(const CountingResource&) = delete;
    CountingResource& operator=(const CountingResource&) = delete;

    uint64_t allocations() const { return allocations_; }
    uint64_t bytes() const { return bytes_; }

private:
    void* do_allocate(std::size_t bytes, std::size_t align) override {
        ++allocations_;
        bytes_ += bytes;
        return upstream_->allocate(bytes, align);
    }
    void do_deallocate(void* p, std::size_t bytes, std::size_t align) override {
        upstream_->deallocate(p, bytes, align);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }

    std::pmr::memory_resource* upstream_;
    uint64_t allocations_ = 0;
    uint64_t bytes_ = 0;
};

// Allocator state for the price-level maps (bids_/asks_) of one PoolPolicy
// book. Stack, bottom to top:
//
//   std::map nodes
//     -> unsynchronized_pool_resource (recycles freed nodes by size class)
//     -> CountingResource `chunks_`   (counts the pool's chunk requests)
//     -> monotonic_buffer_resource    (serves them from the fixed buffer)
//     -> CountingResource `overflow_` (reached ONLY when the buffer is
//                                      exhausted; forwards to operator new)
//
// `overflow_.allocations()` is therefore the number of heap allocations the
// level maps ever caused, and must be 0 after startup; a non-zero value is a
// loud, countable event (the maps keep working, they just hit the heap).
//
// The pool takes its first chunk per size class lazily, on the first node
// allocated in that class. Both maps use one node size, so the first level
// inserted on either side takes it; warmup therefore has to insert at least
// one bid and one ask level per book before the steady-state window.
//
// Non-copyable and non-movable: the resources point at each other and at the
// buffer. Member order is the destruction contract: the pool dies first
// (returning its chunks to the arena, which ignores them), then the arena
// (freeing any overflow buffers), then the buffer. The maps that use this
// state are declared AFTER it in the owning book, so they die before all of it.
class PoolMapState {
public:
    static constexpr std::size_t kDefaultArenaBytes = 256 * 1024;

    // Explicit rather than implementation-defined, so libstdc++ and MSVC behave
    // alike: nodes (~56 B) are well under the largest pooled block, so every
    // node is recycled instead of going straight to the arena (which never
    // reuses memory); chunks are capped at 128 blocks so the pool's geometric
    // chunk growth cannot ask the arena for one huge block.
    static constexpr std::pmr::pool_options kPoolOptions{128, 256};

    explicit PoolMapState(std::size_t arena_bytes = kDefaultArenaBytes)
        : buffer_(new std::byte[arena_bytes]), // uninitialised: pages untouched until used
          overflow_(std::pmr::new_delete_resource()),
          arena_(buffer_.get(), arena_bytes, &overflow_),
          chunks_(&arena_),
          pool_(kPoolOptions, &chunks_) {}

    PoolMapState(const PoolMapState&) = delete;
    PoolMapState& operator=(const PoolMapState&) = delete;
    PoolMapState(PoolMapState&&) = delete;
    PoolMapState& operator=(PoolMapState&&) = delete;

    // The allocator a std::pmr container `Map` should be constructed with.
    template <typename Map>
    typename Map::allocator_type allocator() {
        return typename Map::allocator_type(&pool_);
    }

    // Heap allocations caused by the level maps (arena exhausted).
    uint64_t overflow_allocations() const { return overflow_.allocations(); }
    // Chunk requests the pool made (served from the arena).
    uint64_t chunk_requests() const { return chunks_.allocations(); }
    uint64_t chunk_bytes() const { return chunks_.bytes(); }

private:
    std::unique_ptr<std::byte[]> buffer_;
    CountingResource overflow_;
    std::pmr::monotonic_buffer_resource arena_;
    CountingResource chunks_;
    std::pmr::unsynchronized_pool_resource pool_;
};

} // namespace mde

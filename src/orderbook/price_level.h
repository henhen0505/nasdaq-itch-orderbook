#pragma once

#include "orderbook/order.h"
#include "orderbook/order_pool.h"

#include <cstdint>
#include <list>

namespace mde {

// All resting orders at one price, on one side of one symbol's book
// (StdPolicy). `orders` preserves FIFO (price-time) priority -- the order at
// the front was added first and is the one consumed first on execution,
// matching real exchange price-time priority matching. `total_qty` is a
// running sum of every order's remaining_qty at this price, kept in sync by
// OrderBook's mutating operations so query methods don't need to re-scan
// the list.
struct PriceLevel {
    uint32_t price_raw;
    uint32_t total_qty = 0;
    std::list<Order> orders;
};

// PoolPolicy price level: same FIFO semantics, but the list is intrusive over
// OrderPool slots (head/tail are pool indices), so no per-order allocation.
struct PoolPriceLevel {
    uint32_t price_raw = 0;
    uint32_t total_qty = 0;
    uint32_t order_count = 0;
    uint32_t head_idx = OrderPool::kNull;
    uint32_t tail_idx = OrderPool::kNull;

    bool empty() const { return order_count == 0; }

    // Allocates a slot, fills it, appends it at the tail (lowest priority).
    // Adds `qty` to total_qty. Returns the slot index.
    uint32_t push_back(OrderPool& pool, uint64_t order_ref, char side, uint32_t qty) {
        const uint32_t idx = pool.alloc();
        PoolOrder& o = pool[idx];
        o.order_ref = order_ref;
        o.side = side;
        o.price_raw = price_raw;
        o.remaining_qty = qty;
        o.prev = tail_idx;
        o.next = OrderPool::kNull;
        if (tail_idx != OrderPool::kNull) {
            pool[tail_idx].next = idx;
        } else {
            head_idx = idx;
        }
        tail_idx = idx;
        ++order_count;
        total_qty += qty;
        return idx;
    }

    // Unlinks slot idx and returns it to the pool. Does NOT touch total_qty
    // (callers adjust it, same contract as OrderBook::erase_order()).
    void erase(OrderPool& pool, uint32_t idx) {
        PoolOrder& o = pool[idx];
        if (o.prev != OrderPool::kNull) {
            pool[o.prev].next = o.next;
        } else {
            head_idx = o.next;
        }
        if (o.next != OrderPool::kNull) {
            pool[o.next].prev = o.prev;
        } else {
            tail_idx = o.prev;
        }
        --order_count;
        pool.free(idx);
    }
};

} // namespace mde

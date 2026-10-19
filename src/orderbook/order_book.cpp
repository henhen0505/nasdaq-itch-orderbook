#include "orderbook/order_book.h"

#include "parser/itch_messages.h"

#include <iterator>

namespace mde {

template <typename Policy>
OrderBookImpl<Policy>::OrderBookImpl(OrderPool* shared_pool)
    : own_pool_(Policy::kPooled && shared_pool == nullptr ? std::make_unique<OrderPool>() : nullptr),
      pool_(Policy::kPooled ? (shared_pool != nullptr ? shared_pool : own_pool_.get()) : nullptr),
      map_state_(),
      bids_(map_state_.template allocator<BidMap>()),
      asks_(map_state_.template allocator<AskMap>()),
      orders_by_ref_(make_index(pool_)) {}

template <typename Policy>
typename OrderBookImpl<Policy>::Index OrderBookImpl<Policy>::make_index(const OrderPool* pool) {
    if constexpr (Policy::kPooled) {
        // 2x the pool's slot count, power of two: at most ~50% of the table is
        // ever live, so the 70% (live + tombstone) load limit is not reached
        // by any stream the pool itself can hold, and the table never grows.
        return Index(2 * pool->capacity());
    } else {
        (void)pool;
        return Index();
    }
}

template <typename Policy>
std::optional<AllocDiagnostics> OrderBookImpl<Policy>::alloc_diagnostics() const {
    if constexpr (Policy::kPooled) {
        AllocDiagnostics d;
        d.index_growth = orders_by_ref_.growth_count();
        d.pmr_overflow_allocs = map_state_.overflow_allocations();
        d.pmr_chunk_requests = map_state_.chunk_requests();
        d.pmr_chunk_bytes = map_state_.chunk_bytes();
        return d;
    } else {
        return std::nullopt;
    }
}

template <typename Policy>
bool OrderBookImpl<Policy>::find_ref(uint64_t order_ref, IndexRef& ref) {
    if constexpr (Policy::kPooled) {
        ref = orders_by_ref_.find(order_ref);
        return ref != nullptr;
    } else {
        ref = orders_by_ref_.find(order_ref);
        return ref != orders_by_ref_.end();
    }
}

template <typename Policy>
typename OrderBookImpl<Policy>::OrderLocation& OrderBookImpl<Policy>::location_of(IndexRef ref) {
    if constexpr (Policy::kPooled) {
        return ref->value;
    } else {
        return ref->second;
    }
}

template <typename Policy>
template <typename MapT>
void OrderBookImpl<Policy>::insert_order(MapT& side_map, char side, uint64_t order_ref, uint32_t price_raw,
                                         uint32_t shares) {
    Level& level = side_map[price_raw]; // creates the level if new
    level.price_raw = price_raw;
    if constexpr (Policy::kPooled) {
        const uint32_t idx = level.push_back(*pool_, order_ref, side, shares);
        orders_by_ref_.insert(order_ref, OrderLocation{side, price_raw, idx});
    } else {
        level.orders.push_back(Order{order_ref, side, price_raw, shares});
        level.total_qty += shares;
        auto last = std::prev(level.orders.end());
        orders_by_ref_[order_ref] = OrderLocation{side, &level, last};
    }
}

template <typename Policy>
void OrderBookImpl<Policy>::add_order(uint64_t order_ref, char side, uint32_t price_raw, uint32_t shares) {
    if (side == 'B') {
        insert_order(bids_, side, order_ref, price_raw, shares);
    } else {
        insert_order(asks_, side, order_ref, price_raw, shares);
    }
}

template <typename Policy>
typename OrderBookImpl<Policy>::Level& OrderBookImpl<Policy>::level_of(const OrderLocation& loc) {
    if constexpr (Policy::kPooled) {
        return loc.side == 'B' ? bids_.find(loc.price_raw)->second : asks_.find(loc.price_raw)->second;
    } else {
        return *loc.level;
    }
}

template <typename Policy>
uint32_t& OrderBookImpl<Policy>::remaining_qty_of(const OrderLocation& loc) {
    if constexpr (Policy::kPooled) {
        return (*pool_)[loc.pool_idx].remaining_qty;
    } else {
        return loc.it->remaining_qty;
    }
}

template <typename Policy>
void OrderBookImpl<Policy>::erase_order(IndexRef ref_it) {
    OrderLocation loc = location_of(ref_it); // copy: orders_by_ref_.erase() below invalidates ref_it
    orders_by_ref_.erase(ref_it);

    Level& level = level_of(loc);
    bool now_empty;
    if constexpr (Policy::kPooled) {
        level.erase(*pool_, loc.pool_idx);
        now_empty = level.empty();
    } else {
        level.orders.erase(loc.it);
        now_empty = level.orders.empty();
    }
    if (now_empty) {
        const uint32_t price_raw = level.price_raw; // capture before the map erase destroys the level
        if (loc.side == 'B') {
            bids_.erase(price_raw);
        } else {
            asks_.erase(price_raw);
        }
    }
}

template <typename Policy>
void OrderBookImpl<Policy>::reduce_order(uint64_t order_ref, uint32_t qty) {
    IndexRef ref_it;
    if (!find_ref(order_ref, ref_it)) {
        ++unresolved_reference_count_;
        return;
    }

    const OrderLocation& loc = location_of(ref_it);
    uint32_t& remaining = remaining_qty_of(loc);

    uint32_t applied_qty = qty;
    if (applied_qty > remaining) {
        ++quantity_anomaly_count_;
        applied_qty = remaining; // clamp: never underflow remaining_qty
    }

    remaining -= applied_qty;
    level_of(loc).total_qty -= applied_qty;

    if (remaining == 0) {
        erase_order(ref_it);
    }
}

template <typename Policy>
void OrderBookImpl<Policy>::execute_order(uint64_t order_ref, uint32_t executed_shares) {
    reduce_order(order_ref, executed_shares);
}

template <typename Policy>
void OrderBookImpl<Policy>::cancel_order(uint64_t order_ref, uint32_t cancelled_shares) {
    reduce_order(order_ref, cancelled_shares);
}

template <typename Policy>
void OrderBookImpl<Policy>::delete_order(uint64_t order_ref) {
    IndexRef ref_it;
    if (!find_ref(order_ref, ref_it)) {
        ++unresolved_reference_count_;
        return;
    }

    const OrderLocation& loc = location_of(ref_it);
    level_of(loc).total_qty -= remaining_qty_of(loc); // full removal, regardless of remaining qty
    erase_order(ref_it);
}

template <typename Policy>
void OrderBookImpl<Policy>::replace_order(uint64_t original_order_ref, uint64_t new_order_ref,
                                          uint32_t new_price_raw, uint32_t new_shares) {
    IndexRef ref_it;
    if (!find_ref(original_order_ref, ref_it)) {
        ++unresolved_reference_count_;
        return;
    }

    // OrderReplaceMessage carries no side field -- capture it from the
    // original order before deleting, so the replacement lands on the
    // same side.
    char side = location_of(ref_it).side;

    delete_order(original_order_ref);
    add_order(new_order_ref, side, new_price_raw, new_shares);
}

template <typename Policy>
std::optional<uint32_t> OrderBookImpl<Policy>::best_bid() const {
    if (bids_.empty()) {
        return std::nullopt;
    }
    return bids_.begin()->first;
}

template <typename Policy>
std::optional<uint32_t> OrderBookImpl<Policy>::best_ask() const {
    if (asks_.empty()) {
        return std::nullopt;
    }
    return asks_.begin()->first;
}

template <typename Policy>
std::optional<uint32_t> OrderBookImpl<Policy>::spread() const {
    std::optional<uint32_t> bid = best_bid();
    std::optional<uint32_t> ask = best_ask();
    if (!bid || !ask) {
        return std::nullopt;
    }
    return *ask - *bid;
}

template <typename Policy>
std::optional<double> OrderBookImpl<Policy>::midpoint() const {
    std::optional<uint32_t> bid = best_bid();
    std::optional<uint32_t> ask = best_ask();
    if (!bid || !ask) {
        return std::nullopt;
    }
    return (itch_price_to_decimal(*bid) + itch_price_to_decimal(*ask)) / 2.0;
}

template <typename Policy>
uint32_t OrderBookImpl<Policy>::bid_qty_at_best() const {
    if (bids_.empty()) {
        return 0;
    }
    return bids_.begin()->second.total_qty;
}

template <typename Policy>
uint32_t OrderBookImpl<Policy>::ask_qty_at_best() const {
    if (asks_.empty()) {
        return 0;
    }
    return asks_.begin()->second.total_qty;
}

template <typename Policy>
std::optional<double> OrderBookImpl<Policy>::imbalance() const {
    double bid_qty = static_cast<double>(bid_qty_at_best());
    double ask_qty = static_cast<double>(ask_qty_at_best());
    double denom = bid_qty + ask_qty;
    if (denom == 0.0) {
        return std::nullopt; // both sides empty
    }
    return (bid_qty - ask_qty) / denom;
}

template <typename Policy>
std::vector<std::pair<uint32_t, uint32_t>> OrderBookImpl<Policy>::depth(char side, size_t n_levels) const {
    std::vector<std::pair<uint32_t, uint32_t>> result;
    result.reserve(n_levels);

    if (side == 'B') {
        for (auto it = bids_.begin(); it != bids_.end() && result.size() < n_levels; ++it) {
            result.emplace_back(it->first, it->second.total_qty);
        }
    } else {
        for (auto it = asks_.begin(); it != asks_.end() && result.size() < n_levels; ++it) {
            result.emplace_back(it->first, it->second.total_qty);
        }
    }

    return result;
}

template <typename Policy>
size_t OrderBookImpl<Policy>::depth(char side, size_t n_levels, std::pair<uint32_t, uint32_t>* out) const {
    size_t n = 0;
    if (side == 'B') {
        for (auto it = bids_.begin(); it != bids_.end() && n < n_levels; ++it) {
            out[n++] = {it->first, it->second.total_qty};
        }
    } else {
        for (auto it = asks_.begin(); it != asks_.end() && n < n_levels; ++it) {
            out[n++] = {it->first, it->second.total_qty};
        }
    }
    return n;
}

template <typename Policy>
size_t OrderBookImpl<Policy>::unresolved_reference_count() const {
    return unresolved_reference_count_;
}

template <typename Policy>
size_t OrderBookImpl<Policy>::quantity_anomaly_count() const {
    return quantity_anomaly_count_;
}

template class OrderBookImpl<StdPolicy>;
template class OrderBookImpl<PoolPolicy>;

} // namespace mde

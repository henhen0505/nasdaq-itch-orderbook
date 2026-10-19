#pragma once

#include "orderbook/flat_order_map.h"
#include "orderbook/order.h"
#include "orderbook/order_pool.h"
#include "orderbook/pmr_map_state.h"
#include "orderbook/price_level.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mde {

// Reconstructed in-memory limit order book for one symbol, rebuilt purely
// from ITCH message fields (add/execute/cancel/delete/replace). No
// database interaction -- persistence is handled separately by
// SnapshotWriter (src/persistence/snapshot_writer.h).
//
// Side convention matches ITCH's buy_sell_indicator field: 'B' = bid,
// 'S' = ask (see AddOrderMessage in src/parser/itch_messages.h).
//
// Unresolved-reference / quantity-anomaly policy: mutating calls that
// reference an order_ref not currently resting in this book (e.g. the
// originating Add Order predates the capture window -- the same scenario
// TradePriceResolver::unresolved_execution_count() already handles in
// src/persistence/ingest_writer.h) are no-op'd rather than crashing, and
// counted via unresolved_reference_count(). Execute/cancel calls whose
// requested quantity exceeds the order's remaining_qty are clamped to a
// full fill (never underflowed) and counted via quantity_anomaly_count().
//
// Storage policy (Stage 7): OrderBookImpl<StdPolicy> is the original
// std::list<Order>-per-level implementation, kept selectable as the
// correctness/benchmark baseline. OrderBookImpl<PoolPolicy> keeps each
// level's FIFO as an intrusive index-linked list over an OrderPool, so
// adding an order does no list-node heap allocation. `OrderBook` is the
// PoolPolicy implementation; both are explicitly instantiated in
// order_book.cpp.
//
// Stage 8a: PoolPolicy also removes the other two per-order/per-level hot-path
// allocation sources. The order index is a FlatOrderMap (one contiguous
// open-addressing table, no per-entry node) and the price-level maps use
// std::pmr containers over a per-book arena + unsynchronized_pool_resource
// (freed level nodes are recycled, the arena is a fixed buffer). StdPolicy is
// untouched: std::unordered_map index, std::allocator maps.
struct StdPolicy {
    static constexpr bool kPooled = false;
    using Level = PriceLevel;
    struct Location {
        char side;
        PriceLevel* level;
        std::list<Order>::iterator it;
    };
    using Index = std::unordered_map<uint64_t, Location>;
    using IndexRef = Index::iterator;
    template <typename Compare>
    using LevelMap = std::map<uint32_t, PriceLevel, Compare>;
    // No allocator state: the maps use std::allocator.
    struct MapState {
        template <typename Map>
        typename Map::allocator_type allocator() {
            return {};
        }
    };
};

struct PoolPolicy {
    static constexpr bool kPooled = true;
    using Level = PoolPriceLevel;
    struct Location {
        char side;
        uint32_t price_raw;
        uint32_t pool_idx;
    };
    using Index = FlatOrderMap<Location>;
    using IndexRef = Index::Entry*;
    template <typename Compare>
    using LevelMap = std::pmr::map<uint32_t, PoolPriceLevel, Compare>;
    using MapState = PoolMapState;
};

// Counters for the "no hot-path allocation" check that work under sanitizers
// (where the operator new hook is unavailable). index_growth and
// pmr_overflow_allocs must stay 0 after startup; the chunk counters are
// informational.
struct AllocDiagnostics {
    uint64_t index_growth = 0;        // FlatOrderMap reallocations
    uint64_t pmr_overflow_allocs = 0; // level-map allocations that fell through to operator new
    uint64_t pmr_chunk_requests = 0;  // chunks the node pool took from its arena
    uint64_t pmr_chunk_bytes = 0;     // bytes of those chunks

    AllocDiagnostics& operator+=(const AllocDiagnostics& o) {
        index_growth += o.index_growth;
        pmr_overflow_allocs += o.pmr_overflow_allocs;
        pmr_chunk_requests += o.pmr_chunk_requests;
        pmr_chunk_bytes += o.pmr_chunk_bytes;
        return *this;
    }
};

namespace detail {
// PoolPolicy books own PMR resources that point at each other and at their
// buffer, so a book can never be copied or moved (BookManager keeps books in
// an unordered_map, whose nodes never move, and builds them in place).
struct PinnedBook {
    PinnedBook() = default;
    PinnedBook(const PinnedBook&) = delete;
    PinnedBook& operator=(const PinnedBook&) = delete;
    PinnedBook(PinnedBook&&) = delete;
    PinnedBook& operator=(PinnedBook&&) = delete;
};
// StdPolicy books stay movable, exactly as before Stage 8a.
struct MovableBook {
    MovableBook() = default;
    MovableBook(MovableBook&&) noexcept = default;
    MovableBook& operator=(MovableBook&&) noexcept = default;
};
} // namespace detail

template <typename Policy>
class OrderBookImpl : private std::conditional_t<Policy::kPooled, detail::PinnedBook, detail::MovableBook> {
public:
    // `shared_pool` (PoolPolicy only): pool owned by the caller (BookManager)
    // that must outlive this book and stay at a stable address. If null, the
    // book owns a private pool of OrderPool::kDefaultCapacity slots.
    // StdPolicy ignores both arguments.
    // PoolPolicy books are neither copyable nor movable (detail::PinnedBook).
    explicit OrderBookImpl(OrderPool* shared_pool = nullptr);

    // The pool backing this book (nullptr for StdPolicy).
    const OrderPool* pool() const { return pool_; }

    // Growth/overflow counters of the PoolPolicy allocation machinery;
    // nullopt for StdPolicy (nothing is tracked there).
    std::optional<AllocDiagnostics> alloc_diagnostics() const;

    // --- Mutating operations, one per ITCH message type --------------------

    // Add Order ('A'/'F'): inserts a new resting order, creating the price
    // level on that side if it doesn't already exist.
    void add_order(uint64_t order_ref, char side, uint32_t price_raw, uint32_t shares);

    // Order Executed ('E') / Executed with Price ('C'): reduces the
    // order's remaining_qty (and its price level's total_qty) by
    // executed_shares. Removes the order once remaining_qty hits zero, and
    // removes the price level once its total_qty hits zero -- best_bid()/
    // best_ask() must never return an empty level.
    void execute_order(uint64_t order_ref, uint32_t executed_shares);

    // Order Cancel ('X'): identical reduction/cleanup mechanics to
    // execute_order() -- no trade implied, but the bookkeeping is the same.
    void cancel_order(uint64_t order_ref, uint32_t cancelled_shares);

    // Order Delete ('D'): full removal of the order regardless of its
    // remaining quantity, with the same price-level cleanup.
    void delete_order(uint64_t order_ref);

    // Order Replace ('U'): OrderReplaceMessage carries no side field, so
    // original_order_ref is looked up first to determine which side it's
    // on, *then* the original is deleted and a new order is added on that
    // same side, at the new price, with the new share count. This ordering
    // matters -- look up before delete.
    void replace_order(uint64_t original_order_ref, uint64_t new_order_ref, uint32_t new_price_raw,
                        uint32_t new_shares);

    // --- Queries -------------------------------------------------------

    // Price of the top level on each side (raw ITCH fixed-point units --
    // see itch_price_to_decimal() to convert). nullopt if that side is
    // empty.
    std::optional<uint32_t> best_bid() const;
    std::optional<uint32_t> best_ask() const;

    // best_ask() - best_bid(), raw fixed-point units. nullopt if either
    // side is empty.
    std::optional<uint32_t> spread() const;

    // (best_bid() + best_ask()) / 2, converted to decimal dollars via
    // itch_price_to_decimal() scaling. nullopt if either side is empty.
    std::optional<double> midpoint() const;

    // total_qty of the top-of-book level on each side, 0 if that side is
    // empty. Corresponds directly to book_snapshots.bid_qty_at_best /
    // ask_qty_at_best (sql/001_schema.sql).
    uint32_t bid_qty_at_best() const;
    uint32_t ask_qty_at_best() const;

    // (bid_qty_at_best - ask_qty_at_best) / (bid_qty_at_best +
    // ask_qty_at_best). nullopt if both sides are empty (zero denominator).
    std::optional<double> imbalance() const;

    // Top n_levels (price_raw, total_qty) pairs on the given side ('B' or
    // 'S'), best-first. Fewer than n_levels if the book doesn't have that
    // many levels on that side.
    std::vector<std::pair<uint32_t, uint32_t>> depth(char side, size_t n_levels) const;

    // Allocation-free overload (Stage 9 publish path): writes up to n_levels
    // (price_raw, total_qty) pairs, best-first, into caller storage `out`
    // (which must have room for n_levels pairs) and returns how many were
    // written. Same side convention and ordering as the vector overload.
    size_t depth(char side, size_t n_levels, std::pair<uint32_t, uint32_t>* out) const;

    // Count of execute/cancel/delete/replace calls referencing an
    // order_ref not currently resting in this book. No-op'd rather than
    // crashing; see the class comment for the full policy.
    size_t unresolved_reference_count() const;

    // Count of execute/cancel calls whose requested quantity exceeded the
    // order's remaining_qty. Clamped to a full fill rather than
    // underflowing remaining_qty; see the class comment for the full
    // policy.
    size_t quantity_anomaly_count() const;

private:
    // bids_ sorted descending (best bid = highest price = begin()); asks_
    // sorted ascending (best ask = lowest price = begin()).
    using Level = typename Policy::Level;
    using BidMap = typename Policy::template LevelMap<std::greater<uint32_t>>;
    using AskMap = typename Policy::template LevelMap<std::less<uint32_t>>;
    using OrderLocation = typename Policy::Location;
    using Index = typename Policy::Index;
    // StdPolicy: unordered_map iterator. PoolPolicy: FlatOrderMap::Entry*.
    using IndexRef = typename Policy::IndexRef;

    static Index make_index(const OrderPool* pool);
    // Looks up order_ref; false if absent. `ref` is valid until the next insert.
    bool find_ref(uint64_t order_ref, IndexRef& ref);
    static OrderLocation& location_of(IndexRef ref);

    // O(1) lookup from order_ref to everything needed to mutate it without
    // scanning. StdPolicy: side + PriceLevel* (stable, std::map is
    // node-based) + list iterator. PoolPolicy: side + price + pool index
    // (the level is re-found via the side map; the index is stable for the
    // slot's lifetime).

    // Inserts a new order into side_map (bids_ or asks_), creating the
    // price level if needed, and indexes it in orders_by_ref_. Caller must
    // pass the map matching `side` ('B' -> bids_, 'S' -> asks_).
    template <typename MapT>
    void insert_order(MapT& side_map, char side, uint64_t order_ref, uint32_t price_raw, uint32_t shares);

    // Shared reduction logic for execute_order()/cancel_order(): looks up
    // order_ref (no-op + unresolved_reference_count_ if absent), clamps
    // qty to the order's remaining_qty (+ quantity_anomaly_count_ if it
    // was clamped), decrements remaining_qty and the price level's
    // total_qty by the applied amount, and fully removes the order (via
    // erase_order()) once remaining_qty reaches zero.
    void reduce_order(uint64_t order_ref, uint32_t qty);

    // Fully removes the order at ref_it from its price level's FIFO list
    // and from orders_by_ref_, then removes the price level itself from
    // bids_/asks_ if that was its last order. Does NOT adjust total_qty --
    // callers (delete_order(), reduce_order()'s full-consumption path)
    // are responsible for that before calling this.
    void erase_order(IndexRef ref_it);

    // Policy-specific access to the price level / remaining qty of a located order.
    Level& level_of(const OrderLocation& loc);
    uint32_t& remaining_qty_of(const OrderLocation& loc);

    // Declaration order is the destruction contract (reverse): the index and
    // the level maps die first, then the allocator state they draw from
    // (arena buffer last of all), then the order pool.
    std::unique_ptr<OrderPool> own_pool_; // PoolPolicy standalone book only
    OrderPool* pool_ = nullptr;
    typename Policy::MapState map_state_;
    BidMap bids_;
    AskMap asks_;
    Index orders_by_ref_;

    size_t unresolved_reference_count_ = 0;
    size_t quantity_anomaly_count_ = 0;
};

using OrderBook = OrderBookImpl<PoolPolicy>;
using StdOrderBook = OrderBookImpl<StdPolicy>;

static_assert(!std::is_copy_constructible_v<OrderBook> && !std::is_move_constructible_v<OrderBook> &&
                  !std::is_copy_assignable_v<OrderBook> && !std::is_move_assignable_v<OrderBook>,
              "PoolPolicy books hold self-referential PMR resources and must not be copied or moved");
static_assert(std::is_move_constructible_v<StdOrderBook>, "StdPolicy books stay movable");

} // namespace mde

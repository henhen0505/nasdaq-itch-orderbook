#pragma once

#include "orderbook/order_book.h"
#include "parser/itch_messages.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>

namespace mde {

// Owns one OrderBook per stock_locate and dispatches parsed ITCH messages
// to the right book's mutating operation. System Event ('S') and Stock
// Directory ('R') messages don't affect book state and are ignored --
// the parser already resolves ticker filtering, so BookManager only
// ever deals in stock_locate, never tickers.
//
// Stage 7: BookManagerImpl<Policy> selects the order-book storage. `BookManager`
// (non-templated name, existing public API) is the PoolPolicy implementation;
// `StdBookManager` is the original std::list implementation, kept as the
// correctness/benchmark baseline. Both are explicitly instantiated in
// book_manager.cpp.
//
// PoolPolicy: one OrderPool per manager, shared by all of its books (the
// manager is the pool's only user; no pool state crosses a thread). The
// 65,536-slot default capacity assumes the parser's ticker allowlist is
// active (5 symbols sharing one pool); without the allowlist the pool grows
// in chunks (never drops) and growth_count() becomes non-zero. Move-only:
// books hold a pointer to the heap-allocated pool, which keeps its address
// across moves. The manager's move is a node-stealing unordered_map move:
// PoolPolicy books are non-movable (their PMR resources are self-referential)
// but are never moved, only the map that owns them.
template <typename Policy>
class BookManagerImpl {
public:
    using Book = OrderBookImpl<Policy>;

    explicit BookManagerImpl(size_t pool_capacity = OrderPool::kDefaultCapacity) {
        if constexpr (Policy::kPooled) {
            pool_ = std::make_unique<OrderPool>(pool_capacity);
            // Room for 8 books without a bucket-array rehash (the allowlist
            // yields 5). Books beyond that rehash on first sight: a counted
            // warmup-time allocation, never silent (see alloc_diagnostics()).
            books_.reserve(8);
        } else {
            (void)pool_capacity;
        }
    }
    BookManagerImpl(BookManagerImpl&&) noexcept = default;
    BookManagerImpl& operator=(BookManagerImpl&&) noexcept = default;

    // Looks up (creating if needed) the OrderBook for msg's stock_locate
    // and applies the matching mutating operation: Add Order ('A'/'F') ->
    // add_order(), Order Executed ('E') / Executed with Price ('C') ->
    // execute_order(), Order Cancel ('X') -> cancel_order(), Order Delete
    // ('D') -> delete_order(), Order Replace ('U') -> replace_order().
    // System Event and Stock Directory messages are no-ops.
    //
    // Returns the stock_locate of the book that was just mutated, or
    // std::nullopt for System Event / Stock Directory messages (which
    // mutate no book). Lets callers (e.g. the loader's snapshot cadence
    // policy in src/persistence/loader.cpp) know what changed without
    // duplicating this message-type dispatch logic themselves.
    std::optional<uint16_t> process(const ItchMessage& msg);

    // Returns the book for stock_locate, or nullptr if no message for that
    // stock_locate has been processed yet.
    const Book* get_book(uint16_t stock_locate) const;

    // The shared pool (nullptr for StdPolicy), for counters/diagnostics.
    const OrderPool* pool() const { return pool_.get(); }

    // PoolPolicy: allocation-machinery counters summed over all books
    // (see AllocDiagnostics); nullopt for StdPolicy.
    std::optional<AllocDiagnostics> alloc_diagnostics() const {
        if constexpr (Policy::kPooled) {
            AllocDiagnostics total;
            for (const auto& kv : books_) {
                total += *kv.second.alloc_diagnostics();
            }
            return total;
        } else {
            return std::nullopt;
        }
    }

private:
    std::unique_ptr<OrderPool> pool_; // declared before books_: outlives them
    std::unordered_map<uint16_t, Book> books_;
};

using BookManager = BookManagerImpl<PoolPolicy>;
using StdBookManager = BookManagerImpl<StdPolicy>;

} // namespace mde

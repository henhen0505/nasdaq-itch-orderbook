// Stage 7: OrderPool, intrusive-list PoolPriceLevel, and PoolPolicy books
// under tiny pool capacities (growth path, slot reuse, stale indices).

#include "orderbook/book_manager.h"
#include "orderbook/order_book.h"
#include "orderbook/order_pool.h"
#include "orderbook/pmr_map_state.h"
#include "orderbook/price_level.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory_resource>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <vector>

using namespace mde;

// --- OrderPool ---------------------------------------------------------------

TEST(OrderPoolTest, AllocFreeRoundTripAndLifoReuse) {
    OrderPool pool(8);
    const uint32_t a = pool.alloc();
    const uint32_t b = pool.alloc();
    EXPECT_NE(a, b);
    pool[a].order_ref = 11;
    pool[b].order_ref = 22;
    EXPECT_EQ(pool.live(), 2u);

    pool.free(a);
    pool.free(b);
    EXPECT_EQ(pool.live(), 0u);
    // LIFO: last freed comes back first, then the earlier one.
    EXPECT_EQ(pool.alloc(), b);
    EXPECT_EQ(pool.alloc(), a);
    EXPECT_EQ(pool.alloc_count(), 4u);
    EXPECT_EQ(pool.free_count(), 2u);
    EXPECT_EQ(pool.peak_live(), 2u);
}

TEST(OrderPoolTest, GrowsInChunksWithoutInvalidatingExistingSlots) {
    OrderPool pool(4);
    EXPECT_EQ(pool.capacity(), 4u);
    std::vector<uint32_t> idx;
    for (uint64_t i = 0; i < 4; ++i) {
        idx.push_back(pool.alloc());
        pool[idx.back()].order_ref = 100 + i;
    }
    EXPECT_EQ(pool.growth_count(), 0u);
    PoolOrder* before = &pool[idx[0]];

    for (uint64_t i = 4; i < 20; ++i) {
        idx.push_back(pool.alloc());
        pool[idx.back()].order_ref = 100 + i;
    }
    EXPECT_GE(pool.growth_count(), 1u);
    EXPECT_EQ(pool.capacity(), 20u);
    EXPECT_EQ(&pool[idx[0]], before); // chunks never move
    for (uint64_t i = 0; i < idx.size(); ++i) {
        EXPECT_EQ(pool[idx[i]].order_ref, 100 + i); // nothing dropped or overwritten
    }
}

TEST(OrderPoolTest, DoubleFreeAndOutOfRangeThrow) {
    OrderPool pool(4);
    const uint32_t a = pool.alloc();
    pool.free(a);
    EXPECT_THROW(pool.free(a), std::logic_error);
    EXPECT_THROW(pool.free(3), std::logic_error); // never allocated
}

// --- PoolPriceLevel intrusive list -------------------------------------------

namespace {
std::vector<uint64_t> refs(const PoolPriceLevel& lvl, OrderPool& pool) {
    std::vector<uint64_t> out;
    for (uint32_t i = lvl.head_idx; i != OrderPool::kNull; i = pool[i].next) {
        out.push_back(pool[i].order_ref);
    }
    return out;
}
} // namespace

TEST(PoolPriceLevelTest, FifoAndEraseHeadMiddleTail) {
    OrderPool pool(4);
    PoolPriceLevel lvl;
    lvl.price_raw = 500;
    const uint32_t i1 = lvl.push_back(pool, 1, 'B', 10);
    const uint32_t i2 = lvl.push_back(pool, 2, 'B', 20);
    const uint32_t i3 = lvl.push_back(pool, 3, 'B', 30);
    const uint32_t i4 = lvl.push_back(pool, 4, 'B', 40);
    EXPECT_EQ(refs(lvl, pool), (std::vector<uint64_t>{1, 2, 3, 4}));
    EXPECT_EQ(lvl.order_count, 4u);
    EXPECT_EQ(lvl.total_qty, 100u);

    lvl.erase(pool, i2); // middle
    EXPECT_EQ(refs(lvl, pool), (std::vector<uint64_t>{1, 3, 4}));
    lvl.erase(pool, i1); // head
    EXPECT_EQ(refs(lvl, pool), (std::vector<uint64_t>{3, 4}));
    lvl.erase(pool, i4); // tail
    EXPECT_EQ(refs(lvl, pool), (std::vector<uint64_t>{3}));
    EXPECT_EQ(lvl.head_idx, i3);
    EXPECT_EQ(lvl.tail_idx, i3);
    lvl.erase(pool, i3); // last
    EXPECT_TRUE(lvl.empty());
    EXPECT_EQ(lvl.head_idx, OrderPool::kNull);
    EXPECT_EQ(lvl.tail_idx, OrderPool::kNull);
    EXPECT_EQ(pool.live(), 0u);
}

// --- PoolPolicy book: growth, slot reuse, stale refs --------------------------

TEST(PoolBookTest, TinyCapacityForcesGrowthAndMatchesStdBook) {
    OrderPool pool(2);
    OrderBookImpl<PoolPolicy> pooled(&pool);
    OrderBookImpl<StdPolicy> baseline;

    uint64_t state = 12345;
    auto rnd = [&state]() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(state >> 33);
    };
    uint64_t next_ref = 1;
    for (int i = 0; i < 20000; ++i) {
        const uint32_t pick = rnd() % 100;
        const uint64_t ref = next_ref > 1 ? 1 + rnd() % (next_ref + 2) : 1; // may be unknown/stale
        if (pick < 45 || next_ref == 1) {
            const char side = (rnd() & 1) ? 'B' : 'S';
            const uint32_t px = 1000 + (rnd() % 20) * 10;
            const uint32_t qty = 1 + rnd() % 300;
            pooled.add_order(next_ref, side, px, qty);
            baseline.add_order(next_ref, side, px, qty);
            ++next_ref;
        } else if (pick < 65) {
            const uint32_t q = 1 + rnd() % 400;
            pooled.execute_order(ref, q);
            baseline.execute_order(ref, q);
        } else if (pick < 75) {
            const uint32_t q = 1 + rnd() % 400;
            pooled.cancel_order(ref, q);
            baseline.cancel_order(ref, q);
        } else if (pick < 90) {
            pooled.delete_order(ref);
            baseline.delete_order(ref);
        } else {
            const uint32_t px = 1000 + (rnd() % 20) * 10;
            const uint32_t qty = 1 + rnd() % 300;
            pooled.replace_order(ref, next_ref, px, qty);
            baseline.replace_order(ref, next_ref, px, qty);
            ++next_ref;
        }
        ASSERT_EQ(pooled.best_bid(), baseline.best_bid()) << "step " << i;
        ASSERT_EQ(pooled.best_ask(), baseline.best_ask()) << "step " << i;
        ASSERT_EQ(pooled.bid_qty_at_best(), baseline.bid_qty_at_best()) << "step " << i;
        ASSERT_EQ(pooled.ask_qty_at_best(), baseline.ask_qty_at_best()) << "step " << i;
    }
    EXPECT_EQ(pooled.unresolved_reference_count(), baseline.unresolved_reference_count());
    EXPECT_EQ(pooled.quantity_anomaly_count(), baseline.quantity_anomaly_count());
    EXPECT_EQ(pooled.depth('B', 100), baseline.depth('B', 100));
    EXPECT_EQ(pooled.depth('S', 100), baseline.depth('S', 100));
    EXPECT_GE(pool.growth_count(), 1u);
    EXPECT_GT(pool.free_count(), 0u); // slots were recycled
    EXPECT_EQ(pool.alloc_count() - pool.free_count(), pool.live());
}

TEST(PoolBookTest, StaleRefAfterSlotReuseIsUnresolvedAndNewOrderUntouched) {
    OrderPool pool(4);
    OrderBookImpl<PoolPolicy> book(&pool);
    book.add_order(1, 'B', 1000, 100);
    book.delete_order(1);             // slot freed
    book.add_order(2, 'B', 1010, 50); // reuses the same slot index
    EXPECT_EQ(pool.alloc_count(), 2u);
    EXPECT_EQ(pool.capacity(), 4u);

    book.execute_order(1, 100); // stale ref: must not touch order 2's slot
    EXPECT_EQ(book.unresolved_reference_count(), 1u);
    EXPECT_EQ(book.bid_qty_at_best(), 50u);
    ASSERT_TRUE(book.best_bid().has_value());
    EXPECT_EQ(*book.best_bid(), 1010u);

    book.delete_order(2);
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_EQ(pool.live(), 0u);
}

TEST(PoolBookTest, BookManagerSharesOnePoolAcrossBooks) {
    BookManager manager(4);
    AddOrderMessage m{};
    m.header.message_type = 'A';
    m.buy_sell_indicator = 'B';
    m.shares = 10;
    m.price_raw = 1000;
    for (uint16_t loc = 1; loc <= 3; ++loc) {
        for (uint64_t k = 0; k < 5; ++k) {
            m.header.stock_locate = loc;
            m.order_reference_number = loc * 100 + k;
            manager.process(ItchMessage{m});
        }
    }
    ASSERT_NE(manager.pool(), nullptr);
    EXPECT_EQ(manager.pool()->live(), 15u);
    EXPECT_GE(manager.pool()->growth_count(), 1u);
    EXPECT_EQ(manager.get_book(2)->bid_qty_at_best(), 50u);
}

// --- Stage 8a: PMR level maps + non-movable PoolPolicy books ---------------

TEST(PoolBookTest, PoolBookIsPinnedButStdBookStaysMovable) {
    static_assert(!std::is_copy_constructible_v<OrderBook>);
    static_assert(!std::is_move_constructible_v<OrderBook>);
    static_assert(!std::is_copy_assignable_v<OrderBook>);
    static_assert(!std::is_move_assignable_v<OrderBook>);
    static_assert(std::is_move_constructible_v<StdOrderBook>);
    static_assert(std::is_move_assignable_v<StdOrderBook>);
    // BookManagerImpl itself stays move-constructible/assignable for both policies.
    static_assert(std::is_nothrow_move_constructible_v<BookManager>);
    static_assert(std::is_nothrow_move_assignable_v<BookManager>);
    static_assert(std::is_nothrow_move_constructible_v<StdBookManager>);
    SUCCEED();
}

TEST(PoolBookTest, BooksInAnUnorderedMapSurviveRehashAtTheSameAddress) {
    // BookManager keeps books in unordered_map<uint16_t, Book>; with a
    // non-movable Book this relies on try_emplace/operator[] constructing in
    // place and on node-based storage never relocating a value.
    OrderPool pool(64);
    std::unordered_map<uint16_t, OrderBook> books;
    OrderBook& first = books.try_emplace(1, &pool).first->second;
    first.add_order(1, 'B', 1000, 10);
    const OrderBook* addr = &first;
    for (uint16_t loc = 2; loc <= 40; ++loc) { // forces several rehashes
        books.try_emplace(loc, &pool);
    }
    EXPECT_EQ(&books.at(1), addr);
    EXPECT_EQ(books.at(1).best_bid(), std::optional<uint32_t>(1000));
    books.at(1).add_order(2, 'S', 1100, 5); // PMR maps still valid after the rehashes
    EXPECT_EQ(books.at(1).best_ask(), std::optional<uint32_t>(1100));
    // operator[] default-constructs (own pool) -- must also compile and work.
    OrderBook& dflt = books[999];
    dflt.add_order(7, 'B', 5, 1);
    EXPECT_EQ(dflt.best_bid(), std::optional<uint32_t>(5));
}

TEST(PoolBookTest, MovingTheManagerKeepsBooksAtTheirAddressesAndUsable) {
    BookManager a(64);
    AddOrderMessage m{};
    m.header.message_type = 'A';
    m.header.stock_locate = 3;
    m.order_reference_number = 1;
    m.buy_sell_indicator = 'B';
    m.shares = 10;
    m.price_raw = 1000;
    a.process(ItchMessage{m});
    const BookManager::Book* before = a.get_book(3);
    ASSERT_NE(before, nullptr);

    BookManager b(std::move(a));
    EXPECT_EQ(b.get_book(3), before);
    m.order_reference_number = 2;
    m.buy_sell_indicator = 'S';
    m.price_raw = 1100;
    b.process(ItchMessage{m});
    EXPECT_EQ(b.get_book(3)->best_bid(), std::optional<uint32_t>(1000));
    EXPECT_EQ(b.get_book(3)->best_ask(), std::optional<uint32_t>(1100));

    BookManager c(64);
    c = std::move(b);
    EXPECT_EQ(c.get_book(3), before);
}

TEST(PoolBookTest, LevelMapArenaOverflowIsCountedNotSilent) {
    // A deliberately tiny arena: the maps keep working but every fall-through
    // to operator new is visible in overflow_allocations().
    PoolMapState tiny(512);
    using Map = std::pmr::map<uint32_t, uint32_t>;
    {
        Map map(tiny.allocator<Map>());
        for (uint32_t k = 0; k < 500; ++k) {
            map[k] = k * 2;
        }
        EXPECT_GT(tiny.overflow_allocations(), 0u);
        for (uint32_t k = 0; k < 500; ++k) {
            ASSERT_EQ(map.at(k), k * 2);
        }
    }
    // A generously sized arena serves the same workload without touching the heap.
    PoolMapState roomy;
    {
        Map map(roomy.allocator<Map>());
        for (uint32_t k = 0; k < 500; ++k) {
            map[k] = k;
        }
        for (uint32_t k = 0; k < 500; k += 2) {
            map.erase(k);
        }
        for (uint32_t k = 0; k < 500; k += 2) {
            map[k] = k; // recycled nodes
        }
    }
    EXPECT_EQ(roomy.overflow_allocations(), 0u);
    EXPECT_GE(roomy.chunk_requests(), 1u);
}

TEST(PoolBookTest, PoolBookStillAnswersLikeStdBookAfterHeavyLevelChurn) {
    OrderBook pool_book;
    StdOrderBook std_book;
    uint64_t ref = 1;
    for (int round = 0; round < 200; ++round) {
        for (uint32_t p = 0; p < 30; ++p) {
            const char side = (p & 1) ? 'B' : 'S';
            pool_book.add_order(ref, side, 1000 + p * 7, 10 + p);
            std_book.add_order(ref, side, 1000 + p * 7, 10 + p);
            ++ref;
        }
        for (uint64_t r = ref - 30; r < ref; ++r) { // delete every level created this round
            pool_book.delete_order(r);
            std_book.delete_order(r);
        }
    }
    EXPECT_EQ(pool_book.best_bid(), std_book.best_bid());
    EXPECT_EQ(pool_book.best_ask(), std_book.best_ask());
    EXPECT_FALSE(pool_book.best_bid().has_value());
    EXPECT_EQ(pool_book.alloc_diagnostics()->pmr_overflow_allocs, 0u);
    EXPECT_EQ(pool_book.alloc_diagnostics()->index_growth, 0u);
    EXPECT_FALSE(std_book.alloc_diagnostics().has_value());
}

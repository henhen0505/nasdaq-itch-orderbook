#include "pipeline/spsc_queue.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

using namespace mde;

namespace {

// Payload with redundant fields so a torn / misordered slot is detectable.
struct Item {
    uint64_t seq = 0;
    uint64_t inv = 0;
    uint64_t triple = 0;
};

Item make_item(uint64_t seq) {
    return Item{seq, ~seq, seq * 3};
}

bool item_ok(const Item& it, uint64_t expected_seq) {
    return it.seq == expected_seq && it.inv == ~expected_seq && it.triple == expected_seq * 3;
}

template <size_t Capacity>
void check_boundaries() {
    SpscQueue<Item, Capacity> q;
    Item out;

    // Empty.
    EXPECT_FALSE(q.try_pop(out));

    // Fill to exactly Capacity; the next push must fail and not overwrite.
    for (size_t i = 0; i < Capacity; ++i) {
        ASSERT_TRUE(q.try_push(make_item(i))) << "push " << i;
    }
    EXPECT_FALSE(q.try_push(make_item(9999)));
    EXPECT_FALSE(q.try_push(make_item(9999)));

    // Drain in FIFO order.
    for (size_t i = 0; i < Capacity; ++i) {
        ASSERT_TRUE(q.try_pop(out));
        EXPECT_TRUE(item_ok(out, i));
    }
    EXPECT_FALSE(q.try_pop(out));

    // Many full/empty cycles on one thread: forces the index to wrap the
    // buffer repeatedly, and exercises stale cached indices each cycle.
    uint64_t next_push = 100;
    uint64_t next_pop = 100;
    for (int cycle = 0; cycle < 50; ++cycle) {
        const size_t burst = (cycle % Capacity) + 1; // 1..Capacity
        for (size_t i = 0; i < burst; ++i) {
            ASSERT_TRUE(q.try_push(make_item(next_push++)));
        }
        for (size_t i = 0; i < burst; ++i) {
            ASSERT_TRUE(q.try_pop(out));
            ASSERT_TRUE(item_ok(out, next_pop++));
        }
        ASSERT_FALSE(q.try_pop(out));
    }
}

template <size_t Capacity>
void check_two_thread_stress(uint64_t total) {
    SpscQueue<Item, Capacity> q;
    std::atomic<bool> go{false};
    std::atomic<bool> abort_producer{false}; // consumer failure must not hang the producer
    uint64_t bad_at = 0;
    bool failed = false;
    uint64_t received = 0;

    std::thread producer([&] {
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (uint64_t i = 0; i < total; ++i) {
            const Item it = make_item(i);
            unsigned spins = 0;
            while (!q.try_push(it)) {
                if (abort_producer.load(std::memory_order_relaxed)) {
                    return;
                }
                if ((++spins & 63u) == 0) {
                    std::this_thread::yield();
                }
            }
        }
    });
    std::thread consumer([&] {
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        Item out;
        unsigned spins = 0;
        while (received < total) {
            if (q.try_pop(out)) {
                if (!item_ok(out, received)) {
                    failed = true;
                    bad_at = received;
                    abort_producer.store(true, std::memory_order_relaxed);
                    return;
                }
                ++received;
            } else if ((++spins & 63u) == 0) {
                std::this_thread::yield();
            }
        }
    });
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    EXPECT_FALSE(failed) << "FIFO/integrity violation at item " << bad_at;
    EXPECT_EQ(received, total);
    EXPECT_LE(q.max_occupancy(), Capacity);
}

} // namespace

TEST(SpscQueueTest, BoundariesCapacity1) { check_boundaries<1>(); }
TEST(SpscQueueTest, BoundariesCapacity2) { check_boundaries<2>(); }
TEST(SpscQueueTest, BoundariesCapacity4) { check_boundaries<4>(); }
TEST(SpscQueueTest, BoundariesCapacity8) { check_boundaries<8>(); }

TEST(SpscQueueTest, CountersAreConsumerAndProducerLocal) {
    SpscQueue<Item, 2> q;
    Item out;
    EXPECT_FALSE(q.try_pop(out));
    EXPECT_EQ(q.empty_polls(), 1u);
    ASSERT_TRUE(q.try_push(make_item(0)));
    ASSERT_TRUE(q.try_push(make_item(1)));
    EXPECT_FALSE(q.try_push(make_item(2)));
    EXPECT_EQ(q.full_spins(), 1u);
    ASSERT_TRUE(q.try_pop(out));
    EXPECT_EQ(q.max_occupancy(), 2u);
}

TEST(SpscQueueTest, StressCapacity1) { check_two_thread_stress<1>(1000000); }
TEST(SpscQueueTest, StressCapacity2) { check_two_thread_stress<2>(1000000); }
TEST(SpscQueueTest, StressCapacity4) { check_two_thread_stress<4>(1000000); }
TEST(SpscQueueTest, StressCapacity8) { check_two_thread_stress<8>(1000000); }
TEST(SpscQueueTest, StressCapacity1024) { check_two_thread_stress<1024>(2000000); }

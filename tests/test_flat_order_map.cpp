#include "orderbook/flat_order_map.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <vector>

using namespace mde;

namespace {

struct Val {
    uint32_t a;
    uint32_t b;
    bool operator==(const Val& o) const { return a == o.a && b == o.b; }
};
using Map = FlatOrderMap<Val>;

Val val_for(uint64_t k) { return Val{static_cast<uint32_t>(k * 7 + 1), static_cast<uint32_t>(k >> 3)}; }

// Full-content equivalence with a reference unordered_map: same size, every
// reference key found with the same value, and (via the key universe) no
// extra key found.
void expect_equivalent(const Map& m, const std::unordered_map<uint64_t, Val>& ref, uint64_t key_universe,
                       const char* what) {
    ASSERT_EQ(m.size(), ref.size()) << what;
    for (uint64_t k = 0; k < key_universe; ++k) {
        const Map::Entry* e = m.find(k);
        auto it = ref.find(k);
        if (it == ref.end()) {
            ASSERT_EQ(e, nullptr) << what << " key " << k << " should be absent";
        } else {
            ASSERT_NE(e, nullptr) << what << " key " << k << " should be present";
            ASSERT_EQ(e->value, it->second) << what << " key " << k;
        }
    }
}

} // namespace

TEST(FlatOrderMapTest, InsertFindEraseRoundTrip) {
    Map m(64);
    EXPECT_EQ(m.capacity(), 64u);
    EXPECT_EQ(m.find(42), nullptr);
    Map::Entry* e = m.insert(42, val_for(42));
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->key, 42u);
    EXPECT_EQ(m.size(), 1u);
    ASSERT_NE(m.find(42), nullptr);
    EXPECT_EQ(m.find(42)->value, val_for(42));
    m.erase(m.find(42));
    EXPECT_EQ(m.size(), 0u);
    EXPECT_EQ(m.find(42), nullptr);
    EXPECT_EQ(m.growth_count(), 0u);
}

TEST(FlatOrderMapTest, CapacityRoundsUpToPowerOfTwoWithMinimumEight) {
    EXPECT_EQ(Map(0).capacity(), 8u);
    EXPECT_EQ(Map(9).capacity(), 16u);
    EXPECT_EQ(Map(1000).capacity(), 1024u);
    EXPECT_EQ(Map(1024).capacity(), 1024u);
}

TEST(FlatOrderMapTest, FindStillWorksForKeysProbedPastAnErasedEntry) {
    // 40 keys in 64 slots (62% load) guarantees long probe chains. Erasing
    // every other key leaves tombstones in the middle of those chains; the
    // survivors must still be found (a tombstone must not end a probe).
    Map m(64);
    std::vector<uint64_t> keys;
    for (uint64_t k = 1; k <= 40; ++k) {
        keys.push_back(k);
        m.insert(k, val_for(k));
    }
    ASSERT_EQ(m.growth_count(), 0u);
    for (size_t i = 0; i < keys.size(); i += 2) {
        m.erase(m.find(keys[i]));
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        const Map::Entry* e = m.find(keys[i]);
        if (i % 2 == 0) {
            EXPECT_EQ(e, nullptr) << keys[i];
        } else {
            ASSERT_NE(e, nullptr) << keys[i];
            EXPECT_EQ(e->value, val_for(keys[i]));
        }
    }
    EXPECT_EQ(m.growth_count(), 0u);
}

TEST(FlatOrderMapTest, InsertOfPresentKeyOverwritesAndNeverDuplicatesBehindATombstone) {
    Map m(64);
    // Fill a dense run so some keys sit behind other keys' slots, erase an
    // early one to leave a tombstone on their chain, then re-insert a later
    // key: it must overwrite in place (size unchanged, one entry), not take
    // the tombstone and leave a second copy further along.
    for (uint64_t k = 1; k <= 20; ++k) {
        m.insert(k, val_for(k));
    }
    for (uint64_t k = 1; k <= 20; ++k) {
        if (k % 3 == 0) {
            m.erase(m.find(k));
        }
    }
    const size_t before = m.size();
    for (uint64_t k = 1; k <= 20; ++k) {
        if (k % 3 != 0) {
            m.insert(k, Val{999, static_cast<uint32_t>(k)});
        }
    }
    EXPECT_EQ(m.size(), before);
    for (uint64_t k = 1; k <= 20; ++k) {
        const Map::Entry* e = m.find(k);
        if (k % 3 == 0) {
            EXPECT_EQ(e, nullptr);
        } else {
            ASSERT_NE(e, nullptr);
            EXPECT_EQ(e->value.a, 999u);
        }
    }
}

TEST(FlatOrderMapTest, InsertReusesATombstoneInsteadOfConsumingAnEmptySlot) {
    Map m(64);
    m.insert(5, val_for(5));
    m.erase(m.find(5));
    ASSERT_EQ(m.tombstones(), 1u);
    // Same key, same probe path: it must land on its own tombstone.
    m.insert(5, val_for(5));
    EXPECT_EQ(m.size(), 1u);
    EXPECT_EQ(m.tombstones(), 0u);
    EXPECT_EQ(m.growth_count(), 0u);
}

TEST(FlatOrderMapTest, CrossingTheLoadLimitGrowsAndIsCounted) {
    Map m(64); // max used = 64 * 0.7 = 44
    for (uint64_t k = 1; k <= 44; ++k) {
        m.insert(k, val_for(k));
    }
    EXPECT_EQ(m.growth_count(), 0u) << "44 entries fit under the 70% limit";
    EXPECT_EQ(m.capacity(), 64u);
    m.insert(45, val_for(45));
    EXPECT_EQ(m.growth_count(), 1u) << "the 45th entry must trigger a counted, flagged growth";
    EXPECT_EQ(m.capacity(), 128u);
    for (uint64_t k = 1; k <= 45; ++k) {
        ASSERT_NE(m.find(k), nullptr) << k;
        EXPECT_EQ(m.find(k)->value, val_for(k));
    }
    EXPECT_EQ(m.size(), 45u);
}

TEST(FlatOrderMapTest, TombstoneChurnTriggersACountedSameSizeRebuildNotAnUnboundedProbe) {
    // Live set stays tiny while every erase leaves a tombstone and every key
    // is fresh, so Deleted slots accumulate until the 70% (live + tombstone)
    // limit forces a rebuild. The table must stay probe-bounded throughout
    // (find of an absent key terminates) and the rebuild must be counted and
    // keep the same capacity (live entries are far below 35%).
    Map m(64);
    uint64_t next = 1;
    for (int i = 0; i < 2000; ++i) {
        const uint64_t k = next++;
        m.insert(k, val_for(k));
        ASSERT_EQ(m.find(k)->value, val_for(k));
        m.erase(m.find(k));
        ASSERT_EQ(m.find(k), nullptr);
        ASSERT_EQ(m.find(next + 123456), nullptr); // absent-key probe must terminate
        ASSERT_LE(m.size() + m.tombstones(), m.capacity() * 7 / 10);
    }
    EXPECT_EQ(m.size(), 0u);
    EXPECT_EQ(m.capacity(), 64u);
    EXPECT_GT(m.growth_count(), 0u) << "tombstone buildup must be a counted event";
}

TEST(FlatOrderMapTest, EraseRejectsForeignAndNonOccupiedEntries) {
    Map a(64);
    Map b(64);
    Map::Entry* e = a.insert(5, val_for(5));
    EXPECT_THROW(a.erase(nullptr), std::logic_error);
    EXPECT_THROW(b.erase(e), std::logic_error);
    a.erase(e);
    EXPECT_THROW(a.erase(e), std::logic_error) << "double erase";
}

TEST(FlatOrderMapTest, ReserveGrowsOnlyWhenNeededAndIsCounted) {
    Map m(64);
    m.reserve(10);
    EXPECT_EQ(m.growth_count(), 0u);
    m.reserve(100);
    EXPECT_EQ(m.growth_count(), 1u);
    EXPECT_GE(m.capacity() * 7 / 10, 100u);
}

TEST(FlatOrderMapTest, ZeroAndSequentialAndHighBitKeysWork) {
    Map m(256);
    const std::vector<uint64_t> keys = {0, 1, 2, 3, ~0ull, ~0ull - 1, 1ull << 63, 1ull << 32, 12345678901234ull};
    for (uint64_t k : keys) {
        m.insert(k, val_for(k));
    }
    for (uint64_t k : keys) {
        ASSERT_NE(m.find(k), nullptr) << k;
        EXPECT_EQ(m.find(k)->value, val_for(k));
    }
}

// Randomised differential test against std::unordered_map: same operation
// sequence, then full-content comparison. Small capacities and a key universe
// a few times the capacity force heavy erase/reinsert churn, tombstone
// reclaim, tombstone-filled tables, and growth/rebuilds.
TEST(FlatOrderMapTest, RandomisedDifferentialAgainstUnorderedMapWithChurn) {
    struct Config {
        size_t capacity;
        uint64_t key_universe;
        int ops;
        unsigned insert_pct;
        unsigned erase_pct;
    };
    const std::vector<Config> configs = {
        {8, 12, 20000, 50, 45},      // tiny table, constant growth/rebuild
        {64, 40, 60000, 40, 55},     // churn below the load limit: tombstones dominate
        {64, 400, 60000, 60, 35},    // grows several times
        {1024, 600, 100000, 45, 50}, // mid-size churn
        {256, 100000, 60000, 70, 25} // sparse keys, mostly inserts
    };
    uint32_t seed = 12345;
    for (const Config& c : configs) {
        std::mt19937_64 rng(seed++);
        Map m(c.capacity);
        std::unordered_map<uint64_t, Val> ref;
        for (int i = 0; i < c.ops; ++i) {
            const uint64_t k = rng() % c.key_universe;
            const unsigned roll = static_cast<unsigned>(rng() % 100);
            if (roll < c.insert_pct) {
                const Val v{static_cast<uint32_t>(rng()), static_cast<uint32_t>(i)};
                m.insert(k, v); // insert-or-assign, like ref[k] = v
                ref[k] = v;
            } else if (roll < c.insert_pct + c.erase_pct) {
                Map::Entry* e = m.find(k);
                auto it = ref.find(k);
                ASSERT_EQ(e != nullptr, it != ref.end()) << "op " << i;
                if (e != nullptr) {
                    m.erase(e);
                    ref.erase(it);
                }
            } else {
                const Map::Entry* e = m.find(k);
                auto it = ref.find(k);
                ASSERT_EQ(e != nullptr, it != ref.end()) << "op " << i;
                if (e != nullptr) {
                    ASSERT_EQ(e->value, it->second);
                }
            }
            ASSERT_EQ(m.size(), ref.size()) << "op " << i;
            ASSERT_LE(m.size() + m.tombstones(), m.capacity() * 7 / 10) << "op " << i;
            if (i % 2500 == 0) {
                expect_equivalent(m, ref, c.key_universe < 5000 ? c.key_universe : 5000, "periodic");
                if (::testing::Test::HasFatalFailure()) {
                    return;
                }
            }
        }
        if (c.key_universe <= 5000) {
            expect_equivalent(m, ref, c.key_universe, "final");
        } else {
            for (const auto& kv : ref) {
                const Map::Entry* e = m.find(kv.first);
                ASSERT_NE(e, nullptr);
                ASSERT_EQ(e->value, kv.second);
            }
        }
    }
}

#include "pipeline/latency_histogram.h"

#include <gtest/gtest.h>

#ifdef MDE_ALLOC_COUNTER_ENABLED
#include "alloc_counter.h"
#endif

#include <cmath>
#include <cstdint>
#include <limits>
#include <sstream>
#include <type_traits>
#include <utility>

using mde::LatencyHistogram;

// Structural no-allocation guarantee (holds in every build, sanitizers included).
static_assert(std::is_trivially_destructible_v<LatencyHistogram>, "no owned resources");
static_assert(std::is_trivially_copyable_v<LatencyHistogram>, "no pointers / heap members");
static_assert(sizeof(LatencyHistogram) < 16 * 1024, "fixed small storage");
static_assert(noexcept(std::declval<LatencyHistogram&>().record(int64_t{1})), "record() must not throw");
static_assert(LatencyHistogram::kBucketCount == 1408, "bucket layout");

TEST(LatencyHistogramTest, FloorLog2IsPortableAndGuardsZero) {
    EXPECT_EQ(mde::detail::floor_log2_u64(0), -1);
    EXPECT_EQ(mde::detail::floor_log2_u64(1), 0);
    EXPECT_EQ(mde::detail::floor_log2_u64(2), 1);
    EXPECT_EQ(mde::detail::floor_log2_u64(3), 1);
    EXPECT_EQ(mde::detail::floor_log2_u64(127), 6);
    EXPECT_EQ(mde::detail::floor_log2_u64(128), 7);
    EXPECT_EQ(mde::detail::floor_log2_u64(1ull << 63), 63);
    EXPECT_EQ(mde::detail::floor_log2_u64(~0ull), 63);
}

TEST(LatencyHistogramTest, BucketBoundaries) {
    EXPECT_EQ(LatencyHistogram::bucket_for(1), 1u);
    EXPECT_EQ(LatencyHistogram::bucket_for(127), 127u);
    EXPECT_EQ(LatencyHistogram::bucket_for(128), 128u);
    EXPECT_EQ(LatencyHistogram::bucket_for(129), 128u); // 2 ns wide
    EXPECT_EQ(LatencyHistogram::bucket_for(130), 129u);
    EXPECT_EQ(LatencyHistogram::bucket_for(255), 191u);
    EXPECT_EQ(LatencyHistogram::bucket_for(256), 192u); // 4 ns wide from here
    EXPECT_EQ(LatencyHistogram::bucket_for(259), 192u);
    EXPECT_EQ(LatencyHistogram::bucket_for(260), 193u);
    EXPECT_LT(LatencyHistogram::bucket_for(LatencyHistogram::kMaxTrackable), LatencyHistogram::kBucketCount);
    EXPECT_EQ(LatencyHistogram::lowest_value(128), 128u);
    EXPECT_EQ(LatencyHistogram::highest_value(128), 129u);
    EXPECT_EQ(LatencyHistogram::lowest_value(192), 256u);
    EXPECT_EQ(LatencyHistogram::highest_value(192), 259u);
}

TEST(LatencyHistogramTest, BucketMapIsMonotonicContiguousAndRoundTrips) {
    // Contiguity: buckets 1..last tile the value range with no gap or overlap.
    for (size_t i = 1; i + 1 < LatencyHistogram::kBucketCount; ++i) {
        ASSERT_EQ(LatencyHistogram::highest_value(i) + 1, LatencyHistogram::lowest_value(i + 1)) << i;
    }
    auto check = [](uint64_t v) {
        const size_t b = LatencyHistogram::bucket_for(v);
        ASSERT_LT(b, LatencyHistogram::kBucketCount) << v;
        ASSERT_LE(LatencyHistogram::lowest_value(b), v) << v;
        ASSERT_GE(LatencyHistogram::highest_value(b), v) << v;
        const double width =
            static_cast<double>(LatencyHistogram::highest_value(b) - LatencyHistogram::lowest_value(b) + 1);
        if (v < LatencyHistogram::kSubBucketCount) {
            ASSERT_EQ(width, 1.0) << v; // exact below 128 ns
        } else {
            ASSERT_LE(width / static_cast<double>(LatencyHistogram::lowest_value(b)), 1.0 / 64.0 + 1e-12) << v;
        }
    };
    // Exhaustive over 1..3M (monotonic + round trip + precision), then around every power of two.
    size_t prev = 0;
    for (uint64_t v = 1; v <= 3'000'000; ++v) {
        const size_t b = LatencyHistogram::bucket_for(v);
        ASSERT_GE(b, prev) << v;
        prev = b;
        check(v);
    }
    for (int p = 7; p <= 26; ++p) {
        const uint64_t base = 1ull << p;
        check(base - 1);
        check(base);
        check(base + 1);
    }
    check(LatencyHistogram::kMaxTrackable);
}

TEST(LatencyHistogramTest, EmptyHistogramReturnsZeros) {
    LatencyHistogram h;
    EXPECT_EQ(h.total_count(), 0u);
    EXPECT_EQ(h.percentile(50), 0u);
    EXPECT_EQ(h.percentile(100), 0u);
    EXPECT_EQ(h.min(), 0u);
    EXPECT_EQ(h.max(), 0u);
    EXPECT_EQ(h.mean(), 0.0);
    EXPECT_EQ(h.stddev(), 0.0);
    EXPECT_EQ(h.overflow_count(), 0u);
    EXPECT_EQ(h.clamped_count(), 0u);
    EXPECT_EQ(h.count_above(10), 0u);
}

TEST(LatencyHistogramTest, SingleSampleAllPercentilesEqualIt) {
    for (int64_t v : {int64_t{1}, int64_t{77}, int64_t{1000}, int64_t{123456}, int64_t{99'999'999}}) {
        LatencyHistogram h;
        h.record(v);
        for (double p : {0.0, 0.1, 50.0, 99.0, 99.9, 100.0}) {
            EXPECT_EQ(h.percentile(p), static_cast<uint64_t>(v)) << "v=" << v << " p=" << p;
        }
        EXPECT_EQ(h.min(), static_cast<uint64_t>(v));
        EXPECT_EQ(h.max(), static_cast<uint64_t>(v));
    }
}

TEST(LatencyHistogramTest, AllSameValue) {
    LatencyHistogram h;
    for (int i = 0; i < 5000; ++i) {
        h.record(4321);
    }
    EXPECT_EQ(h.percentile(50), 4321u);
    EXPECT_EQ(h.percentile(99), 4321u);
    EXPECT_EQ(h.percentile(99.9), 4321u);
    EXPECT_EQ(h.max(), 4321u);
    EXPECT_DOUBLE_EQ(h.mean(), 4321.0);
    EXPECT_NEAR(h.stddev(), 0.0, 1e-6);
}

TEST(LatencyHistogramTest, KnownDistributionOneToHundredIsExact) {
    LatencyHistogram h; // all < 128 ns: exact buckets
    for (int64_t v = 1; v <= 100; ++v) {
        h.record(v);
    }
    EXPECT_EQ(h.percentile(50), 50u);
    EXPECT_EQ(h.percentile(99), 99u);
    EXPECT_EQ(h.percentile(99.9), 100u); // rank ceil(99.9) = 100
    EXPECT_EQ(h.percentile(100), 100u);
    EXPECT_EQ(h.percentile(1), 1u);
    EXPECT_EQ(h.percentile(0), 1u);
    EXPECT_EQ(h.min(), 1u);
    EXPECT_EQ(h.max(), 100u);
    EXPECT_DOUBLE_EQ(h.mean(), 50.5);
    EXPECT_NEAR(h.stddev(), std::sqrt((100.0 * 100.0 - 1.0) / 12.0), 1e-9);
}

TEST(LatencyHistogramTest, RankOffByOneCases) {
    {
        // 99 x 1 and one 50: p99 is rank 99 -> 1; anything above 99 reaches the 50.
        LatencyHistogram h;
        for (int i = 0; i < 99; ++i) {
            h.record(1);
        }
        h.record(50);
        EXPECT_EQ(h.percentile(99), 1u);
        EXPECT_EQ(h.percentile(99.1), 50u);
        EXPECT_EQ(h.percentile(100), 50u);
    }
    {
        // N = 1000: p99.9 is rank 999 exactly (99.9/100*1000 is 999.0000000000001 in float64).
        LatencyHistogram h;
        for (int i = 0; i < 999; ++i) {
            h.record(5);
        }
        h.record(100);
        EXPECT_EQ(h.percentile(99.9), 5u) << "rank 999 must not round up to 1000";
        EXPECT_EQ(h.percentile(99.95), 100u);
        EXPECT_EQ(h.percentile(100), 100u);
        h.reset();
        for (int i = 0; i < 998; ++i) {
            h.record(5);
        }
        h.record(100);
        h.record(100);
        EXPECT_EQ(h.percentile(99.9), 100u);
    }
}

TEST(LatencyHistogramTest, UniformOneToThousandWithinBucketError) {
    LatencyHistogram h;
    for (int64_t v = 1; v <= 1000; ++v) {
        h.record(v);
    }
    // Reported value is the upper edge of the bucket: >= true value, < 1.57% above.
    struct Case {
        double p;
        uint64_t truth;
    };
    for (const Case& c : {Case{50, 500}, Case{99, 990}, Case{99.9, 999}, Case{100, 1000}}) {
        const uint64_t got = h.percentile(c.p);
        EXPECT_GE(got, c.truth) << c.p;
        EXPECT_LE(static_cast<double>(got), static_cast<double>(c.truth) * (1.0 + 1.0 / 64.0)) << c.p;
    }
    EXPECT_EQ(h.percentile(100), h.max());
}

TEST(LatencyHistogramTest, NegativeAndZeroDeltasClampToOneAndAreCounted) {
    LatencyHistogram h;
    h.record(-5);
    h.record(0);
    h.record(std::numeric_limits<int64_t>::min());
    EXPECT_EQ(h.clamped_count(), 3u);
    EXPECT_EQ(h.total_count(), 3u);
    EXPECT_EQ(h.min(), 1u);
    EXPECT_EQ(h.max(), 1u);
    EXPECT_EQ(h.percentile(50), 1u);
    EXPECT_EQ(h.overflow_count(), 0u);
    h.record(1); // a genuine 1 ns is not "clamped"
    EXPECT_EQ(h.clamped_count(), 3u);
    EXPECT_EQ(h.total_count(), 4u);
}

TEST(LatencyHistogramTest, OverflowIsCountedAndRankedAboveEverything) {
    LatencyHistogram h;
    h.record(static_cast<int64_t>(LatencyHistogram::kMaxTrackable)); // exactly 100 ms: in range
    EXPECT_EQ(h.overflow_count(), 0u);
    h.record(static_cast<int64_t>(LatencyHistogram::kMaxTrackable) + 1);
    EXPECT_EQ(h.overflow_count(), 1u);
    EXPECT_EQ(h.total_count(), 2u);

    LatencyHistogram m;
    for (int i = 0; i < 99; ++i) {
        m.record(10);
    }
    m.record(500'000'000);
    EXPECT_EQ(m.overflow_count(), 1u);
    EXPECT_EQ(m.percentile(99), 10u);
    EXPECT_EQ(m.percentile(99.5), 500'000'000u); // rank 100 is the overflow sample
    EXPECT_EQ(m.max(), 500'000'000u);
    EXPECT_EQ(m.count_above(1000), 1u);

    LatencyHistogram all;
    all.record(200'000'000);
    all.record(std::numeric_limits<int64_t>::max());
    EXPECT_EQ(all.overflow_count(), 2u);
    EXPECT_EQ(all.total_count(), 2u);
    EXPECT_EQ(all.percentile(50), static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
    EXPECT_EQ(all.percentile(100), all.max());
    EXPECT_EQ(all.min(), 200'000'000u);
    EXPECT_TRUE(std::isfinite(all.stddev()));
}

TEST(LatencyHistogramTest, CountAboveIsBucketResolutionLowerBound) {
    LatencyHistogram h;
    for (int64_t v = 1; v <= 100; ++v) {
        h.record(v);
    }
    EXPECT_EQ(h.count_above(90), 10u); // exact below 128 ns
    EXPECT_EQ(h.count_above(100), 0u);
    EXPECT_EQ(h.count_above(0), 100u);
    EXPECT_THROW(h.count_above(LatencyHistogram::kMaxTrackable), std::invalid_argument);
}

TEST(LatencyHistogramTest, InvalidPercentileThrows) {
    LatencyHistogram h;
    h.record(1);
    EXPECT_THROW(h.percentile(-0.1), std::invalid_argument);
    EXPECT_THROW(h.percentile(100.1), std::invalid_argument);
    EXPECT_THROW(h.percentile(std::nan("")), std::invalid_argument);
}

TEST(LatencyHistogramTest, ResetClearsEverything) {
    LatencyHistogram h;
    h.record(-1);
    h.record(200'000'000);
    h.record(42);
    h.reset();
    EXPECT_EQ(h.total_count(), 0u);
    EXPECT_EQ(h.clamped_count(), 0u);
    EXPECT_EQ(h.overflow_count(), 0u);
    EXPECT_EQ(h.percentile(50), 0u);
    EXPECT_EQ(h.max(), 0u);
    h.record(7);
    EXPECT_EQ(h.min(), 7u);
}

TEST(LatencyHistogramTest, ReportPrintsClampedAndOverflow) {
    LatencyHistogram h;
    h.record(-1);
    h.record(300);
    std::ostringstream os;
    h.report(os);
    EXPECT_NE(os.str().find("clamped"), std::string::npos);
    EXPECT_NE(os.str().find("overflow"), std::string::npos);
    EXPECT_NE(os.str().find("p99.9"), std::string::npos);
}

#ifdef MDE_ALLOC_COUNTER_ENABLED
TEST(LatencyHistogramTest, RecordDoesNotAllocate) {
    LatencyHistogram h; // storage is part of the object
    const uint64_t before = alloc_counter::thread_count();
    for (int64_t i = -10; i < 1'000'000; ++i) {
        h.record(i * 251 % 150'000'000);
    }
    EXPECT_EQ(alloc_counter::thread_count() - before, 0u);
    EXPECT_GT(h.overflow_count(), 0u);
    EXPECT_GT(h.clamped_count(), 0u);
}
#endif

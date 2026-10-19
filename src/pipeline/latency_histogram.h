#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <ostream>
#include <stdexcept>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace mde {

namespace detail {

// floor(log2(v)) for v > 0; returns -1 for v == 0 (guarded here, independently
// of the intrinsics, whose result is undefined for 0).
inline int floor_log2_u64(uint64_t v) noexcept {
    if (v == 0) {
        return -1;
    }
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long idx = 0;
    _BitScanReverse64(&idx, v);
    return static_cast<int>(idx);
#elif defined(__GNUC__) || defined(__clang__)
    return 63 - __builtin_clzll(v);
#else
    int r = 0;
    while (v >>= 1) {
        ++r;
    }
    return r;
#endif
}

} // namespace detail

// Fixed-bucket, allocation-free, log-linear (HdrHistogram-style) histogram of
// nanosecond latencies. No pointers, no heap: sizeof is ~11 KB and the object
// can live on the stack or inside a result struct.
//
// Layout: values 1..127 each have their own bucket (1 ns resolution). Above
// that, each power-of-two group [2^p, 2^(p+1)), p >= 7, is split into 64
// equal sub-buckets, so a bucket is at most 1/64 of its lower bound wide
// (<= 1.56% relative error, i.e. "2 significant digits"). Range is
// 1 ns .. kMaxTrackable (10^8 ns = 100 ms): 128 + 20*64 = 1408 buckets.
// Samples above kMaxTrackable go to a separate overflow counter.
//
// record() takes a SIGNED delta (cross-thread clock reads can disagree under
// virtualization / skew). A delta <= 0 is clamped to 1 ns before any bucket
// math and counted in clamped_count() so the clamping is visible, not silent.
//
// Percentile definition (nearest-rank, HdrHistogram "highest equivalent
// value" convention): for N recorded samples (overflow samples included,
// ranked above every in-range sample), percentile(p) with 0 < p <= 100 is the
// value of the sample at rank r = ceil(p/100 * N) (r >= 1), reported as the
// UPPER edge of the bucket holding that sample, capped at max(). So for
// samples below 128 ns the answer is exact; above that it is within one
// bucket width (<= 1.56%) above the true value, and p100 == max() exactly.
// If rank r falls among overflow samples, max() is returned. p == 0 is
// treated as rank 1. An empty histogram returns 0 for every statistic.
//
// min(), max(), mean(), stddev() cover ALL samples (overflow included, after
// clamping). stddev() is the population standard deviation of the recorded
// (clamped) values, from running sum and sum of squares in float64.
//
// Not thread-safe: one writer, and read only after the writer is done.
class LatencyHistogram {
public:
    static constexpr uint64_t kMaxTrackable = 100'000'000ull; // 100 ms in ns
    static constexpr int kSubBucketBits = 7;
    static constexpr uint64_t kSubBucketCount = 1ull << kSubBucketBits; // 128
    static constexpr uint64_t kSubBucketHalf = kSubBucketCount / 2;      // 64
    static constexpr int kTopExponent = 26;                              // 2^26 <= 1e8 < 2^27
    static constexpr size_t kBucketCount =
        kSubBucketCount + static_cast<size_t>(kTopExponent - kSubBucketBits + 1) * kSubBucketHalf; // 1408

    // O(1), allocation-free, never throws.
    void record(int64_t delta_ns) noexcept {
        uint64_t v = 1;
        if (delta_ns <= 0) {
            ++clamped_count_;
        } else {
            v = static_cast<uint64_t>(delta_ns);
        }
        ++total_count_;
        const double dv = static_cast<double>(v);
        sum_ += dv;
        sum_sq_ += dv * dv;
        if (v < min_) {
            min_ = v;
        }
        if (v > max_) {
            max_ = v;
        }
        if (v > kMaxTrackable) {
            ++overflow_count_;
            return;
        }
        ++counts_[bucket_for(v)];
    }

    // Bucket index for 1 <= v <= kMaxTrackable. Monotonic non-decreasing in v.
    static size_t bucket_for(uint64_t v) noexcept {
        if (v < kSubBucketCount) {
            return static_cast<size_t>(v);
        }
        const int p = detail::floor_log2_u64(v);
        const int shift = p - (kSubBucketBits - 1); // v >> shift is in [64, 127]
        return static_cast<size_t>(kSubBucketCount) + static_cast<size_t>(p - kSubBucketBits) * kSubBucketHalf +
               static_cast<size_t>((v >> shift) - kSubBucketHalf);
    }

    // Smallest / largest value that maps to bucket `idx`.
    static uint64_t lowest_value(size_t idx) noexcept {
        if (idx < kSubBucketCount) {
            return idx;
        }
        const size_t j = idx - static_cast<size_t>(kSubBucketCount);
        const int shift = static_cast<int>(j / kSubBucketHalf) + 1;
        return (kSubBucketHalf + (j % kSubBucketHalf)) << shift;
    }
    static uint64_t highest_value(size_t idx) noexcept {
        if (idx < kSubBucketCount) {
            return idx;
        }
        const size_t j = idx - static_cast<size_t>(kSubBucketCount);
        const int shift = static_cast<int>(j / kSubBucketHalf) + 1;
        return lowest_value(idx) + ((1ull << shift) - 1);
    }

    // See the class comment for the definition. Report-time only (linear scan).
    uint64_t percentile(double p) const {
        if (!(p >= 0.0 && p <= 100.0)) { // also rejects NaN
            throw std::invalid_argument("LatencyHistogram::percentile: p must be in [0, 100]");
        }
        if (total_count_ == 0) {
            return 0;
        }
        const double target = p / 100.0 * static_cast<double>(total_count_);
        // p/100*N is inexact in float64 (e.g. 99.9/100*1000 = 999.0000000000001);
        // snap values within 1e-6 of an integer so ceil() is not off by one.
        const double nearest = std::round(target);
        double rank_d = (std::fabs(target - nearest) < 1e-6) ? nearest : std::ceil(target);
        if (rank_d < 1.0) {
            rank_d = 1.0;
        }
        uint64_t rank = static_cast<uint64_t>(rank_d);
        if (rank > total_count_) {
            rank = total_count_;
        }
        uint64_t cumulative = 0;
        for (size_t i = 0; i < kBucketCount; ++i) {
            cumulative += counts_[i];
            if (cumulative >= rank) {
                const uint64_t hi = highest_value(i);
                return hi < max_ ? hi : max_;
            }
        }
        return max_; // rank falls among the overflow samples
    }

    // Lower bound on the number of samples strictly greater than
    // `threshold_ns`, at bucket resolution: counts samples in buckets whose
    // lowest value exceeds the threshold, plus overflow samples. Samples
    // sharing a bucket with the threshold are not counted. threshold_ns must
    // be < kMaxTrackable (overflow values are not stored individually).
    uint64_t count_above(uint64_t threshold_ns) const {
        if (threshold_ns >= kMaxTrackable) {
            throw std::invalid_argument("LatencyHistogram::count_above: threshold must be < kMaxTrackable");
        }
        uint64_t n = overflow_count_;
        for (size_t i = 0; i < kBucketCount; ++i) {
            if (lowest_value(i) > threshold_ns) {
                n += counts_[i];
            }
        }
        return n;
    }

    uint64_t min() const noexcept { return total_count_ == 0 ? 0 : min_; }
    uint64_t max() const noexcept { return max_; }
    double mean() const noexcept { return total_count_ == 0 ? 0.0 : sum_ / static_cast<double>(total_count_); }
    double stddev() const noexcept {
        if (total_count_ == 0) {
            return 0.0;
        }
        const double n = static_cast<double>(total_count_);
        const double m = sum_ / n;
        const double var = sum_sq_ / n - m * m;
        return var > 0.0 ? std::sqrt(var) : 0.0;
    }
    uint64_t total_count() const noexcept { return total_count_; }
    uint64_t overflow_count() const noexcept { return overflow_count_; }
    // Samples whose delta was <= 0 and were recorded as 1 ns.
    uint64_t clamped_count() const noexcept { return clamped_count_; }

    void reset() noexcept { *this = LatencyHistogram(); }

    // p50, p99, p99.9, max, mean, stddev, counts. Values in ns.
    void report(std::ostream& out) const {
        out << "  count=" << total_count_ << " clamped(<=0 -> 1ns)=" << clamped_count_
            << " overflow(>100ms)=" << overflow_count_ << "\n";
        out << "  min=" << min() << "ns p50=" << percentile(50) << "ns p99=" << percentile(99)
            << "ns p99.9=" << percentile(99.9) << "ns max=" << max() << "ns\n";
        out << std::fixed << std::setprecision(1) << "  mean=" << mean() << "ns stddev=" << stddev() << "ns\n";
        out.unsetf(std::ios::floatfield);
    }

private:
    uint64_t counts_[kBucketCount] = {};
    uint64_t total_count_ = 0;
    uint64_t overflow_count_ = 0;
    uint64_t clamped_count_ = 0;
    uint64_t min_ = std::numeric_limits<uint64_t>::max();
    uint64_t max_ = 0;
    double sum_ = 0.0;
    double sum_sq_ = 0.0;
};

} // namespace mde

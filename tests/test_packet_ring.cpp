#include "feed/packet_ring.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

using namespace mde;
using namespace mde::feed;

namespace {

// A "packet" whose bytes are a pure function of its first sequence, so a torn
// or mismatched fetch is detectable.
std::vector<uint8_t> pattern_packet(uint64_t first_seq, uint16_t count, size_t len = 64) {
    std::vector<uint8_t> p(len);
    for (size_t i = 0; i < len; ++i) {
        p[i] = static_cast<uint8_t>((first_seq * 31 + i * 7) & 0xFF);
    }
    p[0] = static_cast<uint8_t>(count);
    return p;
}

} // namespace

TEST(PacketRingTest, FetchFindsThePacketContainingASequence) {
    PacketRing ring(8);
    // packets: [1..3], [4..4], [5..9]
    ASSERT_TRUE(ring.store(1, 3, pattern_packet(1, 3).data(), 64));
    ASSERT_TRUE(ring.store(4, 1, pattern_packet(4, 1).data(), 64));
    ASSERT_TRUE(ring.store(5, 5, pattern_packet(5, 5).data(), 64));

    uint8_t out[kMaxPacketSize];
    size_t len = 0;
    for (uint64_t seq = 1; seq <= 9; ++seq) {
        ASSERT_TRUE(ring.fetch(seq, out, len)) << seq;
        const uint64_t first = seq <= 3 ? 1 : (seq == 4 ? 4 : 5);
        const uint16_t count = seq <= 3 ? 3 : (seq == 4 ? 1 : 5);
        EXPECT_EQ(0, std::memcmp(out, pattern_packet(first, count).data(), 64)) << seq;
    }
    EXPECT_FALSE(ring.fetch(10, out, len));
    EXPECT_FALSE(ring.fetch(0, out, len));
}

TEST(PacketRingTest, EvictsOldestAndCountsIt) {
    PacketRing ring(3);
    for (uint64_t i = 0; i < 5; ++i) {
        ASSERT_TRUE(ring.store(1 + i * 2, 2, pattern_packet(1 + i * 2, 2).data(), 64));
    }
    EXPECT_EQ(2u, ring.evicted_count());
    EXPECT_EQ(3u, ring.size());
    uint8_t out[kMaxPacketSize];
    size_t len;
    EXPECT_FALSE(ring.fetch(1, out, len)); // packets 1 and 3 are gone
    EXPECT_FALSE(ring.fetch(4, out, len));
    EXPECT_TRUE(ring.fetch(5, out, len));
    EXPECT_TRUE(ring.fetch(10, out, len));
}

TEST(PacketRingTest, RejectsBadStores) {
    PacketRing ring(4);
    uint8_t big[kMaxPacketSize + 1] = {};
    EXPECT_FALSE(ring.store(1, 1, big, sizeof(big)));
    EXPECT_FALSE(ring.store(1, 0, big, 10));
    ASSERT_TRUE(ring.store(10, 5, big, 30));
    EXPECT_FALSE(ring.store(12, 1, big, 30)); // overlaps the previous range
    EXPECT_TRUE(ring.store(15, 1, big, 30));
    EXPECT_THROW(PacketRing(0), std::invalid_argument);
}

TEST(PacketRingTest, SequenceGapInStoredPacketsIsAHoleNotAMatch) {
    PacketRing ring(4);
    uint8_t buf[40] = {};
    ASSERT_TRUE(ring.store(1, 2, buf, 40));
    ASSERT_TRUE(ring.store(10, 2, buf, 40)); // 3..9 never stored
    uint8_t out[kMaxPacketSize];
    size_t len;
    EXPECT_TRUE(ring.fetch(2, out, len));
    EXPECT_FALSE(ring.fetch(5, out, len));
    EXPECT_TRUE(ring.fetch(11, out, len));
}

// Mutex discipline: a writer thread stores while a reader thread fetches. Every
// successful fetch must be internally consistent (the bytes match the pattern of
// the packet that owns the sequence). Run under TSan this checks the lock.
TEST(PacketRingTest, ConcurrentStoreAndFetchAreConsistent) {
    constexpr uint64_t kPackets = 20000;
    constexpr uint16_t kPerPacket = 3;
    PacketRing ring(64);
    std::atomic<uint64_t> stored{0};
    std::atomic<bool> bad{false};
    std::atomic<uint64_t> hits{0};

    std::thread writer([&] {
        for (uint64_t i = 0; i < kPackets; ++i) {
            const uint64_t first = 1 + i * kPerPacket;
            const auto p = pattern_packet(first, kPerPacket);
            ring.store(first, kPerPacket, p.data(), p.size());
            stored.store(i + 1, std::memory_order_release);
        }
    });
    std::thread reader([&] {
        uint8_t out[kMaxPacketSize];
        size_t len = 0;
        uint64_t spins = 0;
        while (stored.load(std::memory_order_acquire) < kPackets) {
            const uint64_t n = stored.load(std::memory_order_acquire);
            if (n == 0) {
                continue;
            }
            const uint64_t pkt = (n - 1 > 8) ? n - 1 - (spins++ % 8) : n - 1;
            const uint64_t seq = 1 + pkt * kPerPacket + (pkt % kPerPacket);
            if (ring.fetch(seq, out, len)) {
                hits.fetch_add(1, std::memory_order_relaxed);
                const uint64_t first = 1 + pkt * kPerPacket;
                if (len != 64 || std::memcmp(out, pattern_packet(first, kPerPacket).data(), 64) != 0) {
                    bad.store(true);
                }
            }
        }
    });
    writer.join();
    reader.join();
    EXPECT_FALSE(bad.load());
    EXPECT_GT(hits.load(), 0u);
    EXPECT_EQ(kPackets - 64, ring.evicted_count());
}

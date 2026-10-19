#include "feed_test_helpers.h"

#include <gtest/gtest.h>

#include <cstring>
#include <random>
#include <thread>
#include <vector>

using namespace mde;
using namespace mde::feed;
using namespace mde::feed::testing;

// Golden constants (filled from a reference run; identical on MSVC and g++).
#define GOLDEN_U64_0 6597103971274460346ull
#define GOLDEN_U64_1 7386862472818278521ull
#define GOLDEN_U64_2 12716877617435052285ull
#define GOLDEN_U64_3 10325298820568433954ull
#define GOLDEN_U53_0 3221242173473857ull
#define GOLDEN_U53_1 3606866441805800ull
#define GOLDEN_U53_2 6209412899138209ull
#define GOLDEN_U53_3 5041649814730680ull
#define GOLDEN_B1500 536u,600u,1034u,839u,861u,311u
#define GOLDEN_B7 0u,4u,3u,1u,0u,0u
#define GOLDEN_SENT 200ull
#define GOLDEN_DROPPED 72ull
#define GOLDEN_DUP 14ull
#define GOLDEN_REORD 30ull
#define GOLDEN_TRUNC 14ull
#define GOLDEN_CORR 23ull
#define GOLDEN_NDELIV 142
#define GOLDEN_BBIG 2684650835u,80186816u,11660295u,2820277215u,2755996683u,1259197091u
#define GOLDEN_HASH 6622431935337116568ull

namespace {

uint64_t fnv1a(uint64_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// Packet i carries 3 R frames, sequence 1 + 3*i.
std::vector<uint8_t> test_packet(uint64_t i) { return r_packet("FAULTY", 1 + 3 * i, 3); }

struct Drained {
    std::vector<std::vector<uint8_t>> packets;
};

Drained drain(FaultyChannel& ch) {
    Drained d;
    uint8_t buf[kMaxPacketSize];
    for (;;) {
        const int n = ch.recv(buf, sizeof(buf), 10);
        if (n <= 0) {
            break;
        }
        d.packets.emplace_back(buf, buf + n);
    }
    return d;
}

Drained run_faults(const FaultyChannel::Config& cfg, uint64_t n_packets) {
    FaultyChannel ch(cfg);
    for (uint64_t i = 0; i < n_packets; ++i) {
        const auto p = test_packet(i);
        EXPECT_EQ(static_cast<int>(p.size()), ch.send(p.data(), p.size()));
    }
    ch.close();
    return drain(ch);
}

FaultyChannel::Config all_faults(uint64_t seed) {
    FaultyChannel::Config c;
    c.seed = seed;
    c.drop_rate = 0.2;
    c.burst_drop_max = 2;
    c.dup_rate = 0.1;
    c.reorder_rate = 0.2;
    c.max_reorder_delay = 3;
    c.truncate_rate = 0.1;
    c.corrupt_len_rate = 0.2;
    return c;
}

} // namespace

// std::mt19937_64's output is mandated by the standard: the 10000th value of a
// default-constructed engine is 9981545732273789042. Proves the raw generator
// is the same on this compiler/library.
TEST(FaultyChannelTest, Mt19937_64MatchesTheStandardsMandatedValue) {
    std::mt19937_64 g;
    uint64_t v = 0;
    for (int i = 0; i < 10000; ++i) v = g();
    EXPECT_EQ(9981545732273789042ull, v);
}

// Golden values for the hand-rolled mappings. The same constants must pass on
// MSVC and g++; if they ever differ the fault sequences would silently differ
// between platforms.
TEST(FaultyChannelTest, PortableRngGoldenValues) {
    PortableRng r(12345);
    EXPECT_EQ(GOLDEN_U64_0, r.next_u64());
    EXPECT_EQ(GOLDEN_U64_1, r.next_u64());
    EXPECT_EQ(GOLDEN_U64_2, r.next_u64());
    EXPECT_EQ(GOLDEN_U64_3, r.next_u64());

    PortableRng r2(12345);
    const uint64_t u53[] = {GOLDEN_U53_0, GOLDEN_U53_1, GOLDEN_U53_2, GOLDEN_U53_3};
    for (uint64_t g : u53) {
        EXPECT_EQ(g, r2.next_u53());
    }

    PortableRng r3(12345);
    const uint32_t below1500[] = {GOLDEN_B1500};
    for (uint32_t g : below1500) {
        EXPECT_EQ(g, r3.next_below(1500));
    }
    const uint32_t below7[] = {GOLDEN_B7};
    for (uint32_t g : below7) {
        EXPECT_EQ(g, r3.next_below(7));
    }
    // A bound that is not a power of two exercises the rejection branch's
    // threshold arithmetic; the first draws are fixed too.
    const uint32_t below_big[] = {GOLDEN_BBIG};
    for (uint32_t g : below_big) {
        EXPECT_EQ(g, r3.next_below(3000000000u));
    }
}

TEST(FaultyChannelTest, RealMappingIsExactTop53BitsInZeroOne) {
    PortableRng a(99), b(99);
    for (int i = 0; i < 10000; ++i) {
        const double x = a.next_real();
        const uint64_t u = b.next_u53();
        EXPECT_GE(x, 0.0);
        EXPECT_LT(x, 1.0);
        EXPECT_EQ(static_cast<double>(u) / 9007199254740992.0, x);
    }
}

TEST(FaultyChannelTest, LemireIsInRangeAndRoughlyUniform) {
    PortableRng r(5);
    int hist[10] = {};
    for (int i = 0; i < 100000; ++i) {
        const uint32_t v = r.next_below(10);
        ASSERT_LT(v, 10u);
        ++hist[v];
    }
    for (int h : hist) {
        EXPECT_GT(h, 9000);
        EXPECT_LT(h, 11000);
    }
    EXPECT_EQ(0u, r.next_below(1));
}

// A fixed seed yields a fixed delivered sequence: hash of every delivered byte
// plus the stats, hard-coded.
TEST(FaultyChannelTest, FixedSeedYieldsGoldenFaultSequence) {
    FaultyChannel ch(all_faults(777));
    for (uint64_t i = 0; i < 200; ++i) {
        const auto p = test_packet(i);
        ch.send(p.data(), p.size());
    }
    ch.close();
    const Drained d = drain(ch);
    uint64_t h = 1469598103934665603ull;
    for (const auto& p : d.packets) {
        h = fnv1a(h, p.data(), p.size());
        const uint8_t sep = 0xA5;
        h = fnv1a(h, &sep, 1);
    }
    const FaultyChannel::Stats s = ch.stats();
    EXPECT_EQ(GOLDEN_SENT, s.sent);
    EXPECT_EQ(GOLDEN_DROPPED, s.dropped);
    EXPECT_EQ(GOLDEN_DUP, s.duplicated);
    EXPECT_EQ(GOLDEN_REORD, s.reordered);
    EXPECT_EQ(GOLDEN_TRUNC, s.truncated);
    EXPECT_EQ(GOLDEN_CORR, s.corrupted);
    EXPECT_EQ(static_cast<size_t>(GOLDEN_NDELIV), d.packets.size());
    EXPECT_EQ(GOLDEN_HASH, h);
}

TEST(FaultyChannelTest, SameSeedSameOutputDifferentSeedDifferentOutput) {
    const Drained a = run_faults(all_faults(42), 500);
    const Drained b = run_faults(all_faults(42), 500);
    const Drained c = run_faults(all_faults(43), 500);
    EXPECT_EQ(a.packets, b.packets);
    EXPECT_NE(a.packets, c.packets);
}

TEST(FaultyChannelTest, CleanChannelDeliversEverythingInOrderUnchanged) {
    FaultyChannel::Config cfg;
    cfg.seed = 1;
    const Drained d = run_faults(cfg, 300);
    ASSERT_EQ(300u, d.packets.size());
    for (uint64_t i = 0; i < 300; ++i) {
        EXPECT_EQ(test_packet(i), d.packets[i]);
    }
}

TEST(FaultyChannelTest, DropRateIsApproximatelyRequested) {
    FaultyChannel::Config cfg;
    cfg.seed = 2;
    cfg.drop_rate = 0.1;
    const Drained d = run_faults(cfg, 10000);
    EXPECT_GT(d.packets.size(), 8700u);
    EXPECT_LT(d.packets.size(), 9300u);
}

TEST(FaultyChannelTest, BurstDropRemovesConsecutivePackets) {
    FaultyChannel::Config cfg;
    cfg.seed = 3;
    cfg.drop_rate = 0.05;
    cfg.burst_drop_max = 3;
    const Drained d = run_faults(cfg, 5000);
    // Delivered sequences are increasing (no reorder); every gap in the
    // delivered sequence is a multiple of 3 packets (a whole burst, or
    // several adjacent bursts).
    uint64_t prev_end = 1;
    uint64_t max_gap_packets = 0;
    for (const auto& p : d.packets) {
        const MoldHeader h = decode_mold_header(p.data());
        ASSERT_GE(h.sequence, prev_end);
        const uint64_t gap_msgs = h.sequence - prev_end;
        EXPECT_EQ(0u, gap_msgs % 9) << "gap of " << gap_msgs << " messages is not a whole number of 3-packet bursts";
        max_gap_packets = std::max<uint64_t>(max_gap_packets, gap_msgs / 3);
        prev_end = h.sequence + h.count;
    }
    EXPECT_GE(max_gap_packets, 3u);
}

TEST(FaultyChannelTest, DuplicateRateDoublesPackets) {
    FaultyChannel::Config cfg;
    cfg.seed = 4;
    cfg.dup_rate = 0.5;
    const Drained d = run_faults(cfg, 1000);
    EXPECT_GT(d.packets.size(), 1400u);
    EXPECT_LT(d.packets.size(), 1600u);
    for (size_t i = 1; i < d.packets.size(); ++i) {
        // never decreasing: duplicates are adjacent identical copies
        EXPECT_GE(decode_mold_header(d.packets[i].data()).sequence, decode_mold_header(d.packets[i - 1].data()).sequence);
    }
}

TEST(FaultyChannelTest, ReorderMovesPacketsForwardByAtMostTheDelay) {
    FaultyChannel::Config cfg;
    cfg.seed = 5;
    cfg.reorder_rate = 0.3;
    cfg.max_reorder_delay = 4;
    const Drained d = run_faults(cfg, 2000);
    ASSERT_EQ(2000u, d.packets.size());
    bool saw_out_of_order = false;
    for (size_t pos = 0; pos < d.packets.size(); ++pos) {
        const uint64_t idx = (decode_mold_header(d.packets[pos].data()).sequence - 1) / 3; // original send index
        const int64_t shift = static_cast<int64_t>(pos) - static_cast<int64_t>(idx);
        // A packet moves FORWARD by at most the delay; it can be pushed back by
        // any number of later packets that overtake it.
        EXPECT_GE(shift, -4);
        saw_out_of_order |= shift != 0;
    }
    EXPECT_TRUE(saw_out_of_order);
}

TEST(FaultyChannelTest, TruncationShortensWithoutEmptying) {
    FaultyChannel::Config cfg;
    cfg.seed = 6;
    cfg.truncate_rate = 0.3;
    const Drained d = run_faults(cfg, 1000);
    const size_t full = test_packet(0).size();
    size_t shortened = 0;
    for (const auto& p : d.packets) {
        EXPECT_GE(p.size(), 1u);
        EXPECT_LE(p.size(), full);
        shortened += p.size() < full ? 1 : 0;
    }
    EXPECT_GT(shortened, 200u);
    EXPECT_LT(shortened, 400u);
}

TEST(FaultyChannelTest, CorruptionFlipsExactlyOneBitInsideALengthField) {
    FaultyChannel::Config cfg;
    cfg.seed = 7;
    cfg.corrupt_len_rate = 0.5;
    const Drained d = run_faults(cfg, 1000);
    size_t changed = 0;
    // Length fields of test_packet: offsets 20, 20+41, 20+82 (2 bytes each).
    const size_t field_off[3] = {20, 61, 102};
    for (size_t i = 0; i < d.packets.size(); ++i) {
        const auto orig = test_packet(i); // no reorder/drop configured: same order
        ASSERT_EQ(orig.size(), d.packets[i].size());
        int diff_bits = 0;
        size_t diff_at = 0;
        for (size_t b = 0; b < orig.size(); ++b) {
            const uint8_t x = orig[b] ^ d.packets[i][b];
            for (int k = 0; k < 8; ++k) {
                if (x & (1u << k)) {
                    ++diff_bits;
                    diff_at = b;
                }
            }
        }
        if (diff_bits > 0) {
            ++changed;
            EXPECT_EQ(1, diff_bits);
            bool in_field = false;
            for (size_t off : field_off) in_field |= (diff_at == off || diff_at == off + 1);
            EXPECT_TRUE(in_field) << "flipped byte " << diff_at;
        }
    }
    EXPECT_GT(changed, 400u);
    EXPECT_LT(changed, 600u);
}

TEST(FaultyChannelTest, CorruptionLeavesPacketsWithoutFramesAlone) {
    FaultyChannel::Config cfg;
    cfg.seed = 8;
    cfg.corrupt_len_rate = 1.0;
    FaultyChannel ch(cfg);
    const auto hb = make_control_packet("S", 5, kHeartbeatCount);
    ch.send(hb.data(), hb.size());
    ch.close();
    const Drained d = drain(ch);
    ASSERT_EQ(1u, d.packets.size());
    EXPECT_EQ(hb, d.packets[0]);
}

TEST(FaultyChannelTest, CloseDrainsThenReturnsMinusOneAndRejectsSends) {
    FaultyChannel ch(FaultyChannel::Config{});
    const auto p = test_packet(0);
    ASSERT_GT(ch.send(p.data(), p.size()), 0);
    ch.close();
    EXPECT_EQ(-1, ch.send(p.data(), p.size()));
    uint8_t buf[kMaxPacketSize];
    EXPECT_EQ(static_cast<int>(p.size()), ch.recv(buf, sizeof(buf), 10));
    EXPECT_EQ(-1, ch.recv(buf, sizeof(buf), 10));
    EXPECT_EQ(-1, ch.recv(buf, sizeof(buf), 10));
}

TEST(FaultyChannelTest, RecvTimesOutWithZeroWhenIdle) {
    FaultyChannel ch(FaultyChannel::Config{});
    uint8_t buf[kMaxPacketSize];
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(0, ch.recv(buf, sizeof(buf), 30));
    EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(25));
}

TEST(FaultyChannelTest, CloseWakesABlockedReceiver) {
    FaultyChannel ch(FaultyChannel::Config{});
    int rc = 12345;
    std::thread t([&] {
        uint8_t buf[kMaxPacketSize];
        rc = ch.recv(buf, sizeof(buf), 20000); // would block 20 s without close()
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto t0 = std::chrono::steady_clock::now();
    ch.close();
    t.join();
    EXPECT_EQ(-1, rc);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));
}

TEST(FaultyChannelTest, CloseWakesABlockedBoundedSender) {
    FaultyChannel::Config cfg;
    cfg.capacity = 2;
    FaultyChannel ch(cfg);
    const auto p = test_packet(0);
    ASSERT_GT(ch.send(p.data(), p.size()), 0);
    ASSERT_GT(ch.send(p.data(), p.size()), 0);
    int rc = 12345;
    std::thread t([&] { rc = ch.send(p.data(), p.size()); }); // queue full: blocks
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ch.close();
    t.join();
    EXPECT_EQ(-1, rc);
}

TEST(FaultyChannelTest, InjectJumpsTheQueueKeepsOrderAndSurvivesClose) {
    FaultyChannel ch(FaultyChannel::Config{});
    for (uint64_t i = 0; i < 3; ++i) {
        const auto p = test_packet(i);
        ch.send(p.data(), p.size());
    }
    const auto i0 = test_packet(100);
    const auto i1 = test_packet(101);
    ch.inject(i0.data(), i0.size());
    ch.inject(i1.data(), i1.size());
    ch.close();
    const auto i2 = test_packet(102); // injected after close: still delivered
    ch.inject(i2.data(), i2.size());
    const Drained d = drain(ch);
    ASSERT_EQ(6u, d.packets.size());
    EXPECT_EQ(i0, d.packets[0]);
    EXPECT_EQ(i1, d.packets[1]);
    EXPECT_EQ(i2, d.packets[2]);
    EXPECT_EQ(test_packet(0), d.packets[3]);
}

TEST(FaultyChannelTest, RejectsEmptyAndOversizeDatagrams) {
    FaultyChannel ch(FaultyChannel::Config{});
    uint8_t buf[kMaxPacketSize + 1] = {};
    EXPECT_EQ(-1, ch.send(buf, 0));
    EXPECT_EQ(-1, ch.send(buf, kMaxPacketSize + 1));
    EXPECT_EQ(-1, ch.inject(buf, kMaxPacketSize + 1));
    EXPECT_EQ(static_cast<int>(kMaxPacketSize), ch.send(buf, kMaxPacketSize));
}

// One sender thread, one receiver thread, an injector thread and a bounded
// queue. Everything delivered must be intact and (with no reorder) in order. Run
// under TSan: this is the mutex/condvar check for the in-memory channel.
TEST(FaultyChannelTest, ConcurrentSendRecvInjectIsRaceFreeAndLossless) {
    constexpr uint64_t kN = 20000;
    FaultyChannel::Config cfg;
    cfg.capacity = 64;
    FaultyChannel ch(cfg);
    Watchdog dog(std::chrono::seconds(kSanitized ? 120 : 30));
    dog.add_closer([&] { ch.close(); });

    std::thread sender([&] {
        for (uint64_t i = 0; i < kN; ++i) {
            const auto p = test_packet(i);
            if (ch.send(p.data(), p.size()) < 0) return;
        }
        ch.close();
    });
    std::atomic<uint64_t> injected{0};
    std::thread injector([&] {
        for (uint64_t i = 0; i < 500; ++i) {
            const auto p = test_packet(1000000 + i);
            ch.inject(p.data(), p.size());
            ++injected;
            std::this_thread::yield();
        }
    });
    uint64_t next_expected = 0;
    uint64_t got_injected = 0;
    bool bad = false;
    uint8_t buf[kMaxPacketSize];
    for (;;) {
        const int n = ch.recv(buf, sizeof(buf), 50);
        if (n < 0) break;
        if (n == 0) continue;
        const MoldHeader h = decode_mold_header(buf);
        const uint64_t idx = (h.sequence - 1) / 3;
        if (idx >= 1000000) {
            ++got_injected;
        } else {
            bad |= idx != next_expected;
            ++next_expected;
        }
    }
    sender.join();
    injector.join();
    EXPECT_FALSE(dog.fired());
    EXPECT_FALSE(bad);
    EXPECT_EQ(kN, next_expected);
    // The injector may finish after the channel drained; whatever was accepted
    // before the drain must have arrived, nothing more.
    EXPECT_LE(got_injected, injected.load());
}

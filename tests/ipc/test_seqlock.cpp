// Stage 9: Seqlock<T> in isolation (no shared memory, no processes).
#include "ipc/seqlock.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace mde::ipc;

namespace {

// 192-byte self-checking payload: every word is a function of `id`, so any
// mix of two different writes is detectable by the reader.
struct Payload {
    uint64_t id;
    uint64_t w[23];
};
static_assert(sizeof(Payload) == 192);

Payload make_payload(uint64_t id) {
    Payload p{};
    p.id = id;
    for (size_t i = 0; i < 23; ++i) {
        p.w[i] = id * 0x9E3779B97F4A7C15ull + (i + 1) * 0xC2B2AE3D27D4EB4Full;
    }
    return p;
}

bool payload_consistent(const Payload& p) {
    const Payload e = make_payload(p.id);
    return std::memcmp(&e, &p, sizeof(p)) == 0;
}

struct Small {
    uint64_t a;
};

} // namespace

TEST(SeqlockTest, StaticProperties) {
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    EXPECT_EQ(Seqlock<Small>::kWords, 1u);
    EXPECT_EQ(Seqlock<Payload>::kWords, 24u);
    EXPECT_EQ(alignof(Seqlock<Payload>), 64u);
    // Report which build this is, so a log reader knows whether the run
    // exercised the fence path or the TSan-only seq_cst fallback.
    RecordProperty("seqlock_seq_cst_fallback", kSeqlockSeqCstFallback ? "1" : "0");
    std::printf("[ info ] MDE_SEQLOCK_SEQ_CST fallback active: %s\n", kSeqlockSeqCstFallback ? "yes" : "no (fence path)");
}

TEST(SeqlockTest, StoreLoadRoundTripAndSequenceParity) {
    Seqlock<Payload> sl;
    ReadStats st;
    Payload out{};
    EXPECT_EQ(sl.sequence(), 0u);
    for (uint64_t i = 1; i <= 10; ++i) {
        sl.store(make_payload(i));
        EXPECT_EQ(sl.sequence() % 2, 0u) << "idle sequence is even";
        EXPECT_EQ(sl.sequence(), static_cast<uint32_t>(2 * i));
        ASSERT_EQ(sl.load(out, st), ReadStatus::Ok);
        EXPECT_EQ(out.id, i);
        EXPECT_TRUE(payload_consistent(out));
    }
    EXPECT_EQ(st.reads_ok, 10u);
    EXPECT_EQ(st.torn_retries + st.odd_retries + st.retry_exhausted + st.writer_dead, 0u);
}

TEST(SeqlockTest, HeartbeatAdvancesWithEachStore) {
    Seqlock<Small> sl;
    sl.store(Small{1});
    const int64_t h1 = sl.heartbeat_ns();
    EXPECT_GT(h1, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    sl.store(Small{2});
    EXPECT_GT(sl.heartbeat_ns(), h1);
    EXPECT_LE(sl.heartbeat_ns(), steady_now_ns());
}

TEST(SeqlockTest, WorksAcrossUint32SequenceWrap) {
    Seqlock<Small> sl;
    sl.set_sequence_for_test(0xFFFFFFFCu);
    ReadStats st;
    Small out{};
    for (uint64_t i = 1; i <= 6; ++i) { // crosses 0xFFFFFFFE -> 0x00000000
        sl.store(Small{i});
        ASSERT_EQ(sl.load(out, st), ReadStatus::Ok);
        EXPECT_EQ(out.a, i);
        EXPECT_EQ(sl.sequence() % 2, 0u);
    }
    EXPECT_EQ(sl.sequence(), 8u) << "0xFFFFFFFC + 12 wraps to 8";
}

TEST(SeqlockTest, AbandonedStoreIsRetryThenWriterDead) {
    Seqlock<Payload> sl;
    sl.store(make_payload(1));
    sl.begin_store_and_abandon_for_test(make_payload(2));
    EXPECT_EQ(sl.sequence() % 2, 1u);

    ReadStats st;
    Payload out = make_payload(99);
    // Generous timeout: odd sequence but heartbeat is fresh -> plain Retry.
    EXPECT_EQ(sl.load(out, st, 8, std::chrono::milliseconds(60000)), ReadStatus::Retry);
    EXPECT_EQ(out.id, 99u) << "a failed read must not write the caller's buffer";
    EXPECT_EQ(st.retry_exhausted, 1u);
    EXPECT_EQ(st.odd_retries, 9u) << "max_retries + 1 attempts, each saw an odd sequence";
    EXPECT_EQ(st.writer_dead, 0u);

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(sl.load(out, st, 8, std::chrono::milliseconds(10)), ReadStatus::WriterDead);
    EXPECT_EQ(st.writer_dead, 1u);
    EXPECT_EQ(out.id, 99u);
}

TEST(SeqlockTest, ReadIsBoundedWithoutAWriter) {
    // max_retries = 0 means exactly one attempt; nothing here can loop forever.
    Seqlock<Small> sl;
    sl.begin_store_and_abandon_for_test(Small{1});
    ReadStats st;
    Small out{};
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_NE(sl.load(out, st, 0, std::chrono::milliseconds(60000)), ReadStatus::Ok);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(1));
}

TEST(SeqlockTest, ReaderCountersAreReaderLocal) {
    Seqlock<Small> sl;
    sl.store(Small{7});
    ReadStats a;
    ReadStats b;
    Small out{};
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(sl.load(out, a), ReadStatus::Ok);
    }
    ASSERT_EQ(sl.load(out, b), ReadStatus::Ok);
    EXPECT_EQ(a.reads_ok, 5u);
    EXPECT_EQ(b.reads_ok, 1u);
}

// Multi-thread torn-read stress. A writer republishes self-checking payloads
// as fast as it can; readers check every successful read for internal
// consistency. Runs until the readers have collectively seen enough retries
// (proving the retry path is exercised) or a deadline passes.
TEST(SeqlockTest, ThreadStressNoTornPayloadEverEscapes) {
    constexpr int kReaders = 3;
    constexpr uint64_t kRetryTarget = 2000;
    Seqlock<Payload> sl;
    sl.store(make_payload(1));
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> bad{0};
    std::atomic<uint64_t> regress{0};
    std::vector<ReadStats> stats(kReaders);

    std::thread writer([&] {
        for (uint64_t i = 2; !stop.load(std::memory_order_relaxed); ++i) {
            sl.store(make_payload(i));
        }
    });
    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r] {
            Payload out{};
            uint64_t last = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            const auto min_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
            while (!stop.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
                if (sl.load(out, stats[r]) == ReadStatus::Ok) {
                    if (!payload_consistent(out)) {
                        bad.fetch_add(1);
                    }
                    if (out.id < last) {
                        regress.fetch_add(1);
                    }
                    last = out.id;
                }
                // Own counters only: ReadStats are reader-local, never shared.
                if (stats[r].torn_retries + stats[r].odd_retries >= kRetryTarget &&
                    std::chrono::steady_clock::now() >= min_end) {
                    break;
                }
            }
        });
    }
    for (auto& t : readers) {
        t.join();
    }
    stop.store(true);
    writer.join();

    uint64_t ok = 0;
    uint64_t torn = 0;
    uint64_t odd = 0;
    uint64_t exhausted = 0;
    for (const auto& s : stats) {
        ok += s.reads_ok;
        torn += s.torn_retries;
        odd += s.odd_retries;
        exhausted += s.retry_exhausted;
    }
    std::printf("[ info ] stress: reads_ok=%llu torn_retries=%llu odd_retries=%llu retry_exhausted=%llu\n",
                static_cast<unsigned long long>(ok), static_cast<unsigned long long>(torn),
                static_cast<unsigned long long>(odd), static_cast<unsigned long long>(exhausted));
    EXPECT_EQ(bad.load(), 0u) << "a torn payload escaped the seqlock";
    EXPECT_EQ(regress.load(), 0u);
    EXPECT_GT(ok, 0u);
    EXPECT_GT(torn + odd, 0u) << "no retry observed: the contention path was not exercised";
}

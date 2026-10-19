// Stage 10 end-to-end tests: MoldSender -> FaultyChannel -> MoldReceiver ->
// BookManager, compared with the direct parse_buffer baseline through the same
// compare_books() oracle Stages 6-9 use.
//
// Streams:
//  * compact(): every 'R' frame plus every frame of an allowlisted ticker taken
//    from the real 274 MB sample, in original order (~2.4 MB). It parses to
//    EXACTLY the same 55,748 retained messages as the full sample, so books and
//    message counts are the real ones, but a run takes milliseconds. Used by the
//    fault matrix and the property test.
//  * the raw full sample: matrix test 1 and a few property seeds, to also push
//    ~190k datagrams of mostly-filtered traffic through the receiver.
//
// Sequential runs (fill the unbounded channel on one thread, close, then drain)
// are fully deterministic. Threaded runs use a bounded queue.

#include "feed_test_helpers.h"

#include <gtest/gtest.h>

#include <iostream>
#include <map>
#include <set>

using namespace mde;
using namespace mde::feed;
using namespace mde::feed::testing;

namespace {

constexpr size_t kExpectedRetained = 55748; // retained message count of the real sample (Stage 4 load)

const std::vector<uint8_t>& compact() { return compact_sample(); }

#define REQUIRE_SAMPLE()                                                      \
    if (real_sample().empty()) GTEST_SKIP() << "real sample not present";

std::chrono::seconds timeout_for_sequential() { return std::chrono::seconds(kSanitized ? 300 : 60); }

RunResult run_compact(FaultyChannel::Config fault, RunOptions opt = {}) {
    opt.timeout = timeout_for_sequential();
    const auto& s = compact();
    return run_feed(s.data(), s.size(), fault, opt);
}

FaultyChannel::Config faults(uint64_t seed) {
    FaultyChannel::Config c;
    c.seed = seed;
    return c;
}

void expect_exact_match(const RunResult& r) {
    EXPECT_FALSE(r.watchdog_fired);
    ASSERT_FALSE(r.halted) << r.halt_what;
    EXPECT_EQ("", r.books_diff);
    EXPECT_EQ(r.baseline_messages, r.messages);
    EXPECT_EQ(kExpectedRetained, r.messages);
}

} // namespace

TEST(FeedIntegrationTest, CompactStreamParsesToTheSameRetainedMessagesAsTheSample) {
    REQUIRE_SAMPLE();
    size_t n_compact = 0, n_full = 0;
    parse_buffer(compact().data(), compact().size(), [&](const ItchMessage&) { ++n_compact; });
    try {
        parse_buffer(real_sample().data(), real_sample().size(), [&](const ItchMessage&) { ++n_full; });
    } catch (const BufferUnderrunError&) {
        // the sample ends mid-frame: expected
    }
    EXPECT_EQ(kExpectedRetained, n_full);
    EXPECT_EQ(n_full, n_compact);
    std::cout << "[compact] " << compact().size() << " bytes for " << n_compact << " retained messages\n";
}

// 1. Clean channel, the FULL real sample (all frames, retained or not):
// identical books and the full 55,748-message count.
TEST(FeedMatrixTest, T01_CleanFullSampleRoundTripsThreaded) {
    REQUIRE_SAMPLE();
    const auto& s = real_sample();
    RunOptions opt;
    opt.threaded = true;
    opt.timeout = std::chrono::seconds(kSanitized ? 600 : 120);
    const RunResult r = run_feed(s.data(), s.size(), faults(1), opt);
    expect_exact_match(r);
    EXPECT_EQ(0u, r.rx.retransmit_requests);
    EXPECT_EQ(0u, r.rx.parse_failures);
    EXPECT_EQ(0u, r.rx.duplicates_dropped);
    EXPECT_GE(r.rx.end_of_session_packets, 1u);
    std::cout << "[T01] " << r.packets_sent << " datagrams, " << r.receiver_seconds << " s\n";
}

TEST(FeedMatrixTest, T01b_CleanCompactStreamFeedsTheSpscPipeline) {
    REQUIRE_SAMPLE();
    RunOptions opt;
    opt.use_spsc = true;
    opt.threaded = true;
    expect_exact_match(run_compact(faults(1), opt));
}

TEST(FeedMatrixTest, T02_RandomLoss5PercentIsRecovered) {
    REQUIRE_SAMPLE();
    auto f = faults(2);
    f.drop_rate = 0.05;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.dropped, 20u);
    EXPECT_GT(r.rx.retransmit_requests, 0u);
}

TEST(FeedMatrixTest, T03_BurstLossOfThreeIsRecovered) {
    REQUIRE_SAMPLE();
    auto f = faults(3);
    f.drop_rate = 0.02;
    f.burst_drop_max = 3;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.dropped, 20u);
    EXPECT_GT(r.rx.retransmit_requests, 0u);
}

TEST(FeedMatrixTest, T04_HeavyLoss20PercentIsRecovered) {
    REQUIRE_SAMPLE();
    auto f = faults(4);
    f.drop_rate = 0.20;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.dropped, 100u);
    EXPECT_GT(r.rx.retransmit_requests, 50u);
}

TEST(FeedMatrixTest, T05_ReorderWithinTheWindowIsReassembled) {
    REQUIRE_SAMPLE();
    auto f = faults(5);
    f.reorder_rate = 0.10;
    f.max_reorder_delay = 4;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.reordered, 50u);
    EXPECT_GT(r.rx.buffered, 0u);
}

// 6. Reordering further than the window can hold, no retransmit: explicit HALT.
TEST(FeedMatrixTest, T06_ReorderBeyondTheWindowHaltsExplicitly) {
    REQUIRE_SAMPLE();
    auto f = faults(6);
    f.reorder_rate = 0.05;
    f.max_reorder_delay = 400; // > 256 buffered datagrams and > 2048 message sequences
    RunOptions opt;
    opt.retransmit = false;
    const RunResult r = run_compact(f, opt);
    EXPECT_FALSE(r.watchdog_fired);
    ASSERT_TRUE(r.halted) << "books_diff=" << r.books_diff;
    EXPECT_TRUE(r.reason == GapReason::OutOfWindow || r.reason == GapReason::BufferFull) << r.halt_what;
}

TEST(FeedMatrixTest, T07_Duplicates10PercentAreDroppedSilently) {
    REQUIRE_SAMPLE();
    auto f = faults(7);
    f.dup_rate = 0.10;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.duplicated, 50u);
    EXPECT_EQ(r.channel.duplicated, r.rx.duplicates_dropped);
    EXPECT_EQ(0u, r.rx.retransmit_requests);
}

TEST(FeedMatrixTest, T08_CombinedLossDuplicateReorder) {
    REQUIRE_SAMPLE();
    auto f = faults(8);
    f.drop_rate = 0.05;
    f.dup_rate = 0.05;
    f.reorder_rate = 0.05;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.dropped, 20u);
    EXPECT_GT(r.channel.duplicated, 20u);
    EXPECT_GT(r.channel.reordered, 20u);
}

TEST(FeedMatrixTest, T09_TruncatedDatagramsAreDroppedAndRecovered) {
    REQUIRE_SAMPLE();
    auto f = faults(9);
    f.truncate_rate = 0.05;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.truncated, 20u);
    EXPECT_GT(r.rx.parse_failures + r.rx.short_dropped, 0u);
    EXPECT_GT(r.rx.retransmit_requests, 0u);
}

TEST(FeedMatrixTest, T10_CorruptMessageLengthIsDetectedAndRecovered) {
    REQUIRE_SAMPLE();
    auto f = faults(10);
    f.corrupt_len_rate = 0.05;
    const RunResult r = run_compact(f);
    expect_exact_match(r);
    EXPECT_GT(r.channel.corrupted, 20u);
    EXPECT_GT(r.rx.parse_failures, 0u);
    EXPECT_GT(r.rx.retransmit_requests, 0u);
}

TEST(FeedMatrixTest, T11_HeartbeatOnlyStreamNeverAdvancesTheSequence) {
    FaultyChannel ch(faults(11));
    char session[kSessionSize];
    make_session(session, "HBONLY");
    PacketRing ring(4);
    MoldSender::Config sc;
    std::memcpy(sc.session, session, kSessionSize);
    MoldSender sender(ch, ring, sc);
    for (int i = 0; i < 7; ++i) sender.send_heartbeat();
    sender.send_end_of_session();
    ch.close();
    MoldReceiverStats st;
    size_t calls = 0;
    const auto src = make_mold_source(ch, nullptr, {}, &st);
    src([&](const ItchMessage&) { ++calls; });
    EXPECT_EQ(0u, calls);
    EXPECT_EQ(7u, st.heartbeats);
    EXPECT_GE(st.end_of_session_packets, 1u);
    EXPECT_EQ(0u, st.messages_delivered);
}

TEST(FeedMatrixTest, T12_EndOfSessionTerminatesTheReceiverCleanly) {
    REQUIRE_SAMPLE();
    const RunResult r = run_compact(faults(12));
    expect_exact_match(r);
    EXPECT_GE(r.rx.end_of_session_packets, 1u);
    EXPECT_EQ(0u, r.rx.idle_ticks); // returned on end-of-session, not on a timeout
}

TEST(FeedMatrixTest, T13_NoRetransmitServerGapHaltsExplicitly) {
    REQUIRE_SAMPLE();
    auto f = faults(13);
    f.drop_rate = 0.02;
    RunOptions opt;
    opt.retransmit = false;
    const RunResult r = run_compact(f, opt);
    EXPECT_FALSE(r.watchdog_fired);
    ASSERT_TRUE(r.halted);
    EXPECT_TRUE(r.reason == GapReason::OutOfWindow || r.reason == GapReason::GapTimeoutNoRetransmit ||
                r.reason == GapReason::BufferFull || r.reason == GapReason::EndOfSessionWithGap)
        << r.halt_what;
    EXPECT_EQ(0u, r.rx.retransmit_requests);
}

// 14. The retransmit path itself loses datagrams: the receiver either recovers
// everything or halts with RetransmitTimeout; a response that is always lost
// must halt.
TEST(FeedMatrixTest, T14_LossyRetransmitPathRecoversOrHaltsNeverCorrupts) {
    REQUIRE_SAMPLE();
    size_t recovered = 0, halted = 0;
    for (uint64_t seed = 140; seed < 150; ++seed) {
        auto f = faults(seed);
        f.drop_rate = 0.01;
        RunOptions opt;
        opt.retransmit_drop = 0.08;
        opt.retransmit_seed = seed;
        opt.receiver.gap_timeout_ticks = 64;
        opt.receiver.max_buffered_datagrams = 4096; // let the timeout, not the window, decide
        opt.receiver.max_reorder_messages = 1u << 30;
        const RunResult r = run_compact(f, opt);
        EXPECT_FALSE(r.watchdog_fired);
        if (r.halted) {
            ++halted;
            EXPECT_EQ(GapReason::RetransmitTimeout, r.reason) << r.halt_what;
        } else {
            ++recovered;
            EXPECT_EQ("", r.books_diff);
            EXPECT_EQ(kExpectedRetained, r.messages);
        }
    }
    std::cout << "[T14] lossy retransmit: recovered=" << recovered << " halted=" << halted << "\n";
    EXPECT_EQ(10u, recovered + halted);
}

TEST(FeedMatrixTest, T14b_RetransmitResponsesAlwaysLostHaltsOnTimeout) {
    REQUIRE_SAMPLE();
    auto f = faults(141);
    f.drop_rate = 0.02;
    RunOptions opt;
    opt.retransmit_drop = 1.0;
    opt.receiver.gap_timeout_ticks = 64;
    opt.receiver.max_buffered_datagrams = 4096;
    opt.receiver.max_reorder_messages = 1u << 30; // make the timeout, not the window, the trigger
    const RunResult r = run_compact(f, opt);
    ASSERT_TRUE(r.halted);
    EXPECT_EQ(GapReason::RetransmitTimeout, r.reason) << r.halt_what;
    EXPECT_GE(r.rx.retransmit_requests, 1u);
}

TEST(FeedMatrixTest, T14c_RingEvictionBeforeRetransmitHaltsExplicitly) {
    REQUIRE_SAMPLE();
    auto f = faults(142);
    f.drop_rate = 0.02;
    RunOptions opt;
    opt.ring_capacity = 8; // sender keeps only the last 8 datagrams; the receiver starts after the whole stream was sent
    const RunResult r = run_compact(f, opt);
    ASSERT_TRUE(r.halted);
    EXPECT_EQ(GapReason::RetransmitRefused, r.reason) << r.halt_what;
    EXPECT_GT(r.ring_evicted, 0u);
}

// 15. Session change mid-stream: state reset, the second session is received fresh.
TEST(FeedMatrixTest, T15_SessionChangeResetsAndDeliversTheSecondSessionFresh) {
    REQUIRE_SAMPLE();
    const auto& s = compact();
    const size_t half = frame_prefix(s, s.size() / 2);

    FaultyChannel ch(faults(15));
    PacketRing ring_a(4096), ring_b(4096);
    MoldSender::Config ca, cb;
    make_session(ca.session, "SESSION_A");
    make_session(cb.session, "SESSION_B");
    MoldSender a(ch, ring_a, ca);
    MoldSender b(ch, ring_b, cb);
    a.send_all(s.data(), half);                 // session A: first half, no end-of-session
    b.send_all(s.data() + half, s.size() - half); // session B restarts at sequence 1 with the second half
    b.send_end_of_session();
    ch.close();

    MoldReceiverStats st;
    const MessageSource src = make_mold_source(ch, nullptr, {}, &st);
    const PipelineResult got = run_single_threaded(src);

    // Baseline: two independent parse calls (a fresh allowlist each), as the
    // receiver does on a session change.
    const MessageSource baseline_src = [&](const ItchMessageCallback& cbk) {
        parse_buffer(s.data(), half, cbk);
        parse_buffer(s.data() + half, s.size() - half, cbk);
    };
    const PipelineResult baseline = run_single_threaded(baseline_src);
    EXPECT_EQ(1u, st.session_changes);
    EXPECT_EQ("", compare_books(baseline.books, got.books));
    EXPECT_EQ(baseline.stats.messages, got.stats.messages);
    EXPECT_GT(got.stats.messages, 0u);
}

TEST(FeedMatrixTest, OracleDetectsASingleDroppedMessage) {
    REQUIRE_SAMPLE();
    const auto& s = compact();
    const PipelineResult baseline = run_single_threaded(buffer_source(s.data(), s.size()));
    // Same stream, but one Add Order silently skipped (the failure a buggy
    // "skip the gap" receiver would produce).
    bool skipped = false;
    size_t seen_adds = 0;
    const MessageSource lossy = [&](const ItchMessageCallback& cb) {
        parse_buffer(s.data(), s.size(), [&](const ItchMessage& m) {
            if (std::holds_alternative<AddOrderMessage>(m) && ++seen_adds == 500 && !skipped) {
                skipped = true;
                return;
            }
            cb(m);
        });
    };
    const PipelineResult got = run_single_threaded(lossy);
    ASSERT_TRUE(skipped);
    EXPECT_NE("", compare_books(baseline.books, got.books)) << "the oracle must notice a missing Add Order";
}

TEST(FeedMatrixTest, ConsumerFailureDoesNotHangTheMoldSource) {
    REQUIRE_SAMPLE();
    const auto& s = compact();
    FaultyChannel::Config fc;
    fc.capacity = 64;
    FaultyChannel ch(fc);
    PacketRing ring(256);
    MoldSender::Config sc;
    make_session(sc.session, "ABORT");
    MoldSender sender(ch, ring, sc);
    Watchdog dog(std::chrono::seconds(kSanitized ? 120 : 30));
    dog.add_closer([&] { ch.close(); });
    std::thread t([&] {
        sender.send_all(s.data(), s.size());
        sender.send_end_of_session();
        ch.close();
    });
    const MessageSource src = make_mold_source(ch, nullptr);
    const std::function<void(uint64_t)> hook = [](uint64_t consumed) {
        if (consumed == 1000) throw std::runtime_error("consumer failed");
    };
    EXPECT_THROW((run_spsc_pipeline<8, BookManager>(src, nullptr, &hook)), std::runtime_error);
    ch.close();
    t.join();
    EXPECT_FALSE(dog.fired());
}

// 16. Seeded property test. For every seed (with a RANDOMIZED fault config, not
// just a random seed): either the run completes and the books equal the direct
// baseline, or the receiver throws GapError. Never wrong books.
TEST(FeedPropertyTest, T16_EverySeedMatchesTheBaselineOrHaltsWithGapError) {
    REQUIRE_SAMPLE();
    const uint64_t seeds = kSanitized ? 120 : 300;
    std::map<std::string, int> halts;
    int matched = 0, matched_with_recovery = 0, wrong = 0;
    for (uint64_t seed = 1; seed <= seeds; ++seed) {
        PortableRng g(seed * 0x9E3779B97F4A7C15ull + 12345);
        FaultyChannel::Config f;
        f.seed = seed;
        f.drop_rate = g.next_real() * 0.25;
        f.burst_drop_max = 1 + g.next_below(3);
        f.dup_rate = g.next_real() * 0.15;
        f.reorder_rate = g.next_real() * 0.10;
        f.max_reorder_delay = 1 + g.next_below(g.next_below(4) == 0 ? 400 : 8);
        f.truncate_rate = g.next_real() * 0.10;
        f.corrupt_len_rate = g.next_real() * 0.05;
        RunOptions opt;
        const uint32_t pack = g.next_below(4);
        if (pack == 1) opt.sender.max_messages_per_packet = 1;
        if (pack == 2) opt.sender.max_messages_per_packet = 7;
        if (pack == 3) opt.sender.max_payload_bytes = 300;
        const uint32_t rt = g.next_below(4);
        if (rt == 0) opt.retransmit = false;
        if (rt == 1) {
            opt.retransmit_drop = g.next_real() * 0.5;
            opt.retransmit_seed = seed;
        }
        opt.receiver.gap_timeout_ticks = g.next_below(2) ? 64 : 2048;
        opt.receiver.max_buffered_datagrams = g.next_below(2) ? 8 : 256;
        opt.receiver.max_reorder_messages = g.next_below(2) ? 256 : 2048;

        const RunResult r = run_compact(f, opt);
        ASSERT_FALSE(r.watchdog_fired) << "seed " << seed;
        if (r.halted) {
            ++halts[to_string(r.reason)];
        } else if (r.books_diff.empty()) {
            ++matched;
            matched_with_recovery += r.rx.retransmit_requests > 0 ? 1 : 0;
        } else {
            ++wrong;
            ADD_FAILURE() << "SILENT CORRUPTION at seed " << seed << ": " << r.books_diff;
        }
    }
    std::cout << "[T16] seeds=" << seeds << " matched=" << matched << " (with retransmit recovery: "
              << matched_with_recovery << ") wrong=" << wrong;
    for (const auto& [k, v] : halts) std::cout << " halt[" << k << "]=" << v;
    std::cout << "\n";
    EXPECT_EQ(0, wrong);
    EXPECT_GT(matched, static_cast<int>(seeds / 4));
    EXPECT_GT(matched_with_recovery, 10);
    EXPECT_GT(halts.size(), 0u) << "randomized configs never produced a halt: the property would be vacuous";
}

TEST(FeedPropertyTest, T16b_FullSampleSeedsMatchOrHalt) {
    REQUIRE_SAMPLE();
    const auto& s = real_sample();
    const uint64_t seeds = kSanitized ? 1 : 3;
    for (uint64_t seed = 1000; seed < 1000 + seeds; ++seed) {
        FaultyChannel::Config f;
        f.seed = seed;
        f.drop_rate = 0.04;
        f.dup_rate = 0.03;
        f.reorder_rate = 0.03;
        f.truncate_rate = 0.01;
        f.corrupt_len_rate = 0.01;
        RunOptions opt;
        opt.threaded = true;
        opt.timeout = std::chrono::seconds(kSanitized ? 900 : 180);
        const RunResult r = run_feed(s.data(), s.size(), f, opt);
        ASSERT_FALSE(r.watchdog_fired) << "seed " << seed;
        if (r.halted) {
            std::cout << "[T16b] seed " << seed << " halted: " << r.halt_what << "\n";
        } else {
            EXPECT_EQ("", r.books_diff) << "seed " << seed;
            EXPECT_EQ(kExpectedRetained, r.messages);
            std::cout << "[T16b] seed " << seed << " matched; requests=" << r.rx.retransmit_requests
                      << " datagrams=" << r.packets_sent << "\n";
        }
    }
}

// Receiver state machine tests with hand-crafted datagrams (no channel threads,
// no wall clock: the logical clock is advanced with on_tick()). Messages are 'R'
// Stock Directory frames whose stock_locate equals their sequence number, so the
// delivered order is directly checkable.

#include "feed_test_helpers.h"

#ifdef MDE_ALLOC_COUNTER_ENABLED
#include "alloc_counter.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <numeric>
#include <vector>

using namespace mde;
using namespace mde::feed;
using namespace mde::feed::testing;

namespace {

constexpr const char* kSess = "SESS000001";

struct Rx {
    NullTransport transport;
    RecordingClient client;
    Collector out;
    ItchMessageCallback cb;
    std::unique_ptr<MoldReceiver> rx;

    explicit Rx(bool with_client = false, MoldReceiverConfig cfg = {}) {
        cb = out.callback();
        rx = std::make_unique<MoldReceiver>(transport, with_client ? static_cast<RetransmitClient*>(&client) : nullptr, cfg);
    }
    MoldReceiver::Status feed(const std::vector<uint8_t>& pkt) { return rx->on_datagram(pkt.data(), pkt.size(), cb); }
    void tick(int n = 1) {
        for (int i = 0; i < n; ++i) rx->on_tick();
    }
    std::vector<uint16_t> expected_range(uint16_t first, uint16_t last) const {
        std::vector<uint16_t> v(last - first + 1);
        std::iota(v.begin(), v.end(), first);
        return v;
    }
};

// Overwrites the 2-byte length of the i-th frame (all R frames: 41 bytes each).
void corrupt_length(std::vector<uint8_t>& pkt, size_t frame_index, uint16_t new_len) {
    const size_t off = kMoldHeaderSize + frame_index * 41;
    pkt[off] = static_cast<uint8_t>(new_len >> 8);
    pkt[off + 1] = static_cast<uint8_t>(new_len);
}

GapReason halt_reason(Rx& r, const std::vector<uint8_t>& pkt) {
    try {
        r.feed(pkt);
    } catch (const GapError& e) {
        return e.reason();
    }
    ADD_FAILURE() << "expected GapError";
    return GapReason::ParseFailure;
}

} // namespace

TEST(MoldReceiverTest, ShortDatagramsAreDroppedBeforeAnyHeaderRead) {
    Rx r;
    for (size_t n : {size_t{0}, size_t{1}, size_t{10}, size_t{19}}) {
        std::vector<uint8_t> tiny(n, 0xAA);
        // Exact-size allocation: ASan flags any read past `n` bytes.
        EXPECT_EQ(MoldReceiver::Status::Continue, r.rx->on_datagram(tiny.data(), tiny.size(), r.cb));
    }
    EXPECT_EQ(4u, r.rx->stats().short_dropped);
    EXPECT_TRUE(r.out.locates.empty());
    EXPECT_EQ(1u, r.rx->expected_next_sequence());
}

TEST(MoldReceiverTest, InOrderPacketsAreDeliveredInOrder) {
    Rx r;
    r.feed(r_packet(kSess, 1, 3));
    r.feed(r_packet(kSess, 4, 2));
    r.feed(r_packet(kSess, 6, 4));
    EXPECT_EQ(r.expected_range(1, 9), r.out.locates);
    EXPECT_EQ(10u, r.rx->expected_next_sequence());
    EXPECT_EQ(0u, r.rx->buffered_datagrams());
    EXPECT_EQ(9u, r.rx->stats().messages_delivered);
}

TEST(MoldReceiverTest, DuplicatePacketsAreDroppedSilently) {
    Rx r;
    r.feed(r_packet(kSess, 1, 3));
    r.feed(r_packet(kSess, 1, 3));
    r.feed(r_packet(kSess, 2, 2)); // wholly inside the delivered range
    r.feed(r_packet(kSess, 4, 2));
    r.feed(r_packet(kSess, 4, 2));
    EXPECT_EQ(r.expected_range(1, 5), r.out.locates);
    EXPECT_EQ(3u, r.rx->stats().duplicates_dropped);
}

// Partial overlap: deliver 1..5 then a packet covering 3..7: only 6, 7.
TEST(MoldReceiverTest, PartialDuplicateDeliversOnlyTheNewTail) {
    Rx r;
    r.feed(r_packet(kSess, 1, 5));
    r.feed(r_packet(kSess, 3, 5)); // messages 3..7
    EXPECT_EQ(r.expected_range(1, 7), r.out.locates);
    EXPECT_EQ(8u, r.rx->expected_next_sequence());
    EXPECT_EQ(1u, r.rx->stats().partial_overlaps);
}

TEST(MoldReceiverTest, PartialDuplicateOffByOneBoundaries) {
    // packet overlapping by exactly one message at the front
    {
        Rx r;
        r.feed(r_packet(kSess, 1, 3));
        r.feed(r_packet(kSess, 3, 3)); // 3,4,5: only 4,5 are new
        EXPECT_EQ(r.expected_range(1, 5), r.out.locates);
    }
    // packet that starts exactly at expected: not a duplicate at all
    {
        Rx r;
        r.feed(r_packet(kSess, 1, 3));
        r.feed(r_packet(kSess, 4, 1));
        EXPECT_EQ(r.expected_range(1, 4), r.out.locates);
        EXPECT_EQ(0u, r.rx->stats().partial_overlaps);
    }
    // packet ending exactly at expected-1: pure duplicate
    {
        Rx r;
        r.feed(r_packet(kSess, 1, 3));
        r.feed(r_packet(kSess, 2, 2)); // 2,3
        EXPECT_EQ(r.expected_range(1, 3), r.out.locates);
        EXPECT_EQ(1u, r.rx->stats().duplicates_dropped);
    }
}

// A corrupted length inside the region that would be
// skipped must not be trusted. Nothing from the bad packet is delivered; the
// good retransmit is.
TEST(MoldReceiverTest, CorruptedLengthInsideTheSkippedRegionIsNotTrusted) {
    Rx r(/*with_client=*/true);
    r.feed(r_packet(kSess, 1, 5));
    auto bad = r_packet(kSess, 3, 5); // messages 3..7; 3,4,5 would be skipped
    corrupt_length(bad, 1, 0x7FFF);    // frame for message 4 now claims 32767 bytes
    r.feed(bad);
    EXPECT_EQ(r.expected_range(1, 5), r.out.locates); // 6 and 7 were NOT delivered
    EXPECT_EQ(5u, r.out.locates.size());
    EXPECT_EQ(1u, r.rx->stats().parse_failures);
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(6u, r.client.calls[0].first); // request starts at the first undelivered message

    EXPECT_NO_THROW(r.feed(r_packet(kSess, 3, 5))); // the good copy completes it
    EXPECT_EQ(r.expected_range(1, 7), r.out.locates);
}

TEST(MoldReceiverTest, OutOfOrderPacketIsBufferedAndDrainedWhenTheGapFills) {
    Rx r;
    r.feed(r_packet(kSess, 1, 2));
    r.feed(r_packet(kSess, 5, 2)); // 3,4 missing
    r.feed(r_packet(kSess, 7, 2));
    EXPECT_EQ(2u, r.out.locates.size());
    EXPECT_EQ(2u, r.rx->buffered_datagrams());
    r.feed(r_packet(kSess, 3, 2));
    EXPECT_EQ(r.expected_range(1, 8), r.out.locates);
    EXPECT_EQ(0u, r.rx->buffered_datagrams());
    EXPECT_EQ(9u, r.rx->expected_next_sequence());
}

TEST(MoldReceiverTest, ReorderBufferStaysSortedForAnyArrivalOrder) {
    // Packets of 2 messages each, 10 packets (1..20); arrival order permuted.
    std::vector<int> order = {3, 1, 7, 5, 9, 2, 8, 4, 6};
    Rx r;
    r.feed(r_packet(kSess, 1, 2)); // packet 0
    for (int p : order) {
        r.feed(r_packet(kSess, 1 + 2 * p, 2));
    }
    EXPECT_EQ(r.expected_range(1, 20), r.out.locates);
    EXPECT_EQ(0u, r.rx->buffered_datagrams());
}

TEST(MoldReceiverTest, DuplicateOfABufferedDatagramIsDroppedByFirstSeqEquality) {
    Rx r;
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 5, 2));
    r.feed(r_packet(kSess, 5, 2));
    EXPECT_EQ(1u, r.rx->buffered_datagrams());
    EXPECT_EQ(1u, r.rx->stats().duplicates_dropped);
}

TEST(MoldReceiverTest, OverlappingBufferedDatagramsDrainWithPartialSkip) {
    Rx r;
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 4, 3)); // 4,5,6
    r.feed(r_packet(kSess, 6, 3)); // 6,7,8 overlaps the previous at 6
    r.feed(r_packet(kSess, 2, 2)); // 2,3 fills the hole
    EXPECT_EQ(r.expected_range(1, 8), r.out.locates);
    EXPECT_EQ(0u, r.rx->buffered_datagrams());
}

// ---- HALT triggers (every one must throw, never skip) ----------------------

TEST(MoldReceiverTest, HaltsWhenADatagramIsBeyondTheMessageWindow) {
    MoldReceiverConfig cfg;
    cfg.max_reorder_messages = 100;
    Rx r(false, cfg);
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 102, 1)); // 102 - 2 = 100: at the limit, buffered
    EXPECT_EQ(1u, r.rx->buffered_datagrams());
    EXPECT_EQ(GapReason::OutOfWindow, halt_reason(r, r_packet(kSess, 103, 1))); // 101 ahead
}

TEST(MoldReceiverTest, HaltsWhenTheReorderBufferHasNoFreeSlot) {
    MoldReceiverConfig cfg;
    cfg.max_buffered_datagrams = 3;
    Rx r(false, cfg);
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 3, 1));
    r.feed(r_packet(kSess, 5, 1));
    r.feed(r_packet(kSess, 7, 1));
    EXPECT_EQ(GapReason::BufferFull, halt_reason(r, r_packet(kSess, 9, 1)));
}

TEST(MoldReceiverTest, HaltsOnGapTimeoutWithoutARetransmitClient) {
    MoldReceiverConfig cfg;
    cfg.gap_timeout_ticks = 10;
    Rx r(false, cfg);
    r.feed(r_packet(kSess, 1, 1));
    r.tick(50); // no gap: ticks are free
    r.feed(r_packet(kSess, 3, 1));
    EXPECT_NO_THROW(r.tick(10));
    try {
        r.tick(1);
        FAIL() << "expected GapError";
    } catch (const GapError& e) {
        EXPECT_EQ(GapReason::GapTimeoutNoRetransmit, e.reason());
        EXPECT_EQ(2u, e.first_missing());
        EXPECT_EQ(3u, e.end_missing());
    }
}

TEST(MoldReceiverTest, HaltsWhenARequestedRetransmitNeverArrives) {
    MoldReceiverConfig cfg;
    cfg.gap_timeout_ticks = 10;
    Rx r(true, cfg);
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 4, 1));
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(2u, r.client.calls[0].first);
    EXPECT_EQ(2u, r.client.calls[0].count);
    r.tick(10);
    try {
        r.tick(1);
        FAIL() << "expected GapError";
    } catch (const GapError& e) {
        EXPECT_EQ(GapReason::RetransmitTimeout, e.reason());
    }
}

TEST(MoldReceiverTest, HaltsWhenTheRetransmitClientRefuses) {
    Rx r(true);
    r.client.accept = false; // e.g. the range was evicted from the sender ring
    r.feed(r_packet(kSess, 1, 1));
    EXPECT_EQ(GapReason::RetransmitRefused, halt_reason(r, r_packet(kSess, 4, 1)));
}

TEST(MoldReceiverTest, ProgressResetsTheStallClock) {
    MoldReceiverConfig cfg;
    cfg.gap_timeout_ticks = 10;
    Rx r(true, cfg);
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 5, 1)); // gap 2..4
    r.tick(8);
    r.feed(r_packet(kSess, 2, 1)); // partial progress
    r.tick(8);                     // would exceed 10 if the clock had not reset
    r.feed(r_packet(kSess, 3, 2)); // closes the gap
    EXPECT_EQ(r.expected_range(1, 5), r.out.locates);
    r.tick(100);
}

TEST(MoldReceiverTest, OnlyOneRetransmitRequestIsInFlight) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 4, 1));
    r.feed(r_packet(kSess, 7, 1));
    r.feed(r_packet(kSess, 10, 1));
    r.feed(r_packet(kSess, 13, 1));
    EXPECT_EQ(1u, r.client.calls.size()); // no storm
    EXPECT_TRUE(r.rx->retransmit_pending());
    // The response (2,3) arrives; that completes the first request; the next hole
    // (5,6) is requested next.
    r.feed(r_packet(kSess, 2, 2));
    EXPECT_EQ(2u, r.client.calls.size());
    EXPECT_EQ(5u, r.client.calls[1].first);
    EXPECT_EQ(2u, r.client.calls[1].count);
}

// MoldUDP64 v1.00 (Request Packet): a re-request server answers with one
// downstream packet holding only the requested messages that fit, and the client
// must request the rest itself.
TEST(MoldReceiverTest, PartialRetransmitResponseIsFollowedByARequestForTheRest) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 10, 1)); // gap 2..9
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(2u, r.client.calls[0].first);
    EXPECT_EQ(8u, r.client.calls[0].count);
    r.feed(r_packet(kSess, 2, 3)); // the response only covers 2..4
    ASSERT_EQ(2u, r.client.calls.size());
    EXPECT_EQ(5u, r.client.calls[1].first);
    EXPECT_EQ(5u, r.client.calls[1].count);
    EXPECT_TRUE(r.rx->retransmit_pending());
    r.feed(r_packet(kSess, 5, 5)); // 5..9 closes the gap and 10 drains
    EXPECT_EQ(r.expected_range(1, 10), r.out.locates);
    EXPECT_FALSE(r.rx->retransmit_pending());
    EXPECT_EQ(2u, r.client.calls.size());
}

// ---- heartbeat / end of session ----------------------------------------------

TEST(MoldReceiverTest, HeartbeatsDoNotAdvanceTheSequence) {
    Rx r;
    for (int i = 0; i < 5; ++i) r.feed(make_control_packet(kSess, 1, kHeartbeatCount));
    EXPECT_EQ(1u, r.rx->expected_next_sequence());
    r.feed(r_packet(kSess, 1, 2));
    r.feed(make_control_packet(kSess, 3, kHeartbeatCount));
    EXPECT_EQ(3u, r.rx->expected_next_sequence());
    EXPECT_EQ(6u, r.rx->stats().heartbeats);
    EXPECT_EQ(2u, r.out.locates.size());
}

TEST(MoldReceiverTest, HeartbeatAdvertisingLaterSequenceRevealsTailLoss) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 2));
    r.feed(make_control_packet(kSess, 6, kHeartbeatCount)); // sender is at 6: 3..5 lost
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(3u, r.client.calls[0].first);
    EXPECT_EQ(3u, r.client.calls[0].count);
    r.feed(r_packet(kSess, 3, 3));
    EXPECT_EQ(r.expected_range(1, 5), r.out.locates);
}

TEST(MoldReceiverTest, EndOfSessionEndsCleanlyWhenEverythingWasDelivered) {
    Rx r;
    r.feed(r_packet(kSess, 1, 3));
    EXPECT_EQ(MoldReceiver::Status::Done, r.feed(make_control_packet(kSess, 4, kEndOfSessionCount)));
}

TEST(MoldReceiverTest, EndOfSessionWithABufferedGapHaltsWithoutAClient) {
    Rx r;
    r.feed(r_packet(kSess, 1, 1));
    r.feed(r_packet(kSess, 4, 1)); // 2,3 missing, 4 buffered
    EXPECT_EQ(GapReason::EndOfSessionWithGap, halt_reason(r, make_control_packet(kSess, 5, kEndOfSessionCount)));
}

TEST(MoldReceiverTest, EndOfSessionAdvertisingUndeliveredTailHaltsWithoutAClient) {
    Rx r;
    r.feed(r_packet(kSess, 1, 1));
    EXPECT_EQ(GapReason::EndOfSessionWithGap, halt_reason(r, make_control_packet(kSess, 6, kEndOfSessionCount)));
}

TEST(MoldReceiverTest, EndOfSessionWithTailGapRecoversThroughRetransmit) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 2));
    EXPECT_EQ(MoldReceiver::Status::Continue, r.feed(make_control_packet(kSess, 6, kEndOfSessionCount)));
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(MoldReceiver::Status::Done, r.feed(r_packet(kSess, 3, 3)));
    EXPECT_EQ(r.expected_range(1, 5), r.out.locates);
}

TEST(MoldReceiverTest, EndOfSessionBehindTheDeliveredSequenceIsIgnored) {
    Rx r;
    r.feed(r_packet(kSess, 1, 5));
    EXPECT_EQ(MoldReceiver::Status::Continue, r.feed(make_control_packet(kSess, 2, kEndOfSessionCount)));
    EXPECT_EQ(1u, r.rx->stats().bad_end_of_session);
}

// ---- session change -----------------------------------------------------------

// A datagram from any other session halts. The receiver cannot reset the
// consumer's books, and the MoldUDP64 v1.00 receiver example aborts on a session
// mismatch. (A reset would let one stray datagram send the sequence back to 1,
// and the real session's next datagram would then re-request and re-deliver
// everything already delivered.)
TEST(MoldReceiverTest, DatagramFromAnotherSessionHalts) {
    Rx r(true);
    r.feed(r_packet("SESSION_A", 1, 3));
    r.feed(r_packet("SESSION_A", 6, 2)); // buffered (4,5 missing)
    try {
        r.feed(r_packet("SESSION_B", 1, 2));
        FAIL() << "expected GapError";
    } catch (const GapError& e) {
        EXPECT_EQ(GapReason::SessionChanged, e.reason());
        EXPECT_EQ(4u, e.first_missing());
    }
    EXPECT_EQ(std::vector<uint16_t>({1, 2, 3}), r.out.locates); // nothing from session B
    EXPECT_EQ(0, std::memcmp(r.rx->session(), "SESSION_A ", kSessionSize));
}

TEST(MoldReceiverTest, ControlPacketFromAnotherSessionHalts) {
    for (uint16_t count : {kHeartbeatCount, kEndOfSessionCount}) {
        Rx r;
        r.feed(r_packet("SESSION_A", 1, 2));
        EXPECT_EQ(GapReason::SessionChanged, halt_reason(r, make_control_packet("SESSION_B", 3, count)));
    }
}

// ---- framing validation / parse failure cap -------------------------------------

TEST(MoldReceiverTest, TruncatedPayloadIsDroppedAndRequestedOnce) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 2));
    auto pkt = r_packet(kSess, 3, 3);
    pkt.resize(pkt.size() - 7); // cuts the last frame
    r.feed(pkt);
    EXPECT_EQ(2u, r.out.locates.size());
    EXPECT_EQ(1u, r.rx->stats().parse_failures);
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(3u, r.client.calls[0].first);
    EXPECT_EQ(3u, r.client.calls[0].count);
    r.feed(r_packet(kSess, 3, 3)); // the retransmit
    EXPECT_EQ(r.expected_range(1, 5), r.out.locates);
}

TEST(MoldReceiverTest, SecondParseFailureForTheSameRangeHaltsAfterARetransmit) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 2));
    auto bad = r_packet(kSess, 3, 3);
    corrupt_length(bad, 2, 9999);
    r.feed(bad); // first failure: dropped, one request
    EXPECT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(GapReason::ParseFailureRepeated, halt_reason(r, bad)); // retransmit was bad too
    EXPECT_EQ(1u, r.client.calls.size()); // no second request, no infinite loop
}

TEST(MoldReceiverTest, DuplicateCopyOfAFailedDatagramIsNotARepeatFailure) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 2));
    auto bad = r_packet(kSess, 3, 3);
    corrupt_length(bad, 0, 9999);
    r.feed(bad);
    // Same bad bytes again with a request already in flight: the first failure's
    // request was sent, so this IS a failed retransmit...
    EXPECT_THROW(r.feed(bad), GapError);
    // ...but without a client no request was sent, so a repeat is just dropped.
    Rx r2(false);
    r2.feed(r_packet(kSess, 1, 2));
    r2.feed(bad);
    EXPECT_NO_THROW(r2.feed(bad));
}

// A bad datagram behind a gap: the first request starts before it, and the
// one-packet response to that request cannot carry it, so another corrupt copy
// is not yet a failed retransmit. It becomes one only after a request that
// starts inside the bad datagram.
TEST(MoldReceiverTest, BadDatagramBehindAGapCountsAsRepeatedOnlyAfterItWasRequested) {
    Rx r(true);
    r.feed(r_packet(kSess, 1, 1));
    auto bad = r_packet(kSess, 4, 2);
    corrupt_length(bad, 0, 7);
    r.feed(bad); // request [2, 6) starts before the bad datagram
    ASSERT_EQ(1u, r.client.calls.size());
    EXPECT_EQ(2u, r.client.calls[0].first);
    EXPECT_EQ(4u, r.client.calls[0].count);
    EXPECT_NO_THROW(r.feed(bad));  // adjacent corrupt duplicate
    r.feed(r_packet(kSess, 2, 2)); // the response covers 2..3 only
    ASSERT_EQ(2u, r.client.calls.size());
    EXPECT_EQ(4u, r.client.calls[1].first); // the bad datagram, still known after progress
    EXPECT_EQ(1u, r.client.calls[1].count); // only its sequence is trusted, not its count
    EXPECT_EQ(GapReason::ParseFailureRepeated, halt_reason(r, bad));
    EXPECT_EQ(r.expected_range(1, 3), r.out.locates);
}

TEST(MoldReceiverTest, FramesWhoseLengthDoesNotMatchTheirTypeAreRejected) {
    Rx r;
    auto pkt = r_packet(kSess, 1, 2);
    corrupt_length(pkt, 0, 40); // 'R' must be 39
    r.feed(pkt);
    EXPECT_TRUE(r.out.locates.empty());
    EXPECT_EQ(1u, r.rx->stats().parse_failures);
}

TEST(MoldReceiverTest, CountMismatchAndTrailingBytesAreRejected) {
    Rx r;
    auto pkt = r_packet(kSess, 1, 2);
    pkt[19] = 3; // header claims 3 messages, payload holds 2
    r.feed(pkt);
    auto pkt2 = r_packet(kSess, 1, 2);
    pkt2[19] = 1; // header claims 1, payload holds 2 (trailing bytes)
    r.feed(pkt2);
    EXPECT_TRUE(r.out.locates.empty());
    EXPECT_EQ(2u, r.rx->stats().parse_failures);
}

// MoldUDP64 v1.00 (Message Block): Message Data "can be zero length". Such a
// block delivers nothing but still takes a sequence number, also when it is
// skipped as part of a partial overlap.
TEST(MoldReceiverTest, ZeroLengthMessageBlockTakesASequenceNumber) {
    Rx r;
    const std::vector<uint8_t> empty_block = {0x00, 0x00};
    r.feed(make_data_packet(kSess, 1, {frame_R(1), empty_block, frame_R(3)}));
    EXPECT_EQ(std::vector<uint16_t>({1, 3}), r.out.locates);
    EXPECT_EQ(4u, r.rx->expected_next_sequence());
    r.feed(make_data_packet(kSess, 2, {empty_block, frame_R(3), frame_R(4)})); // overlap: 2,3 skipped
    EXPECT_EQ(std::vector<uint16_t>({1, 3, 4}), r.out.locates);
    EXPECT_EQ(5u, r.rx->expected_next_sequence());
    EXPECT_EQ(0u, r.rx->stats().parse_failures);
}

TEST(MoldReceiverTest, SequenceZeroAndOverflowAreMalformed) {
    Rx r;
    r.feed(r_packet(kSess, 0, 1));
    auto pkt = r_packet(kSess, 1, 2);
    char s[kSessionSize];
    make_session(s, kSess);
    encode_mold_header(pkt.data(), s, 0xFFFFFFFFFFFFFFFFull, 2);
    r.feed(pkt);
    EXPECT_EQ(2u, r.rx->stats().malformed_dropped);
    EXPECT_TRUE(r.out.locates.empty());
}

// ---- persistent allowlist (MessageParser) -----------------------------------------

TEST(MoldReceiverTest, TickerAllowlistPersistsAcrossDatagrams) {
    Rx r;
    r.feed(make_data_packet(kSess, 1, {frame_R(5, "AAPL"), frame_R(6, "ZZZZ")}));
    r.feed(make_data_packet(kSess, 3, {frame_A(5, 1, 'B', 10, "AAPL", 100), frame_A(6, 2, 'B', 10, "ZZZZ", 100)}));
    // R, R always emitted; the Add for the allowlisted locate is, the other is not.
    ASSERT_EQ(3u, r.out.locates.size());
    EXPECT_EQ(0xFFFF, r.out.locates[2]); // an AddOrder (non-R)
}

// ---- run() loop: closed transport, idle timeout --------------------------------------

namespace {
struct ScriptedTransport : DatagramTransport {
    std::vector<std::vector<uint8_t>> script;
    size_t i = 0;
    int after = 0; // returned once the script is exhausted
    int send(const uint8_t*, size_t n) override { return static_cast<int>(n); }
    int recv(uint8_t* d, size_t max, int) override {
        if (i >= script.size()) return after;
        const auto& p = script[i++];
        std::memcpy(d, p.data(), std::min(max, p.size()));
        return static_cast<int>(p.size());
    }
};
} // namespace

TEST(MoldReceiverTest, RunReturnsAtEndOfSession) {
    ScriptedTransport t;
    t.script = {r_packet(kSess, 1, 3), make_control_packet(kSess, 1, kHeartbeatCount) , r_packet(kSess, 4, 1),
                make_control_packet(kSess, 5, kEndOfSessionCount)};
    Collector out;
    MoldReceiver rx(t, nullptr);
    rx.run(out.callback());
    EXPECT_EQ(4u, out.locates.size());
}

TEST(MoldReceiverTest, ClosedTransportWithoutEndOfSessionIsAnExplicitError) {
    ScriptedTransport t;
    t.script = {r_packet(kSess, 1, 3)};
    t.after = -1;
    Collector out;
    MoldReceiver rx(t, nullptr);
    try {
        rx.run(out.callback());
        FAIL() << "expected GapError";
    } catch (const GapError& e) {
        EXPECT_EQ(GapReason::TransportClosed, e.reason());
        EXPECT_EQ(4u, e.first_missing());
    }
}

TEST(MoldReceiverTest, IdleTimeoutHaltsAfterNConsecutiveRecvTimeouts) {
    ScriptedTransport t;
    t.script = {r_packet(kSess, 1, 1)};
    t.after = 0;
    MoldReceiverConfig cfg;
    cfg.idle_timeout_ticks = 5;
    Collector out;
    MoldReceiver rx(t, nullptr, cfg);
    try {
        rx.run(out.callback());
        FAIL() << "expected GapError";
    } catch (const GapError& e) {
        EXPECT_EQ(GapReason::IdleTimeout, e.reason());
    }
    EXPECT_EQ(6u, rx.stats().idle_ticks);
}

TEST(MoldReceiverTest, MakeMoldSourceReportsStatsAlsoWhenItThrows) {
    ScriptedTransport t;
    t.script = {r_packet(kSess, 1, 2)};
    t.after = -1;
    MoldReceiverStats st;
    const auto src = make_mold_source(t, nullptr, {}, &st);
    Collector out;
    EXPECT_THROW(src(out.callback()), GapError);
    EXPECT_EQ(1u, st.datagrams);
    EXPECT_EQ(2u, st.messages_delivered);
}

TEST(MoldReceiverTest, ConstructorRejectsBadBufferSizes) {
    NullTransport t;
    MoldReceiverConfig cfg;
    cfg.max_buffered_datagrams = 0;
    EXPECT_THROW(MoldReceiver(t, nullptr, cfg), std::invalid_argument);
    cfg.max_buffered_datagrams = 70000;
    EXPECT_THROW(MoldReceiver(t, nullptr, cfg), std::invalid_argument);
}

// ---- structural no-allocation guarantee (all builds) -----------------------------------

TEST(MoldReceiverTest, ReorderStorageIsPreallocatedAndNeverMoves) {
    MoldReceiverConfig cfg;
    cfg.max_buffered_datagrams = 16;
    Rx r(false, cfg);
    const void* before = r.rx->slot_storage();
    r.feed(r_packet(kSess, 1, 1));
    for (uint64_t s = 3; s < 3 + 2 * 16; s += 2) r.feed(r_packet(kSess, s, 1)); // fill all 16 slots
    EXPECT_EQ(16u, r.rx->buffered_datagrams());
    EXPECT_EQ(before, r.rx->slot_storage());
    EXPECT_EQ(16u, r.rx->stats().buffered_peak);
    r.feed(r_packet(kSess, 2, 1)); // drains one packet; slots are reused
    EXPECT_EQ(15u, r.rx->buffered_datagrams());
}

#ifdef MDE_ALLOC_COUNTER_ENABLED
// Zero operator-new calls on the receive -> decode path after warmup. Only the
// parser's allowlist insert (Stock Directory warmup) may allocate, and that is
// finished long before the measured window. The window is measured on this
// thread with the thread_local counter via the message callback; the channel's
// own deque lives outside the receiver, and (pre-filled, popped) it frees but
// never allocates here.
TEST(MoldReceiverAllocTest, SteadyStateReceiveDecodePathAllocatesNothing) {
    if (real_sample().empty()) GTEST_SKIP() << "real sample not present";
    const auto& buf = compact_sample(); // all 55,748 retained messages, ~2.4 MB
    const size_t n = buf.size();

    FaultyChannel::Config fc;
    FaultyChannel ch(fc);
    PacketRing ring(8);
    MoldSender::Config sc;
    make_session(sc.session, "ALLOC");
    MoldSender sender(ch, ring, sc);
    sender.send_all(buf.data(), n);
    sender.send_end_of_session();
    ch.close();

    size_t total = 0;
    parse_buffer(buf.data(), n, [&](const ItchMessage&) { ++total; });
    ASSERT_GT(total, 20000u) << "prefix too small for a meaningful steady-state window";
    const size_t warm = 15000; // past all 8,906 Stock Directory messages

    {   // the counter must be live on this thread, or "0" proves nothing
        const uint64_t c0 = alloc_counter::thread_count();
        char* probe = new char[64 + total % 7];
        volatile char* sink = probe; // a use the optimizer cannot elide the allocation around
        sink[0] = 1;
        EXPECT_GT(alloc_counter::thread_count(), c0);
        delete[] probe;
    }
    uint64_t at_warm = 0;
    size_t seen = 0;
    MoldReceiver rx(ch, nullptr);
    rx.run([&](const ItchMessage&) {
        if (++seen == warm) at_warm = alloc_counter::thread_count();
    });
    const uint64_t at_end = alloc_counter::thread_count();
    EXPECT_EQ(total, seen);
    EXPECT_EQ(0u, at_end - at_warm) << "operator new calls in the steady-state window";
}
#endif

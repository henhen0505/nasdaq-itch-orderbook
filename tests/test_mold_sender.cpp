#include "feed_test_helpers.h"

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

using namespace mde;
using namespace mde::feed;
using namespace mde::feed::testing;

namespace {

struct Sink : DatagramTransport {
    std::vector<std::vector<uint8_t>> sent;
    int fail_after = -1; // sends allowed before returning -1 (-1 = never fail)
    int send(const uint8_t* d, size_t n) override {
        if (fail_after >= 0 && static_cast<int>(sent.size()) >= fail_after) return -1;
        sent.emplace_back(d, d + n);
        return static_cast<int>(n);
    }
    int recv(uint8_t*, size_t, int) override { return -1; }
};

MoldSender::Config cfg_with(const char* name, uint32_t max_msgs, uint32_t max_payload) {
    MoldSender::Config c;
    make_session(c.session, name);
    c.max_messages_per_packet = max_msgs;
    c.max_payload_bytes = max_payload;
    return c;
}

// Verifies the packet stream is well formed and carries exactly `stream`'s
// frames verbatim, in order, with consecutive sequence numbers.
void expect_stream_reassembles(const std::vector<std::vector<uint8_t>>& sent, const std::vector<uint8_t>& stream,
                               uint32_t max_msgs, uint32_t max_payload, uint64_t* out_msgs = nullptr) {
    std::vector<uint8_t> rebuilt;
    uint64_t expected_seq = 1;
    for (const auto& p : sent) {
        const MoldHeader h = decode_mold_header(p.data());
        if (h.count == kEndOfSessionCount || h.count == kHeartbeatCount) continue;
        EXPECT_EQ(expected_seq, h.sequence);
        EXPECT_GE(h.count, 1u);
        EXPECT_LE(h.count, max_msgs);
        EXPECT_LE(p.size() - kMoldHeaderSize, max_payload);
        EXPECT_LE(p.size(), kMaxPacketSize);
        size_t pos = kMoldHeaderSize;
        for (uint16_t i = 0; i < h.count; ++i) {
            ASSERT_LE(pos + 2, p.size());
            const size_t flen = decode_be_u16(p.data() + pos);
            ASSERT_LE(pos + 2 + flen, p.size());
            rebuilt.insert(rebuilt.end(), p.begin() + pos, p.begin() + pos + 2 + flen);
            pos += 2 + flen;
        }
        EXPECT_EQ(p.size(), pos);
        expected_seq += h.count;
    }
    EXPECT_EQ(stream, rebuilt);
    if (out_msgs) *out_msgs = expected_seq - 1;
}

} // namespace

TEST(MoldSenderTest, PacketizesByPayloadLimitAndCountLimit) {
    std::vector<std::vector<uint8_t>> frames;
    for (uint16_t i = 1; i <= 100; ++i) frames.push_back(frame_R(i)); // 41 bytes each
    const auto stream = concat(frames);

    for (uint32_t max_msgs : {1u, 3u, 7u, 1000u}) {
        for (uint32_t max_payload : {41u, 100u, 500u, 1452u}) {
            Sink sink;
            PacketRing ring(256);
            MoldSender s(sink, ring, cfg_with("T", max_msgs, max_payload));
            EXPECT_EQ(stream.size(), s.send_all(stream.data(), stream.size()));
            uint64_t msgs = 0;
            expect_stream_reassembles(sink.sent, stream, max_msgs, max_payload, &msgs);
            EXPECT_EQ(100u, msgs);
            EXPECT_EQ(100u, s.messages_sent());
            EXPECT_EQ(sink.sent.size(), s.packets_sent());
            EXPECT_EQ(101u, s.next_sequence());
        }
    }
}

TEST(MoldSenderTest, NoPacketExceedsTheLimitEvenForNearLimitFrames) {
    // Frames that nearly fill a packet by themselves, mixed with tiny ones.
    std::vector<uint8_t> stream;
    auto add = [&](size_t body) {
        stream.push_back(static_cast<uint8_t>(body >> 8));
        stream.push_back(static_cast<uint8_t>(body));
        stream.insert(stream.end(), body, 'x');
    };
    add(1450); // block = 1452 == max_payload_bytes exactly
    add(5);
    add(1449);
    add(5);
    add(5);
    add(1450);
    Sink sink;
    PacketRing ring(16);
    MoldSender s(sink, ring, cfg_with("T", 100, 1452));
    EXPECT_EQ(stream.size(), s.send_all(stream.data(), stream.size()));
    expect_stream_reassembles(sink.sent, stream, 100, 1452);
    for (const auto& p : sink.sent) {
        EXPECT_LE(p.size(), 20u + 1452u);
    }
    EXPECT_EQ(6u, s.messages_sent());
}

TEST(MoldSenderTest, FrameThatCannotFitThrows) {
    std::vector<uint8_t> stream = {0x05, 0xAC}; // length 1452 -> block 1454 > 1452
    stream.insert(stream.end(), 1452, 'x');
    Sink sink;
    PacketRing ring(4);
    MoldSender s(sink, ring, cfg_with("T", 10, 1452));
    EXPECT_THROW(s.send_all(stream.data(), stream.size()), std::length_error);
}

TEST(MoldSenderTest, ConstructorValidatesConfig) {
    Sink sink;
    PacketRing ring(4);
    EXPECT_THROW(MoldSender(sink, ring, cfg_with("T", 10, 0)), std::invalid_argument);
    EXPECT_THROW(MoldSender(sink, ring, cfg_with("T", 10, 1481)), std::invalid_argument); // 20 + 1481 > 1500
    EXPECT_THROW(MoldSender(sink, ring, cfg_with("T", 0, 1000)), std::invalid_argument);
}

TEST(MoldSenderTest, TrailingPartialFrameIsNotSent) {
    auto stream = concat({frame_R(1), frame_R(2)});
    const size_t whole = stream.size();
    stream.insert(stream.end(), {0x00, 0x27, 'R', 0x00}); // frame claims 39 bytes, 2 present
    Sink sink;
    PacketRing ring(4);
    MoldSender s(sink, ring, cfg_with("T", 100, 1452));
    EXPECT_EQ(whole, s.send_all(stream.data(), stream.size()));
    EXPECT_EQ(2u, s.messages_sent());
}

TEST(MoldSenderTest, ControlPacketsCarryTheNextSequence) {
    const auto stream = concat({frame_R(1), frame_R(2), frame_R(3)});
    Sink sink;
    PacketRing ring(4);
    MoldSender::Config c = cfg_with("CTRL", 100, 1452);
    c.end_of_session_repeats = 2;
    MoldSender s(sink, ring, c);
    s.send_heartbeat(); // before any data: next sequence is 1
    s.send_all(stream.data(), stream.size());
    s.send_heartbeat();
    s.send_end_of_session();
    ASSERT_EQ(5u, sink.sent.size()); // hb, data, hb, eos, eos
    const MoldHeader hb0 = decode_mold_header(sink.sent[0].data());
    EXPECT_EQ(kHeartbeatCount, hb0.count);
    EXPECT_EQ(1u, hb0.sequence);
    EXPECT_EQ(kMoldHeaderSize, sink.sent[0].size());
    const MoldHeader hb1 = decode_mold_header(sink.sent[2].data());
    EXPECT_EQ(kHeartbeatCount, hb1.count);
    EXPECT_EQ(4u, hb1.sequence);
    for (size_t i = 3; i < 5; ++i) {
        const MoldHeader e = decode_mold_header(sink.sent[i].data());
        EXPECT_EQ(kEndOfSessionCount, e.count);
        EXPECT_EQ(4u, e.sequence);
        EXPECT_EQ(0, std::memcmp(e.session, "CTRL      ", kSessionSize));
    }
}

TEST(MoldSenderTest, StoresEveryDataPacketInTheRingBeforeSending) {
    std::vector<std::vector<uint8_t>> frames;
    for (uint16_t i = 1; i <= 30; ++i) frames.push_back(frame_R(i));
    const auto stream = concat(frames);
    Sink sink;
    PacketRing ring(64);
    MoldSender s(sink, ring, cfg_with("T", 4, 1452));
    s.send_all(stream.data(), stream.size());
    uint8_t out[kMaxPacketSize];
    size_t len;
    for (uint64_t seq = 1; seq <= 30; ++seq) {
        ASSERT_TRUE(ring.fetch(seq, out, len)) << seq;
        const MoldHeader h = decode_mold_header(out);
        EXPECT_LE(h.sequence, seq);
        EXPECT_GT(h.sequence + h.count, seq);
    }
}

TEST(MoldSenderTest, TransportFailureStopsSending) {
    std::vector<std::vector<uint8_t>> frames;
    for (uint16_t i = 1; i <= 50; ++i) frames.push_back(frame_R(i));
    const auto stream = concat(frames);
    Sink sink;
    sink.fail_after = 3;
    PacketRing ring(64);
    MoldSender s(sink, ring, cfg_with("T", 2, 1452));
    s.send_all(stream.data(), stream.size());
    EXPECT_TRUE(s.send_failed());
    EXPECT_EQ(3u, sink.sent.size());
    EXPECT_LT(s.packets_sent(), 25u);
}

TEST(MoldSenderTest, RealSamplePrefixReassemblesByteForByte) {
    const auto& buf = real_sample();
    if (buf.empty()) GTEST_SKIP() << "real sample not present";
    const size_t n = frame_prefix(buf, 8u << 20);
    Sink sink;
    PacketRing ring(8);
    MoldSender s(sink, ring, cfg_with("REAL", 1000, 1452));
    EXPECT_EQ(n, s.send_all(buf.data(), n));
    const std::vector<uint8_t> stream(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
    expect_stream_reassembles(sink.sent, stream, 1000, 1452);
    EXPECT_GT(s.messages_sent(), 100000u);
}

// ---- InMemoryRetransmitServer ---------------------------------------------

// MoldUDP64 v1.00 (Request Packet): the response to a request is one downstream
// packet; the client asks again for whatever did not fit.
TEST(RetransmitServerTest, ServesOneStoredPacketPerRequest) {
    std::vector<std::vector<uint8_t>> frames;
    for (uint16_t i = 1; i <= 30; ++i) frames.push_back(frame_R(i));
    const auto stream = concat(frames);
    Sink first;
    PacketRing ring(64);
    MoldSender s(first, ring, cfg_with("RTX", 5, 1452)); // packets of 5: [1-5] [6-10] ...
    s.send_all(stream.data(), stream.size());

    Sink response;
    char session[kSessionSize];
    make_session(session, "RTX");
    InMemoryRetransmitServer server(ring, response, session);
    ASSERT_TRUE(server.request(session, 8, 10)); // 8..17 -> only the stored packet holding 8: [6-10]
    ASSERT_EQ(1u, response.sent.size());
    EXPECT_EQ(6u, decode_mold_header(response.sent[0].data()).sequence);
    EXPECT_EQ(first.sent[1], response.sent[0]);
    ASSERT_TRUE(server.request(session, 11, 7)); // the client asks for the rest: [11-15]
    ASSERT_EQ(2u, response.sent.size());
    EXPECT_EQ(11u, decode_mold_header(response.sent[1].data()).sequence);
    EXPECT_EQ(2u, server.packets_resent());
}

TEST(RetransmitServerTest, RefusesEvictedWrongSessionAndZeroCount) {
    std::vector<std::vector<uint8_t>> frames;
    for (uint16_t i = 1; i <= 30; ++i) frames.push_back(frame_R(i));
    const auto stream = concat(frames);
    Sink first;
    PacketRing ring(2); // keeps only the last two packets
    MoldSender s(first, ring, cfg_with("RTX", 5, 1452));
    s.send_all(stream.data(), stream.size());

    Sink response;
    char session[kSessionSize];
    make_session(session, "RTX");
    char other[kSessionSize];
    make_session(other, "OTHER");
    InMemoryRetransmitServer server(ring, response, session);
    EXPECT_FALSE(server.request(session, 1, 5));  // evicted
    EXPECT_FALSE(server.request(other, 26, 5));   // wrong session
    EXPECT_FALSE(server.request(session, 26, 0)); // zero count
    EXPECT_TRUE(response.sent.empty());
    EXPECT_TRUE(server.request(session, 26, 5));
    EXPECT_EQ(1u, response.sent.size());
    EXPECT_EQ(3u, server.refused());
    EXPECT_EQ(4u, server.requests());
}

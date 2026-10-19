// Real UDP over 127.0.0.1 (Winsock on Windows, POSIX sockets elsewhere). These
// tests tolerate packet loss by design: they never assert zero
// loss, sends are paced, SO_RCVBUF is enlarged, and every run has a hard
// timeout. The Mold test asserts the safety property only: the receiver either
// reproduces the baseline books exactly or halts with GapError.
//
// TSan note: sockets are syscalls TSan cannot model; this file proves the
// platform socket code works, not that the socket path is race-checked. The
// FaultyChannel path is the TSan target.

#include "feed/loopback_udp_socket.h"
#include "feed_test_helpers.h"

#include <gtest/gtest.h>

#include <thread>

using namespace mde;
using namespace mde::feed;
using namespace mde::feed::testing;

namespace {

// Wraps a socket so bursts are spread out: yields every packet, sleeps a little
// every 16. Keeps the receiver's socket buffer from overflowing.
class PacedTransport : public DatagramTransport {
public:
    explicit PacedTransport(DatagramTransport& inner) : inner_(inner) {}
    int send(const uint8_t* d, size_t n) override {
        if ((++count_ & 15u) == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        } else {
            std::this_thread::yield();
        }
        return inner_.send(d, n);
    }
    int recv(uint8_t* d, size_t n, int t) override { return inner_.recv(d, n, t); }

private:
    DatagramTransport& inner_;
    uint64_t count_ = 0;
};

} // namespace

TEST(LoopbackSocketTest, BindsToAnOsAssignedPort) {
    LoopbackUdpSocket a;
    LoopbackUdpSocket b;
    EXPECT_NE(0u, a.local_port());
    EXPECT_NE(0u, b.local_port());
    EXPECT_NE(a.local_port(), b.local_port());
}

TEST(LoopbackSocketTest, RecvTimesOutInsteadOfHanging) {
    LoopbackUdpSocket s;
    uint8_t buf[64];
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(0, s.recv(buf, sizeof(buf), 50));
    const auto dt = std::chrono::steady_clock::now() - t0;
    EXPECT_GE(dt, std::chrono::milliseconds(30));
    EXPECT_LT(dt, std::chrono::seconds(5));
    // timeout 0 polls
    EXPECT_EQ(0, s.recv(buf, sizeof(buf), 0));
}

TEST(LoopbackSocketTest, DatagramRoundTrip) {
    LoopbackUdpSocket sender;
    LoopbackUdpSocket receiver;
    sender.set_destination(receiver.local_port());
    const auto pkt = r_packet("UDPTEST", 1, 3);

    // A single datagram on loopback is delivered in practice; retry a few times
    // anyway rather than treat one lost datagram as a failure.
    std::vector<uint8_t> got;
    for (int attempt = 0; attempt < 5 && got.empty(); ++attempt) {
        ASSERT_EQ(static_cast<int>(pkt.size()), sender.send(pkt.data(), pkt.size()));
        uint8_t buf[kMaxPacketSize];
        const int n = receiver.recv(buf, sizeof(buf), 500);
        if (n > 0) got.assign(buf, buf + n);
    }
    ASSERT_FALSE(got.empty()) << "no datagram received over loopback after 5 attempts";
    EXPECT_EQ(pkt, got);
}

TEST(LoopbackSocketTest, MaxSizeDatagramAndLargerBuffersWork) {
    LoopbackUdpSocket sender;
    LoopbackUdpSocket receiver;
    sender.set_destination(receiver.local_port());
    std::vector<uint8_t> pkt(1472);
    for (size_t i = 0; i < pkt.size(); ++i) pkt[i] = static_cast<uint8_t>(i * 13);
    std::vector<uint8_t> got;
    for (int attempt = 0; attempt < 5 && got.empty(); ++attempt) {
        ASSERT_EQ(static_cast<int>(pkt.size()), sender.send(pkt.data(), pkt.size()));
        uint8_t buf[2048];
        const int n = receiver.recv(buf, sizeof(buf), 500);
        if (n > 0) got.assign(buf, buf + n);
    }
    EXPECT_EQ(pkt, got);
}

TEST(LoopbackSocketTest, MoldFeedOverRealUdpMatchesBaselineOrHaltsExplicitly) {
    const auto& buf = real_sample();
    if (buf.empty()) GTEST_SKIP() << "real sample not present";
    // ~3 MB frame-aligned prefix: ~2,000 datagrams, paced.
    const size_t n = frame_prefix(buf, 3u << 20);

    LoopbackUdpSocket tx;      // sender's socket; also carries retransmit responses
    LoopbackUdpSocket rx_sock; // receiver's socket
    tx.set_destination(rx_sock.local_port());

    PacketRing ring(8192);
    PacedTransport paced(tx);
    MoldSender::Config sc;
    make_session(sc.session, "UDPLIVE");
    MoldSender sender(paced, ring, sc);
    InMemoryRetransmitServer server(ring, tx, sc.session); // responses ride the same socket

    MoldReceiverConfig rc;
    rc.recv_timeout_ms = 50;
    rc.idle_timeout_ticks = 40; // 2 s of silence ends the run
    rc.gap_timeout_ticks = 5000;

    Watchdog dog(std::chrono::seconds(kSanitized ? 180 : 60));
    std::thread sender_thread([&] {
        sender.send_all(buf.data(), n);
        sender.send_end_of_session();
    });

    MoldReceiverStats st;
    const MessageSource src = make_mold_source(rx_sock, &server, rc, &st);
    bool halted = false;
    GapReason reason = GapReason::OutOfWindow;
    PipelineResult got;
    try {
        got = run_single_threaded(src);
    } catch (const GapError& e) {
        halted = true;
        reason = e.reason();
    }
    sender_thread.join();
    EXPECT_FALSE(dog.fired());

    EXPECT_GT(st.datagrams, 100u) << "the socket path delivered almost nothing";
    if (halted) {
        std::cout << "[loopback] halted (" << to_string(reason) << "); datagrams=" << st.datagrams
                  << " requests=" << st.retransmit_requests << " -- allowed: UDP may lose datagrams\n";
    } else {
        const PipelineResult baseline = run_single_threaded(buffer_source(buf.data(), n));
        EXPECT_EQ("", compare_books(baseline.books, got.books));
        EXPECT_EQ(baseline.stats.messages, got.stats.messages);
        std::cout << "[loopback] matched baseline; datagrams=" << st.datagrams << " requests=" << st.retransmit_requests
                  << " duplicates=" << st.duplicates_dropped << "\n";
    }
}

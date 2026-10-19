#pragma once

#include "feed/datagram_transport.h"
#include "feed/mold_wire.h"

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <random>

namespace mde::feed {

// Portable seeded RNG. std::mt19937_64 is the only std component used: its
// output sequence is fully specified by the standard, so it is identical on
// MSVC and libstdc++. The std::*_distribution classes are NOT specified
// (implementations differ), so the mappings below are hand-rolled.
class PortableRng {
public:
    explicit PortableRng(uint64_t seed) : gen_(seed) {}

    uint64_t next_u64() { return gen_(); }

    // Uniform real in [0, 1): the top 53 bits of one draw, times 2^-53 (exact).
    double next_real() { return static_cast<double>(next_u64() >> 11) * (1.0 / 9007199254740992.0); }
    // The integer behind next_real() (for golden-value tests).
    uint64_t next_u53() { return next_u64() >> 11; }

    // Uniform integer in [0, n), n in [1, 2^32), Lemire's multiply-and-reject
    // method on the top 32 bits of a draw (no 128-bit type needed).
    uint32_t next_below(uint32_t n) {
        uint32_t x = static_cast<uint32_t>(next_u64() >> 32);
        uint64_t m = static_cast<uint64_t>(x) * n;
        uint32_t l = static_cast<uint32_t>(m);
        if (l < n) {
            const uint32_t t = (0u - n) % n;
            while (l < t) {
                x = static_cast<uint32_t>(next_u64() >> 32);
                m = static_cast<uint64_t>(x) * n;
                l = static_cast<uint32_t>(m);
            }
        }
        return static_cast<uint32_t>(m >> 32);
    }

private:
    std::mt19937_64 gen_;
};

// In-memory datagram transport with seeded, deterministic fault injection on
// the send() path. Thread-safe: one sender thread calls send(), one receiver
// thread calls recv(); inject() may be called from the receiver thread (the
// retransmit server) and close() from anywhere.
//
// Determinism: the fault decisions depend only on the seed, the config and the
// ORDER of send() calls from the single sender (the RNG is only touched under
// the sender's send()). Where a reordered packet lands relative to the
// receiver's consumption additionally depends on queue occupancy, so for fully
// deterministic runs fill the channel on one thread, close(), then drain.
class FaultyChannel : public DatagramTransport {
public:
    struct Config {
        uint64_t seed = 0;
        double drop_rate = 0.0;         // P(drop) per packet
        uint32_t burst_drop_max = 1;    // total packets dropped per drop event (>= 1)
        double dup_rate = 0.0;          // P(duplicate) per packet
        double reorder_rate = 0.0;      // P(packet overtakes up to N queued packets)
        uint32_t max_reorder_delay = 4; // N: max positions to move forward in the queue
        double truncate_rate = 0.0;     // P(truncate to a random shorter length)
        double corrupt_len_rate = 0.0;  // P(flip a bit in one message-length field)
        size_t capacity = 0;            // max queued datagrams before send() blocks; 0 = unbounded
    };

    struct Stats {
        uint64_t sent = 0;       // send() calls
        uint64_t dropped = 0;
        uint64_t duplicated = 0;
        uint64_t reordered = 0;
        uint64_t truncated = 0;
        uint64_t corrupted = 0;
        uint64_t injected = 0;
        uint64_t delivered = 0; // recv() returns > 0
    };

    explicit FaultyChannel(Config config);

    // Per-send RNG draw order (fixed, so a seed always yields the same fault
    // sequence): 5 uniform reals (drop, dup, reorder, truncate, corrupt), then
    // only when the fault fires: corrupt -> frame index, bit index;
    // truncate -> new length; reorder -> delay. Returns len (dropped packets
    // still report success, like UDP), or -1 if closed / oversize.
    int send(const uint8_t* data, size_t len) override;
    int recv(uint8_t* data, size_t max_len, int timeout_ms) override;

    // Fault-free priority insert (models a retransmit response arriving ahead
    // of the backlog). Consecutive injects keep their order. Works after
    // close() until the queue drains. Returns len, or -1 if oversize.
    int inject(const uint8_t* data, size_t len);

    // After close(): send() fails, recv() drains the queue then returns -1.
    // Wakes every blocked sender and receiver.
    void close();

    Stats stats() const;
    size_t queue_size() const;

    // A DatagramTransport view whose send() is inject(): hand this to a
    // retransmit server so responses bypass the fault model.
    class InjectPort : public DatagramTransport {
    public:
        explicit InjectPort(FaultyChannel& ch) : ch_(ch) {}
        int send(const uint8_t* data, size_t len) override { return ch_.inject(data, len); }
        int recv(uint8_t*, size_t, int) override { return -1; }

    private:
        FaultyChannel& ch_;
    };

private:
    struct Packet {
        std::array<uint8_t, kMaxPacketSize> bytes;
        size_t len = 0;
    };

    Config cfg_;
    PortableRng rng_; // touched only by send() (single sender)
    uint32_t burst_remaining_ = 0;

    mutable std::mutex mu_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::deque<Packet> queue_; // guarded by mu_
    size_t prio_ = 0;          // leading injected packets in queue_, guarded by mu_
    bool closed_ = false;      // guarded by mu_
    Stats stats_;              // guarded by mu_
};

} // namespace mde::feed

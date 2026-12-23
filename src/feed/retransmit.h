#pragma once

#include "feed/datagram_transport.h"
#include "feed/mold_wire.h"
#include "feed/packet_ring.h"

#include <atomic>
#include <cstdint>

namespace mde::feed {

// Receiver-side handle for asking the sender to resend a message range.
class RetransmitClient {
public:
    virtual ~RetransmitClient() = default;
    // Request [first_seq, first_seq + count). Returns false if the request is
    // refused or cannot possibly be served (e.g. first_seq already evicted
    // from the sender's ring): the receiver treats that as an unrecoverable
    // gap. True means "accepted"; the data arrives later on the data channel.
    virtual bool request(const char session[kSessionSize], uint64_t first_seq, uint16_t count) = 0;
};

// Serves requests from the sender's PacketRing by sending a stored datagram to
// `response_channel`. Called on the receiver thread; the ring is
// mutex-protected against the concurrently storing sender thread.
// One packet per request, as in MoldUDP64 v1.00: the stored datagram that holds
// first_seq. It goes out as originally packed, so it may begin before first_seq
// (the receiver skips the overlap); the spec's server returns the requested
// messages from first_seq on. Either way the receiver asks again for the rest.
class InMemoryRetransmitServer : public RetransmitClient {
public:
    // `session` (optional): if given, requests carrying a different session
    // are refused.
    InMemoryRetransmitServer(PacketRing& ring, DatagramTransport& response_channel,
                             const char* session = nullptr);

    bool request(const char session[kSessionSize], uint64_t first_seq, uint16_t count) override;

    uint64_t requests() const { return requests_.load(std::memory_order_relaxed); }
    uint64_t refused() const { return refused_.load(std::memory_order_relaxed); }
    uint64_t packets_resent() const { return packets_resent_.load(std::memory_order_relaxed); }

private:
    PacketRing& ring_;
    DatagramTransport& response_;
    bool check_session_ = false;
    char session_[kSessionSize] = {};
    std::atomic<uint64_t> requests_{0};
    std::atomic<uint64_t> refused_{0};
    std::atomic<uint64_t> packets_resent_{0};
};

} // namespace mde::feed

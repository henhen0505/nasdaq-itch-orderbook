#include "feed/retransmit.h"

#include <array>
#include <cstring>

namespace mde::feed {

InMemoryRetransmitServer::InMemoryRetransmitServer(PacketRing& ring, DatagramTransport& response_channel,
                                                   const char* session)
    : ring_(ring), response_(response_channel) {
    if (session != nullptr) {
        check_session_ = true;
        std::memcpy(session_, session, kSessionSize);
    }
}

bool InMemoryRetransmitServer::request(const char session[kSessionSize], uint64_t first_seq, uint16_t count) {
    requests_.fetch_add(1, std::memory_order_relaxed);
    if (count == 0 || (check_session_ && std::memcmp(session, session_, kSessionSize) != 0)) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::array<uint8_t, kMaxPacketSize> buf;
    const uint64_t end = first_seq + count;
    uint64_t seq = first_seq;
    bool any = false;
    while (seq < end) {
        size_t len = 0;
        if (!ring_.fetch(seq, buf.data(), len) || len < kMoldHeaderSize) {
            break;
        }
        const MoldHeader h = decode_mold_header(buf.data());
        response_.send(buf.data(), len);
        packets_resent_.fetch_add(1, std::memory_order_relaxed);
        any = true;
        seq = h.sequence + h.count; // h.count >= 1 for stored data packets
    }
    if (!any) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false; // first_seq evicted (or never sent): cannot be served
    }
    return true;
}

} // namespace mde::feed

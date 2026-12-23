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
    // One downstream packet per request, as in MoldUDP64 v1.00: the stored
    // packet that holds first_seq. The client requests the rest of the range.
    std::array<uint8_t, kMaxPacketSize> buf;
    size_t len = 0;
    if (!ring_.fetch(first_seq, buf.data(), len) || len < kMoldHeaderSize) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false; // first_seq evicted (or never sent): cannot be served
    }
    response_.send(buf.data(), len);
    packets_resent_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace mde::feed

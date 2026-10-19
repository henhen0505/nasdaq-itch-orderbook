#pragma once

#include "feed/mold_wire.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace mde::feed {

// Sender-side ring of recently sent data packets, for retransmit serving.
// Pre-allocated at construction (capacity * kMaxPacketSize bytes). One writer
// (the sender) and any readers (the retransmit server); all access is under
// one mutex. Packets must be stored in increasing first_seq order (the sender
// does); fetch() binary-searches on that.
class PacketRing {
public:
    explicit PacketRing(size_t capacity);

    // Stores a sent packet (the whole datagram, header included). Evicts the
    // oldest when full. Returns false (nothing stored) for a datagram longer
    // than kMaxPacketSize, a zero message count, or a first_seq that does not
    // follow the previously stored packet.
    bool store(uint64_t first_seq, uint16_t msg_count, const uint8_t* data, size_t len);

    // Copies the stored datagram whose sequence range contains `seq` into
    // out_data (room for kMaxPacketSize) and sets out_len. False if the
    // sequence has been evicted or was never stored.
    bool fetch(uint64_t seq, uint8_t* out_data, size_t& out_len) const;

    uint64_t evicted_count() const;
    size_t size() const;
    size_t capacity() const { return capacity_; }

private:
    struct Slot {
        uint64_t first_seq = 0;
        uint32_t msg_count = 0;
        uint32_t len = 0;
    };

    const size_t capacity_;
    mutable std::mutex mu_;
    std::vector<Slot> meta_;       // guarded by mu_
    std::vector<uint8_t> storage_; // capacity_ * kMaxPacketSize, guarded by mu_
    size_t head_ = 0;              // physical index of the oldest entry
    size_t size_ = 0;
    uint64_t evicted_ = 0;
    uint64_t last_stored_seq_end_ = 0; // one past the last stored message sequence
    bool any_stored_ = false;
};

} // namespace mde::feed

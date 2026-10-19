#include "feed/packet_ring.h"

#include <cstring>
#include <stdexcept>

namespace mde::feed {

PacketRing::PacketRing(size_t capacity) : capacity_(capacity) {
    if (capacity == 0) {
        throw std::invalid_argument("PacketRing: capacity must be > 0");
    }
    meta_.resize(capacity);
    storage_.resize(capacity * kMaxPacketSize);
}

bool PacketRing::store(uint64_t first_seq, uint16_t msg_count, const uint8_t* data, size_t len) {
    if (len > kMaxPacketSize || msg_count == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (any_stored_ && first_seq < last_stored_seq_end_) {
        return false; // out of order or overlapping store
    }
    size_t phys;
    if (size_ == capacity_) {
        phys = head_; // overwrite the oldest
        head_ = (head_ + 1) % capacity_;
        ++evicted_;
    } else {
        phys = (head_ + size_) % capacity_;
        ++size_;
    }
    meta_[phys] = Slot{first_seq, msg_count, static_cast<uint32_t>(len)};
    std::memcpy(storage_.data() + phys * kMaxPacketSize, data, len);
    last_stored_seq_end_ = first_seq + msg_count;
    any_stored_ = true;
    return true;
}

bool PacketRing::fetch(uint64_t seq, uint8_t* out_data, size_t& out_len) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (size_ == 0) {
        return false;
    }
    // Binary search over logical positions [0, size_) for the last entry whose
    // first_seq <= seq.
    size_t lo = 0;
    size_t hi = size_;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const Slot& s = meta_[(head_ + mid) % capacity_];
        if (s.first_seq <= seq) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return false; // older than everything stored (evicted)
    }
    const size_t phys = (head_ + lo - 1) % capacity_;
    const Slot& s = meta_[phys];
    if (seq >= s.first_seq + s.msg_count) {
        return false; // falls in a hole (never stored)
    }
    std::memcpy(out_data, storage_.data() + phys * kMaxPacketSize, s.len);
    out_len = s.len;
    return true;
}

uint64_t PacketRing::evicted_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return evicted_;
}

size_t PacketRing::size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return size_;
}

} // namespace mde::feed

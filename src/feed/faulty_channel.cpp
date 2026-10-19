#include "feed/faulty_channel.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace mde::feed {

namespace {

// Offsets of the (up to header.count) message-length fields that lie fully
// inside the datagram. Bounds-checked: stops at the first block that does not
// fit.
size_t count_length_fields(const uint8_t* data, size_t len) {
    if (len < kMoldHeaderSize) {
        return 0;
    }
    const uint16_t count = decode_be_u16(data + 18);
    if (count == 0 || count == kEndOfSessionCount) {
        return 0;
    }
    size_t pos = kMoldHeaderSize;
    size_t n = 0;
    while (n < count && pos + 2 <= len) {
        const size_t flen = decode_be_u16(data + pos);
        if (pos + 2 + flen > len) {
            break;
        }
        ++n;
        pos += 2 + flen;
    }
    return n;
}

size_t nth_length_field_offset(const uint8_t* data, size_t index) {
    size_t pos = kMoldHeaderSize;
    for (size_t i = 0; i < index; ++i) {
        pos += 2 + decode_be_u16(data + pos);
    }
    return pos;
}

} // namespace

FaultyChannel::FaultyChannel(Config config) : cfg_(config), rng_(config.seed) {
    if (cfg_.burst_drop_max == 0) {
        cfg_.burst_drop_max = 1;
    }
    if (cfg_.max_reorder_delay == 0) {
        cfg_.max_reorder_delay = 1;
    }
}

int FaultyChannel::send(const uint8_t* data, size_t len) {
    if (len == 0 || len > kMaxPacketSize) {
        return -1;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) {
            return -1;
        }
    }

    // Fault decisions: sender-thread only, lock-free. Fixed draw order.
    const double r_drop = rng_.next_real();
    const double r_dup = rng_.next_real();
    const double r_reorder = rng_.next_real();
    const double r_trunc = rng_.next_real();
    const double r_corrupt = rng_.next_real();

    bool dropped = false;
    if (burst_remaining_ > 0) {
        --burst_remaining_;
        dropped = true;
    } else if (r_drop < cfg_.drop_rate) {
        burst_remaining_ = cfg_.burst_drop_max - 1;
        dropped = true;
    }
    if (dropped) {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.sent;
        ++stats_.dropped;
        return static_cast<int>(len);
    }

    Packet pkt;
    std::memcpy(pkt.bytes.data(), data, len);
    pkt.len = len;
    bool corrupted = false;
    bool truncated = false;

    if (r_corrupt < cfg_.corrupt_len_rate) {
        const size_t n = count_length_fields(pkt.bytes.data(), pkt.len);
        if (n > 0) {
            const uint32_t which = rng_.next_below(static_cast<uint32_t>(n));
            const uint32_t bit = rng_.next_below(16);
            const size_t off = nth_length_field_offset(pkt.bytes.data(), which);
            pkt.bytes[off + (bit >= 8 ? 0 : 1)] ^= static_cast<uint8_t>(1u << (bit % 8));
            corrupted = true;
        }
    }
    if (r_trunc < cfg_.truncate_rate && pkt.len >= 2) {
        pkt.len = 1 + rng_.next_below(static_cast<uint32_t>(pkt.len - 1)); // [1, len-1]
        truncated = true;
    }
    const bool dup = r_dup < cfg_.dup_rate;
    uint32_t delay = 0;
    if (r_reorder < cfg_.reorder_rate) {
        delay = 1 + rng_.next_below(cfg_.max_reorder_delay);
    }

    std::unique_lock<std::mutex> lock(mu_);
    if (cfg_.capacity > 0) {
        not_full_.wait(lock, [&] { return closed_ || queue_.size() < cfg_.capacity; });
    }
    if (closed_) {
        return -1;
    }
    ++stats_.sent;
    if (corrupted) {
        ++stats_.corrupted;
    }
    if (truncated) {
        ++stats_.truncated;
    }
    size_t pos = queue_.size();
    if (delay > 0) {
        const size_t movable = queue_.size() - prio_;
        const size_t back = std::min<size_t>(delay, movable);
        if (back > 0) {
            ++stats_.reordered;
        }
        pos = queue_.size() - back;
    }
    queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(pos), pkt);
    if (dup) {
        queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(pos), pkt);
        ++stats_.duplicated;
    }
    lock.unlock();
    not_empty_.notify_one();
    return static_cast<int>(len);
}

int FaultyChannel::inject(const uint8_t* data, size_t len) {
    if (len == 0 || len > kMaxPacketSize) {
        return -1;
    }
    Packet pkt;
    std::memcpy(pkt.bytes.data(), data, len);
    pkt.len = len;
    {
        std::lock_guard<std::mutex> lock(mu_);
        queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(prio_), pkt);
        ++prio_;
        ++stats_.injected;
    }
    not_empty_.notify_one();
    return static_cast<int>(len);
}

int FaultyChannel::recv(uint8_t* data, size_t max_len, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    // wait_for with a predicate re-checks on spurious wakeups.
    const bool ready = not_empty_.wait_for(lock, std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms),
                                           [&] { return !queue_.empty() || closed_; });
    if (!ready) {
        return 0; // timeout
    }
    if (queue_.empty()) {
        return -1; // closed and drained
    }
    const Packet& front = queue_.front();
    const size_t n = std::min(front.len, max_len);
    std::memcpy(data, front.bytes.data(), n);
    queue_.pop_front();
    if (prio_ > 0) {
        --prio_;
    }
    ++stats_.delivered;
    lock.unlock();
    not_full_.notify_one();
    return static_cast<int>(n);
}

void FaultyChannel::close() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
    }
    not_empty_.notify_all();
    not_full_.notify_all();
}

FaultyChannel::Stats FaultyChannel::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

size_t FaultyChannel::queue_size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_.size();
}

} // namespace mde::feed

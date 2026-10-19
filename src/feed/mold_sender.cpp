#include "feed/mold_sender.h"

#include <cstring>
#include <stdexcept>
#include <string>

namespace mde::feed {

MoldSender::MoldSender(DatagramTransport& transport, PacketRing& ring, Config config)
    : transport_(transport), ring_(ring), config_(config) {
    if (config_.max_payload_bytes == 0 || config_.max_payload_bytes + kMoldHeaderSize > kMaxPacketSize) {
        throw std::invalid_argument("MoldSender: max_payload_bytes must be in [1, " +
                                    std::to_string(kMaxPacketSize - kMoldHeaderSize) + "]");
    }
    if (config_.max_messages_per_packet == 0) {
        throw std::invalid_argument("MoldSender: max_messages_per_packet must be > 0");
    }
    if (config_.max_messages_per_packet > kMaxDataMessageCount) {
        config_.max_messages_per_packet = kMaxDataMessageCount;
    }
    packet_.resize(kMoldHeaderSize + config_.max_payload_bytes);
}

void MoldSender::flush(uint16_t count) {
    if (count == 0) {
        return;
    }
    encode_mold_header(packet_.data(), config_.session, next_seq_, count);
    const size_t len = kMoldHeaderSize + fill_;
    ring_.store(next_seq_, count, packet_.data(), len);
    const int rc = transport_.send(packet_.data(), len);
    if (rc < 0) {
        send_failed_ = true;
    }
    next_seq_ += count;
    ++packets_sent_;
    fill_ = 0;
}

size_t MoldSender::send_all(const uint8_t* data, size_t size) {
    size_t pos = 0;
    uint16_t in_packet = 0;
    while (!send_failed_ && pos + 2 <= size) {
        const size_t flen = decode_be_u16(data + pos);
        if (pos + 2 + flen > size) {
            break; // trailing partial frame: not sent
        }
        const size_t block = 2 + flen;
        if (block > config_.max_payload_bytes) {
            throw std::length_error("MoldSender: frame of " + std::to_string(flen) + " bytes does not fit in max_payload_bytes " +
                                    std::to_string(config_.max_payload_bytes));
        }
        if (in_packet > 0 && (fill_ + block > config_.max_payload_bytes || in_packet >= config_.max_messages_per_packet)) {
            flush(in_packet);
            in_packet = 0;
            if (send_failed_) {
                break;
            }
        }
        std::memcpy(packet_.data() + kMoldHeaderSize + fill_, data + pos, block);
        fill_ += block;
        ++in_packet;
        pos += block;
    }
    if (in_packet > 0) {
        flush(in_packet); // a failed send still consumes its sequence numbers (stored in the ring)
    }
    return pos;
}

void MoldSender::send_control(uint16_t count) {
    uint8_t buf[kMoldHeaderSize];
    encode_mold_header(buf, config_.session, next_seq_, count);
    if (transport_.send(buf, sizeof(buf)) < 0) {
        send_failed_ = true;
    }
}

void MoldSender::send_heartbeat() { send_control(kHeartbeatCount); }

void MoldSender::send_end_of_session() {
    for (uint32_t i = 0; i < config_.end_of_session_repeats || i == 0; ++i) {
        send_control(kEndOfSessionCount);
    }
}

} // namespace mde::feed

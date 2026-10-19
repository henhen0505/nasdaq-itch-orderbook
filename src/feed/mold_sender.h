#pragma once

#include "feed/datagram_transport.h"
#include "feed/mold_wire.h"
#include "feed/packet_ring.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mde::feed {

// Packetizes raw length-prefixed ITCH frames (the same framing parse_buffer
// reads) into MoldUDP64-format datagrams. Frames are copied verbatim, never
// parsed. Every data packet is stored in the PacketRing BEFORE it is sent, so
// a retransmit request triggered by its loss can always be served.
//
// Single-threaded (one sender thread). The sequence number is 1-based and per
// message: a packet with first sequence S and count C carries S .. S+C-1.
class MoldSender {
public:
    struct Config {
        char session[kSessionSize] = {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
        uint32_t max_messages_per_packet = kMaxDataMessageCount;
        // Bytes of message blocks (2-byte length + body each) per packet,
        // excluding the 20-byte header. A packet never exceeds this; a single
        // frame that cannot fit is rejected with std::length_error.
        uint32_t max_payload_bytes = static_cast<uint32_t>(kDefaultMaxPayloadBytes);
        // End-of-session packets are sent this many times so that a single
        // dropped copy does not strand the receiver (the receiver stops at
        // the first one it sees).
        uint32_t end_of_session_repeats = 3;
    };

    MoldSender(DatagramTransport& transport, PacketRing& ring, Config config);

    // Packetizes and sends every COMPLETE frame in [data, data+size). A trailing
    // incomplete frame (a truncated capture) is not sent. Returns the number of
    // bytes consumed (== size unless a trailing partial frame was left or the
    // transport refused a send; see send_failed()).
    // Throws std::length_error if one frame cannot fit in max_payload_bytes.
    size_t send_all(const uint8_t* data, size_t size);

    // Heartbeat / end-of-session: count 0 / 0xFFFF, sequence = next message.
    void send_heartbeat();
    void send_end_of_session();

    uint64_t messages_sent() const { return next_seq_ - 1; }
    uint64_t packets_sent() const { return packets_sent_; }
    uint64_t next_sequence() const { return next_seq_; }
    bool send_failed() const { return send_failed_; }
    const char* session() const { return config_.session; }

private:
    void flush(uint16_t count);
    void send_control(uint16_t count);

    DatagramTransport& transport_;
    PacketRing& ring_;
    Config config_;
    std::vector<uint8_t> packet_; // header + max_payload_bytes, reused
    uint64_t next_seq_ = 1;
    uint64_t packets_sent_ = 0;
    bool send_failed_ = false;
    size_t fill_ = 0; // payload bytes currently in packet_
};

} // namespace mde::feed

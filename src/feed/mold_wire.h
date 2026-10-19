#pragma once

// MoldUDP64-format wire constants and encode/decode helpers (Stage 10).
//
// This is a MoldUDP64-FORMAT feed handler, not a compliance claim: the field
// layout follows public descriptions of NASDAQ's MoldUDP64 v1.00 but was not
// checked against the primary document.
//
// Downstream packet: 20-byte header + `count` message blocks.
//   offset 0  : session  (10 bytes ASCII, space padded)
//   offset 10 : sequence (uint64 big-endian) -- sequence of the FIRST message
//   offset 18 : count    (uint16 big-endian)
//   each block: uint16 big-endian length + that many bytes (an ITCH 5.0 body)
// count == 0      : heartbeat (no payload)
// count == 0xFFFF : end of session (no payload)
//
// Decoding uses decode_be_u16 / decode_be_u64 from parser/binary_reader.h.
//
// Convention used by THIS sender/receiver pair (an assumption, not verified
// against the spec): the sequence field of a heartbeat and of an end-of-session
// packet carries the sequence number of the NEXT message to be sent. That lets
// the receiver detect tail loss (messages lost after which no data packet
// follows). A peer that puts something else there is not supported.

#include "parser/binary_reader.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mde::feed {

inline constexpr size_t kSessionSize = 10;
inline constexpr size_t kMoldHeaderSize = 20;
inline constexpr size_t kMaxPacketSize = 1500;          // datagram buffers and FaultyChannel slots
inline constexpr size_t kDefaultMaxPayloadBytes = 1452; // 1500 MTU - 28 IP/UDP - 20 Mold header
inline constexpr uint16_t kHeartbeatCount = 0;
inline constexpr uint16_t kEndOfSessionCount = 0xFFFF;
inline constexpr uint16_t kMaxDataMessageCount = 0xFFFE;

struct MoldHeader {
    char session[kSessionSize];
    uint64_t sequence;
    uint16_t count;
};

inline void encode_be_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

inline void encode_be_u64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>(v >> (56 - 8 * i));
    }
}

// Writes the 20-byte header. `out` must have room for kMoldHeaderSize.
inline void encode_mold_header(uint8_t* out, const char session[kSessionSize], uint64_t sequence, uint16_t count) {
    std::memcpy(out, session, kSessionSize);
    encode_be_u64(out + 10, sequence);
    encode_be_u16(out + 18, count);
}

// Caller guarantees at least kMoldHeaderSize readable bytes at `in`.
inline MoldHeader decode_mold_header(const uint8_t* in) {
    MoldHeader h{};
    std::memcpy(h.session, in, kSessionSize);
    h.sequence = decode_be_u64(in + 10);
    h.count = decode_be_u16(in + 18);
    return h;
}

// Retransmit request packet: same 20-byte layout (session, first requested
// sequence, requested message count).
inline constexpr size_t kRequestPacketSize = kMoldHeaderSize;
inline void encode_request_packet(uint8_t* out, const char session[kSessionSize], uint64_t first_seq,
                                  uint16_t count) {
    encode_mold_header(out, session, first_seq, count);
}
inline MoldHeader decode_request_packet(const uint8_t* in) { return decode_mold_header(in); }

// Builds a space-padded session id from a C string (truncated to 10 bytes).
inline void make_session(char out[kSessionSize], const char* name) {
    std::memset(out, ' ', kSessionSize);
    for (size_t i = 0; i < kSessionSize && name[i] != '\0'; ++i) {
        out[i] = name[i];
    }
}

} // namespace mde::feed

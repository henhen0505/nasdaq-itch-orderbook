#pragma once

#include <cstddef>
#include <cstdint>

namespace mde::feed {

// Datagram send/receive seam. Virtual (not a template): the call happens once
// per datagram, the vtable cost is negligible next to it, and the receiver can
// be driven by the in-memory FaultyChannel or a real UDP socket without
// recompiling.
class DatagramTransport {
public:
    virtual ~DatagramTransport() = default;
    // Send `len` bytes. Returns bytes sent, or -1 on error / closed.
    virtual int send(const uint8_t* data, size_t len) = 0;
    // Receive up to `max_len` bytes into `data`. Returns bytes received,
    // 0 on timeout, -1 on error / closed (and, for in-memory channels,
    // drained).
    virtual int recv(uint8_t* data, size_t max_len, int timeout_ms) = 0;
};

} // namespace mde::feed

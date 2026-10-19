#pragma once

#include "feed/datagram_transport.h"
#include "feed/winsock_guard.h"

#include <cstddef>
#include <cstdint>

namespace mde::feed {

// UDP datagram socket bound to 127.0.0.1, sending to 127.0.0.1:<destination>.
// Winsock2 on Windows, POSIX sockets elsewhere (platform code in
// loopback_udp_socket_win32.cpp / loopback_udp_socket_posix.cpp, #if-guarded
// like the Stage 9 shared-memory files).
//
// Loopback is not a faithful network model: UDP may still drop when the
// receive buffer overflows (SO_RCVBUF is raised to reduce that, never to
// zero), there is no MTU pressure and no reordering. Callers must not assume
// zero loss.
//
// send() is safe to call from several threads (the retransmit server and the
// sender thread may share one socket); recv() is for one thread at a time.
// set_destination() must be called before concurrent use.
class LoopbackUdpSocket : public DatagramTransport {
public:
    // bind_port 0 = OS-assigned. Throws std::runtime_error on failure.
    explicit LoopbackUdpSocket(uint16_t bind_port = 0);
    ~LoopbackUdpSocket() override;
    LoopbackUdpSocket(const LoopbackUdpSocket&) = delete;
    LoopbackUdpSocket& operator=(const LoopbackUdpSocket&) = delete;

    void set_destination(uint16_t port); // sendto target = 127.0.0.1:port
    uint16_t local_port() const { return local_port_; }

    int send(const uint8_t* data, size_t len) override;
    // timeout_ms <= 0 polls. Returns 0 on timeout, -1 on a hard error.
    int recv(uint8_t* data, size_t max_len, int timeout_ms) override;

private:
    WinsockGuard winsock_; // declared first: initialized before / destroyed after the socket
    // intptr_t-sized so the header needs no platform includes (SOCKET on
    // Windows, int on POSIX).
    intptr_t sock_ = -1;
    uint16_t local_port_ = 0;
    uint16_t dest_port_ = 0;
    int applied_timeout_ms_ = -1; // last SO_RCVTIMEO value set
};

} // namespace mde::feed

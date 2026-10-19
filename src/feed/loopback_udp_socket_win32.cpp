#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "feed/loopback_udp_socket.h"

#include <mutex>
#include <stdexcept>
#include <string>

namespace mde::feed {

namespace {
std::mutex g_wsa_mu;
int g_wsa_refs = 0;

std::string wsa_err(const char* what) { return std::string(what) + ": WSA error " + std::to_string(WSAGetLastError()); }
} // namespace

WinsockGuard::WinsockGuard() {
    std::lock_guard<std::mutex> lock(g_wsa_mu);
    if (g_wsa_refs == 0) {
        WSADATA data;
        const int rc = WSAStartup(MAKEWORD(2, 2), &data);
        if (rc != 0) {
            throw std::runtime_error("WSAStartup failed: " + std::to_string(rc));
        }
    }
    ++g_wsa_refs;
}

WinsockGuard::~WinsockGuard() {
    std::lock_guard<std::mutex> lock(g_wsa_mu);
    if (--g_wsa_refs == 0) {
        WSACleanup();
    }
}

LoopbackUdpSocket::LoopbackUdpSocket(uint16_t bind_port) {
    const SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        throw std::runtime_error(wsa_err("LoopbackUdpSocket: socket"));
    }
    sock_ = static_cast<intptr_t>(s);

    int rcvbuf = 8 * 1024 * 1024; // best effort
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

    // Windows reports an ICMP "port unreachable" from an earlier sendto() as
    // WSAECONNRESET on a later recvfrom() of a UDP socket. Disable that
    // (SIO_UDP_CONNRESET) so a closed peer cannot masquerade as a receive error.
    DWORD bytes = 0;
    BOOL new_behavior = FALSE;
    ::WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &new_behavior, sizeof(new_behavior), nullptr, 0, &bytes, nullptr, nullptr);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(bind_port);
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const std::string msg = wsa_err("LoopbackUdpSocket: bind");
        ::closesocket(s);
        sock_ = -1;
        throw std::runtime_error(msg);
    }
    int alen = sizeof(addr);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
        const std::string msg = wsa_err("LoopbackUdpSocket: getsockname");
        ::closesocket(s);
        sock_ = -1;
        throw std::runtime_error(msg);
    }
    local_port_ = ntohs(addr.sin_port);
}

LoopbackUdpSocket::~LoopbackUdpSocket() {
    if (sock_ != -1) {
        ::closesocket(static_cast<SOCKET>(sock_));
    }
}

void LoopbackUdpSocket::set_destination(uint16_t port) { dest_port_ = port; }

int LoopbackUdpSocket::send(const uint8_t* data, size_t len) {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(dest_port_);
    const int n = ::sendto(static_cast<SOCKET>(sock_), reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
                           reinterpret_cast<sockaddr*>(&to), sizeof(to));
    return n == SOCKET_ERROR ? -1 : n;
}

int LoopbackUdpSocket::recv(uint8_t* data, size_t max_len, int timeout_ms) {
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
    if (timeout_ms != applied_timeout_ms_) {
        // Windows takes a DWORD in milliseconds (POSIX takes a timeval); 0 means
        // "block forever" here too, so a poll uses 1 ms.
        DWORD ms = timeout_ms == 0 ? 1 : static_cast<DWORD>(timeout_ms);
        if (::setsockopt(static_cast<SOCKET>(sock_), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms),
                         sizeof(ms)) != 0) {
            return -1;
        }
        applied_timeout_ms_ = timeout_ms;
    }
    for (;;) {
        const int n = ::recvfrom(static_cast<SOCKET>(sock_), reinterpret_cast<char*>(data), static_cast<int>(max_len), 0,
                                 nullptr, nullptr);
        if (n >= 0) {
            return n;
        }
        const int e = WSAGetLastError();
        if (e == WSAETIMEDOUT) {
            return 0;
        }
        if (e == WSAEMSGSIZE) {
            return static_cast<int>(max_len); // datagram larger than the buffer: truncated, like POSIX
        }
        if (e == WSAECONNRESET || e == WSAEINTR) {
            continue;
        }
        return -1;
    }
}

} // namespace mde::feed

#endif // _WIN32

#if !defined(_WIN32)

#include "feed/loopback_udp_socket.h"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace mde::feed {

namespace {
std::string err(const char* what) { return std::string(what) + ": " + std::strerror(errno); }
} // namespace

LoopbackUdpSocket::LoopbackUdpSocket(uint16_t bind_port) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        throw std::runtime_error(err("LoopbackUdpSocket: socket"));
    }
    sock_ = fd;

    int rcvbuf = 8 * 1024 * 1024; // best effort; the kernel clamps it (net.core.rmem_max)
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(bind_port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const std::string msg = err("LoopbackUdpSocket: bind");
        ::close(fd);
        sock_ = -1;
        throw std::runtime_error(msg);
    }
    socklen_t alen = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
        const std::string msg = err("LoopbackUdpSocket: getsockname");
        ::close(fd);
        sock_ = -1;
        throw std::runtime_error(msg);
    }
    local_port_ = ntohs(addr.sin_port);
}

LoopbackUdpSocket::~LoopbackUdpSocket() {
    if (sock_ >= 0) {
        ::close(static_cast<int>(sock_));
    }
}

void LoopbackUdpSocket::set_destination(uint16_t port) { dest_port_ = port; }

int LoopbackUdpSocket::send(const uint8_t* data, size_t len) {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(dest_port_);
    const ssize_t n = ::sendto(static_cast<int>(sock_), data, len, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    return n < 0 ? -1 : static_cast<int>(n);
}

int LoopbackUdpSocket::recv(uint8_t* data, size_t max_len, int timeout_ms) {
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
    if (timeout_ms != applied_timeout_ms_) {
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (timeout_ms == 0) {
            tv.tv_usec = 1; // SO_RCVTIMEO of {0,0} means "block forever" on POSIX
        }
        if (::setsockopt(static_cast<int>(sock_), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
            return -1;
        }
        applied_timeout_ms_ = timeout_ms;
    }
    for (;;) {
        const ssize_t n = ::recvfrom(static_cast<int>(sock_), data, max_len, 0, nullptr, nullptr);
        if (n >= 0) {
            return static_cast<int>(n);
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0; // timeout
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
}

} // namespace mde::feed

#endif // !_WIN32

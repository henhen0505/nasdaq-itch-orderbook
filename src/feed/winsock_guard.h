#pragma once

// RAII Winsock initialization. Windows: the constructor calls WSAStartup
// (version 2.2) and the destructor WSACleanup, with a process-wide reference
// count under a mutex so nested/concurrent guards are balanced (a plain
// std::once_flag could never call WSACleanup). Throws std::runtime_error if
// WSAStartup fails. POSIX: an empty no-op type, so callers can hold a member
// unconditionally.
//
// Definitions live in loopback_udp_socket_win32.cpp (keeps <winsock2.h> out of
// every includer).

namespace mde::feed {

#if defined(_WIN32)
class WinsockGuard {
public:
    WinsockGuard();
    ~WinsockGuard();
    WinsockGuard(const WinsockGuard&) = delete;
    WinsockGuard& operator=(const WinsockGuard&) = delete;
};
#else
class WinsockGuard {};
#endif

} // namespace mde::feed

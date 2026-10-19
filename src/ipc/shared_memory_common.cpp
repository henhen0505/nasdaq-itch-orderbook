// Platform-independent parts of SharedMemoryRegion. The platform halves are
// in shared_memory_posix.cpp / shared_memory_win32.cpp.
#include "ipc/shared_memory.h"

#include <atomic>
#include <chrono>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace mde::ipc {

SharedMemoryRegion::SharedMemoryRegion(SharedMemoryRegion&& o) noexcept
    : addr_(o.addr_),
      size_(o.size_),
      read_only_(o.read_only_),
      owner_(o.owner_),
      name_(std::move(o.name_)),
      error_(std::move(o.error_)),
      native_(o.native_) {
    o.addr_ = nullptr;
    o.size_ = 0;
    o.owner_ = false;
    o.native_ = -1;
}

SharedMemoryRegion& SharedMemoryRegion::operator=(SharedMemoryRegion&& o) noexcept {
    if (this != &o) {
        close();
        addr_ = o.addr_;
        size_ = o.size_;
        read_only_ = o.read_only_;
        owner_ = o.owner_;
        name_ = std::move(o.name_);
        error_ = std::move(o.error_);
        native_ = o.native_;
        o.addr_ = nullptr;
        o.size_ = 0;
        o.owner_ = false;
        o.native_ = -1;
    }
    return *this;
}

SharedMemoryRegion::~SharedMemoryRegion() { close(); }

std::string SharedMemoryRegion::make_unique_name(const std::string& tag) {
    static std::atomic<uint32_t> counter{0};
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    const auto t = std::chrono::steady_clock::now().time_since_epoch().count();
    return tag + "_" + std::to_string(pid) + "_" + std::to_string(counter.fetch_add(1) + 1) + "_" +
           std::to_string(static_cast<unsigned long long>(t) & 0xFFFFFFull);
}

} // namespace mde::ipc

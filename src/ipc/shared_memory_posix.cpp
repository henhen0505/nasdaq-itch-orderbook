#if !defined(_WIN32)

#include "ipc/shared_memory.h"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mde::ipc {

namespace {

bool name_ok(const std::string& n) {
    if (n.empty() || n.size() > 200) {
        return false;
    }
    for (char c : n) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '.' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string err(const char* what) { return std::string(what) + ": " + std::strerror(errno); }

} // namespace

SharedMemoryRegion::SharedMemoryRegion(const std::string& name, size_t size, Mode mode) : name_(name) {
    if (!name_ok(name)) {
        error_ = "invalid shared-memory name";
        return;
    }
    if (size == 0) {
        error_ = "size must be > 0";
        return;
    }
    const std::string full = "/" + name;
    read_only_ = (mode == Mode::OpenReadOnly);

    int fd = -1;
    size_t map_len = size;
    if (mode == Mode::Create) {
        ::shm_unlink(full.c_str()); // stale-segment cleanup; ENOENT is fine
        fd = ::shm_open(full.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) {
            error_ = err("shm_open(create)");
            return;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            error_ = err("ftruncate");
            ::close(fd);
            ::shm_unlink(full.c_str());
            return;
        }
        owner_ = true;
    } else {
        fd = ::shm_open(full.c_str(), read_only_ ? O_RDONLY : O_RDWR, 0);
        if (fd < 0) {
            error_ = err("shm_open(open)");
            return;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0) {
            error_ = err("fstat");
            ::close(fd);
            return;
        }
        if (static_cast<size_t>(st.st_size) < size) {
            error_ = "segment too small: have " + std::to_string(static_cast<long long>(st.st_size)) + " bytes, need " +
                     std::to_string(size);
            ::close(fd);
            return;
        }
        map_len = static_cast<size_t>(st.st_size);
    }

    const int prot = read_only_ ? PROT_READ : (PROT_READ | PROT_WRITE);
    void* p = ::mmap(nullptr, map_len, prot, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        error_ = err("mmap");
        ::close(fd);
        if (owner_) {
            ::shm_unlink(full.c_str());
            owner_ = false;
        }
        return;
    }
    addr_ = p;
    size_ = map_len;
    native_ = fd;
}

void SharedMemoryRegion::close() noexcept {
    if (addr_ != nullptr) {
        ::munmap(addr_, size_);
        addr_ = nullptr;
    }
    if (native_ >= 0) {
        ::close(static_cast<int>(native_));
        native_ = -1;
    }
    if (owner_) {
        ::shm_unlink(("/" + name_).c_str());
        owner_ = false;
    }
    size_ = 0;
}

void SharedMemoryRegion::unlink(const std::string& name) {
    if (name_ok(name)) {
        ::shm_unlink(("/" + name).c_str());
    }
}

} // namespace mde::ipc

#endif

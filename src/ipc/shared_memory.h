#pragma once

// Stage 9: named shared-memory region.
//
//   Windows: CreateFileMappingW (paging-file backed) / OpenFileMappingW /
//            MapViewOfFile. Names live in the "Local\" namespace. The mapping
//            is destroyed when the LAST handle (in any process) closes, so
//            the creating process must keep its region alive for as long as
//            a peer may still want to attach.
//   POSIX:   shm_open / ftruncate / mmap. The name persists until
//            shm_unlink; the creator unlinks in its destructor, and Create
//            first unlinks any stale segment of the same name. Existing
//            mappings stay valid after the name is unlinked.
//
// Constructors do not throw: check valid() and error().

#include <cstddef>
#include <cstdint>
#include <string>

namespace mde::ipc {

class SharedMemoryRegion {
public:
    enum class Mode {
        Create,      // create (stale name removed first on POSIX), read-write, zero-filled
        Open,        // attach read-write to an existing region (a second writer role)
        OpenReadOnly // attach read-only (PROT_READ / FILE_MAP_READ); stores fault
    };

    SharedMemoryRegion() noexcept = default;
    // `size`: bytes to create (Create), or the minimum acceptable size (Open*).
    // Name: 1..200 chars of [A-Za-z0-9_.-]; the platform prefix is added here.
    SharedMemoryRegion(const std::string& name, size_t size, Mode mode);
    ~SharedMemoryRegion();
    SharedMemoryRegion(const SharedMemoryRegion&) = delete;
    SharedMemoryRegion& operator=(const SharedMemoryRegion&) = delete;
    SharedMemoryRegion(SharedMemoryRegion&&) noexcept;
    SharedMemoryRegion& operator=(SharedMemoryRegion&&) noexcept;

    // nullptr for a read-only mapping (the mutable accessor never hands out a
    // pointer that would fault on write).
    void* data() noexcept { return read_only_ ? nullptr : addr_; }
    const void* data() const noexcept { return addr_; }
    // Actual mapped size: exact on POSIX; on Windows rounded up to a page.
    size_t size() const noexcept { return size_; }
    bool valid() const noexcept { return addr_ != nullptr; }
    bool read_only() const noexcept { return read_only_; }
    const std::string& error() const noexcept { return error_; }

    // POSIX: shm_unlink. Windows: no-op (the mapping dies with its last handle).
    static void unlink(const std::string& name);

    // A name unique to this process and call: "<tag>_<pid>_<counter>_<clock>".
    static std::string make_unique_name(const std::string& tag);

private:
    void close() noexcept;

    void* addr_ = nullptr;
    size_t size_ = 0;
    bool read_only_ = false;
    bool owner_ = false; // created it: unlink on POSIX when destroyed
    std::string name_;   // as given by the caller
    std::string error_;
    std::intptr_t native_ = -1; // POSIX fd / Windows HANDLE
};

} // namespace mde::ipc

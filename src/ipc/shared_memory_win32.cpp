#if defined(_WIN32)

#include "ipc/shared_memory.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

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

// Names are validated ASCII, so a char-wise widening is exact.
std::wstring wide_name(const std::string& n) {
    std::wstring w = L"Local\\";
    for (char c : n) {
        w.push_back(static_cast<wchar_t>(c));
    }
    return w;
}

std::string win_err(const char* what) { return std::string(what) + ": error " + std::to_string(GetLastError()); }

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
    read_only_ = (mode == Mode::OpenReadOnly);
    const std::wstring wname = wide_name(name);

    HANDLE h = nullptr;
    if (mode == Mode::Create) {
        const unsigned long long sz = size;
        SetLastError(0);
        h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(sz >> 32),
                               static_cast<DWORD>(sz & 0xFFFFFFFFull), wname.c_str());
        if (h == nullptr) {
            error_ = win_err("CreateFileMappingW");
            return;
        }
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            // Another handle (possibly a stale one) already owns this name;
            // we would be attaching to someone else's segment. Refuse.
            CloseHandle(h);
            error_ = "CreateFileMappingW: name already exists";
            return;
        }
        owner_ = true;
    } else {
        h = OpenFileMappingW(read_only_ ? FILE_MAP_READ : (FILE_MAP_READ | FILE_MAP_WRITE), FALSE, wname.c_str());
        if (h == nullptr) {
            error_ = win_err("OpenFileMappingW");
            return;
        }
    }

    const DWORD access = read_only_ ? FILE_MAP_READ : (FILE_MAP_READ | FILE_MAP_WRITE);
    void* p = MapViewOfFile(h, access, 0, 0, 0); // 0 = whole mapping
    if (p == nullptr) {
        error_ = win_err("MapViewOfFile");
        CloseHandle(h);
        owner_ = false;
        return;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) {
        error_ = win_err("VirtualQuery");
        UnmapViewOfFile(p);
        CloseHandle(h);
        owner_ = false;
        return;
    }
    if (mbi.RegionSize < size) {
        error_ = "segment too small: have " + std::to_string(static_cast<unsigned long long>(mbi.RegionSize)) +
                 " bytes, need " + std::to_string(size);
        UnmapViewOfFile(p);
        CloseHandle(h);
        owner_ = false;
        return;
    }
    addr_ = p;
    size_ = static_cast<size_t>(mbi.RegionSize); // page-rounded on Windows
    native_ = reinterpret_cast<std::intptr_t>(h);
}

void SharedMemoryRegion::close() noexcept {
    if (addr_ != nullptr) {
        UnmapViewOfFile(addr_);
        addr_ = nullptr;
    }
    if (native_ != -1) {
        CloseHandle(reinterpret_cast<HANDLE>(native_));
        native_ = -1;
    }
    owner_ = false;
    size_ = 0;
}

void SharedMemoryRegion::unlink(const std::string&) {
    // Windows: the mapping is destroyed with its last handle; nothing to unlink.
}

} // namespace mde::ipc

#endif

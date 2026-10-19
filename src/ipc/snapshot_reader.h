#pragma once

// Stage 9 reader side. Maps the region READ-ONLY, validates the out-of-band
// header (magic, version, size) BEFORE touching the seqlock, then reads
// snapshots through Seqlock::load and re-verifies the in-band magic, version,
// checksum and repeated timestamp on every successful read.
//
// The reader never writes to shared memory: the mapping is PROT_READ /
// FILE_MAP_READ (a store would fault), all counters are members of this
// object, and the Seqlock/ShmLayout objects it points at were constructed by
// the writer process (the reader just views them; it never constructs or
// destroys them).

#include "ipc/book_snapshot_shm.h"
#include "ipc/shared_memory.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>

namespace mde::ipc {

enum class OpenStatus {
    Ok,
    NoSegment,       // segment does not exist / cannot be opened / too small
    BadMagic,        // header magic wrong (including 0 = uninitialised)
    VersionMismatch, // header version != kSnapshotVersion
    SizeMismatch     // header total_size != sizeof(ShmLayout)
};

inline const char* to_string(OpenStatus s) {
    switch (s) {
    case OpenStatus::Ok: return "ok";
    case OpenStatus::NoSegment: return "no_segment";
    case OpenStatus::BadMagic: return "bad_magic";
    case OpenStatus::VersionMismatch: return "version_mismatch";
    case OpenStatus::SizeMismatch: return "size_mismatch";
    }
    return "unknown";
}

enum class SnapshotReadStatus {
    Ok,
    Retry,      // still torn/busy after the retry budget (try again)
    WriterDead, // sequence odd and heartbeat stale
    Corrupt     // seqlock-consistent copy failed magic/version/checksum/timestamp checks
};

struct SnapshotReaderStats {
    ReadStats seqlock;
    uint64_t corrupt_checksum = 0;
    uint64_t corrupt_timestamp = 0;
    uint64_t corrupt_header = 0;
};

class SnapshotReader {
public:
    // One attempt. On anything but Ok the reader stays closed.
    OpenStatus open(const std::string& name) {
        layout_ = nullptr;
        region_ = SharedMemoryRegion(name, sizeof(ShmLayout), SharedMemoryRegion::Mode::OpenReadOnly);
        if (!region_.valid()) {
            last_error_ = region_.error();
            return OpenStatus::NoSegment;
        }
        const auto* l = static_cast<const ShmLayout*>(std::as_const(region_).data()); // const overload: the mutable one is null for read-only
        // Header first; the seqlock is not touched until all checks pass.
        if (l->header.magic.load(std::memory_order_acquire) != kSnapshotMagic) {
            return OpenStatus::BadMagic;
        }
        if (l->header.version.load(std::memory_order_relaxed) != kSnapshotVersion) {
            return OpenStatus::VersionMismatch;
        }
        if (l->header.total_size.load(std::memory_order_relaxed) != sizeof(ShmLayout)) {
            return OpenStatus::SizeMismatch;
        }
        layout_ = l;
        return OpenStatus::Ok;
    }

    // Retries open() while the writer has not created / initialised the
    // segment yet (NoSegment, or magic still 0), up to `timeout`. A segment
    // with a non-zero wrong magic or a wrong version is final immediately.
    OpenStatus open_with_retry(const std::string& name, std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            const OpenStatus st = open(name);
            const bool uninitialised =
                st == OpenStatus::BadMagic && region_.valid() &&
                static_cast<const ShmLayout*>(std::as_const(region_).data())->header.magic.load(std::memory_order_acquire) == 0;
            if (st == OpenStatus::Ok || (st != OpenStatus::NoSegment && !uninitialised)) {
                return st;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return st;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    bool is_open() const noexcept { return layout_ != nullptr; }

    // Bounded wait for the writer's first publish.
    bool wait_ready(std::chrono::milliseconds timeout) const {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (layout_->header.ready.load(std::memory_order_acquire) == 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            cpu_relax();
        }
        return true;
    }

    bool writer_done() const noexcept { return layout_->header.done.load(std::memory_order_acquire) != 0; }

    SnapshotReadStatus read(BookSnapshot& out, uint32_t max_retries = 64,
                            std::chrono::milliseconds dead_timeout = std::chrono::milliseconds{500}) {
        BookSnapshot tmp;
        switch (layout_->snapshot.load(tmp, stats_.seqlock, max_retries, dead_timeout)) {
        case ReadStatus::Retry: return SnapshotReadStatus::Retry;
        case ReadStatus::WriterDead: return SnapshotReadStatus::WriterDead;
        case ReadStatus::Ok: break;
        }
        if (tmp.magic != kSnapshotMagic || tmp.schema_version != kSnapshotVersion) {
            ++stats_.corrupt_header;
            return SnapshotReadStatus::Corrupt;
        }
        if (tmp.writer_timestamp_ns != tmp.writer_timestamp_ns_copy) {
            ++stats_.corrupt_timestamp;
            return SnapshotReadStatus::Corrupt;
        }
        if (tmp.checksum != snapshot_checksum(tmp)) {
            ++stats_.corrupt_checksum;
            return SnapshotReadStatus::Corrupt;
        }
        out = tmp;
        return SnapshotReadStatus::Ok;
    }

    const SnapshotReaderStats& stats() const noexcept { return stats_; }
    const std::string& last_error() const noexcept { return last_error_; }
    const ShmLayout* layout() const noexcept { return layout_; }

private:
    SharedMemoryRegion region_;
    const ShmLayout* layout_ = nullptr;
    SnapshotReaderStats stats_;
    std::string last_error_;
};

} // namespace mde::ipc

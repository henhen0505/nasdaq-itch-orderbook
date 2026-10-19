#pragma once

// Stage 9: the book snapshot that crosses the process boundary, and the
// layout of the shared region that carries it.
//
// Region layout (all offsets fixed by the static_asserts below):
//   [ ShmHeader  (64 B, atomics, written once + flags) ]
//   [ Seqlock<BookSnapshot>  (64 B control + 192 B words) ]
// One region carries ONE symbol (stock_locate in the header); a multi-symbol
// feed would use one region per symbol.
//
// The header is OUTSIDE the seqlock so a reader can reject a garbage / foreign
// / wrong-version segment before it touches the seqlock at all. The magic and
// version are repeated inside BookSnapshot and re-verified on every read.

#include "ipc/seqlock.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>

namespace mde::ipc {

inline constexpr uint32_t kSnapshotMagic = 0x4D444542u; // "MDEB"
inline constexpr uint32_t kSnapshotVersion = 1;
inline constexpr size_t kMaxDepthLevels = 5;

struct alignas(64) BookSnapshot {
    // --- header (set by the writer at every publish; verified by the reader)
    uint32_t magic;
    uint32_t schema_version;
    uint16_t stock_locate;
    uint8_t pad_header[6];

    // --- payload ---
    uint64_t writer_timestamp_ns; // steady_clock ns at publish
    uint64_t sequence_number;     // publish count (1-based) for this region
    uint32_t best_bid_raw;        // 0 if no bid side
    uint32_t best_ask_raw;        // 0 if no ask side
    uint32_t bid_qty_at_best;
    uint32_t ask_qty_at_best;
    uint32_t bid_depth_count; // populated levels, <= kMaxDepthLevels
    uint32_t ask_depth_count;

    struct DepthLevel {
        uint32_t price_raw;
        uint32_t qty;
    };
    DepthLevel bid_levels[kMaxDepthLevels];
    DepthLevel ask_levels[kMaxDepthLevels];

    // --- integrity ---
    uint32_t checksum; // snapshot_checksum() of the whole struct with this field zeroed
    uint8_t pad_tail[4];
    uint64_t writer_timestamp_ns_copy; // must equal writer_timestamp_ns
    uint8_t pad_end[40];               // explicit, so no hidden padding bytes exist
};

static_assert(std::is_trivially_copyable_v<BookSnapshot>);
static_assert(std::is_standard_layout_v<BookSnapshot>);
static_assert(sizeof(BookSnapshot) % 64 == 0, "whole struct on cache-line boundaries");
static_assert(sizeof(BookSnapshot) % 8 == 0);
static_assert(sizeof(BookSnapshot) == 192, "layout audit: header 16 + payload 120 + integrity 16 + pad 40");
static_assert(std::has_unique_object_representations_v<BookSnapshot>,
              "no implicit padding: every byte is a named field, so the word copy and checksum cover real data only");

// 64-bit multiply/xor-fold hash over the 8-byte words of the struct with the
// checksum field treated as zero. NOT a CRC: a cheap integrity check that
// detects a torn copy independently of the sequence counter. A mixed-in
// constant keeps an all-zero struct from hashing to zero.
inline uint32_t snapshot_checksum(const BookSnapshot& s) noexcept {
    BookSnapshot c = s;
    c.checksum = 0;
    uint64_t words[sizeof(BookSnapshot) / 8];
    std::memcpy(words, &c, sizeof(c));
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (uint64_t w : words) {
        h ^= w;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    // murmur3 fmix64 finalizer: every input bit (including the top bits of the
    // last word) avalanches into the 32 bits kept. A plain xor-fold cancels a
    // flip of bit 63 of the last word (caught by ChecksumIsReal... test).
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return static_cast<uint32_t>(h);
}

// Written once by the creator, then only the flags change. Atomics so that
// concurrent flag traffic is race-free; the reader mapping is read-only, so
// the reader never stores into this struct.
struct alignas(64) ShmHeader {
    std::atomic<uint32_t> magic{0};   // stored LAST at init (release); 0 = not initialised
    std::atomic<uint32_t> version{0}; // region schema version
    std::atomic<uint32_t> total_size{0};
    std::atomic<uint32_t> stock_locate{0};
    std::atomic<uint32_t> ready{0}; // 1 once the first snapshot is published (release)
    std::atomic<uint32_t> done{0};  // 1 once the writer has published its last snapshot (release)
    std::atomic<uint32_t> aux{0};   // free-form handshake word for tests (writer-side helper phases)
};
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(ShmHeader) == 64);

struct ShmLayout {
    ShmHeader header;
    Seqlock<BookSnapshot> snapshot;

    // Placement-new a ShmLayout into zero-filled shared memory (the creating
    // process only) and publish the header. `version` is a parameter only so
    // the version-mismatch test can create a "future" region.
    static ShmLayout* init(void* mem, size_t mem_size, uint16_t locate, uint32_t version = kSnapshotVersion) {
        if (mem == nullptr || mem_size < sizeof(ShmLayout) || reinterpret_cast<uintptr_t>(mem) % alignof(ShmLayout) != 0) {
            return nullptr;
        }
        ShmLayout* l = new (mem) ShmLayout();
        l->header.version.store(version, std::memory_order_relaxed);
        l->header.total_size.store(static_cast<uint32_t>(sizeof(ShmLayout)), std::memory_order_relaxed);
        l->header.stock_locate.store(locate, std::memory_order_relaxed);
        l->header.magic.store(kSnapshotMagic, std::memory_order_release); // last
        return l;
    }
};
static_assert(alignof(ShmLayout) == 64);
static_assert(sizeof(ShmLayout) == 64 + 64 + sizeof(BookSnapshot), "region size audit");

} // namespace mde::ipc

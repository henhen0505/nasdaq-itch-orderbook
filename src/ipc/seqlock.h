#pragma once

// Stage 9: single-writer / multi-reader seqlock for a trivially copyable T,
// usable from a shared-memory mapping.
//
// Design:
//  * The payload is stored as std::atomic<uint64_t> words, placement-new'd in
//    place. Writer: relaxed word stores. Reader: relaxed word loads. There is
//    no memcpy and no reinterpret_cast over non-atomic shared memory, so there
//    is no data race (Boehm, "Can Seqlocks Get Along with Programming Language
//    Memory Models?", MSPC 2012; WG21 P1478).
//  * Writer: seq.store(odd, relaxed); fence(release); data stores (relaxed);
//    fence(release); seq.store(even, relaxed). NOT two release stores: a
//    release store does not stop later data stores from moving above it.
//  * Reader: seq1 = seq.load(acquire) (an acquire LOAD, so the data loads
//    cannot be hoisted above it even on ARM); relaxed data loads;
//    fence(acquire); seq2 = seq.load(relaxed); accept iff seq1 == seq2 and
//    seq1 is even. The sequence is uint32_t and compared with != (wrap-safe).
//  * Reader counters live in a caller-owned ReadStats, never in shared memory
//    (the reader mapping is read-only and there can be many readers).
//  * The reader never spins forever: at most max_retries+1 attempts, then
//    Retry, or WriterDead if seq is odd and the heartbeat is older than the
//    timeout.
//
// MDE_SEQLOCK_SEQ_CST (set only by the TSan preset): every atomic operation
// becomes seq_cst and the fences are compiled out, because ThreadSanitizer
// does not model atomic_thread_fence. This build validates the retry logic,
// the counters and the surrounding C++ only. It does NOT validate the fence
// placement of the production path, and must never be described as a
// "TSan-validated seqlock". Fence-placement confidence on x86 comes from the
// stress tests (x86 is TSO, so they cannot expose a missing fence that only
// matters on ARM); ARM correctness rests on the analysis above. No model
// checker (Relacy/CDSChecker/GenMC) and no ARM run was done.

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace mde::ipc {

static_assert(std::atomic<uint32_t>::is_always_lock_free, "cross-process atomics must be lock-free (uint32)");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "cross-process atomics must be lock-free (uint64)");

#if defined(MDE_SEQLOCK_SEQ_CST)
inline constexpr bool kSeqlockSeqCstFallback = true;
#else
inline constexpr bool kSeqlockSeqCstFallback = false;
#endif

// steady_clock as ns. Cross-process validity: CLOCK_MONOTONIC on Linux and
// QueryPerformanceCounter on Windows are system-wide, so two processes on one
// host agree (on a hypervisor with unsynchronised TSCs they might not).
inline int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline void cpu_relax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

enum class ReadStatus { Ok, Retry, WriterDead };

// Reader-local counters. One per reader (thread or process); never shared.
struct ReadStats {
    uint64_t reads_ok = 0;
    uint64_t torn_retries = 0;    // copy finished but seq1 != seq2
    uint64_t odd_retries = 0;     // writer was mid-write when the read started
    uint64_t retry_exhausted = 0; // load() returned Retry
    uint64_t writer_dead = 0;     // load() returned WriterDead
};

template <typename T>
class alignas(64) Seqlock {
    static_assert(std::is_trivially_copyable_v<T>, "Seqlock<T> needs a trivially copyable T");
    static_assert(sizeof(T) % sizeof(uint64_t) == 0,
                  "sizeof(T) must be a multiple of 8 so the word copy covers every byte (pad T explicitly)");
    static_assert(alignof(T) <= 64, "T alignment must not exceed the cache line");

public:
    static constexpr size_t kWords = sizeof(T) / sizeof(uint64_t);

    Seqlock() noexcept : seq_(0), heartbeat_ns_(0) {
        for (auto& w : data_) {
            w.store(0, std::memory_order_relaxed);
        }
    }
    Seqlock(const Seqlock&) = delete;
    Seqlock& operator=(const Seqlock&) = delete;

    // ---- Writer: exactly one thread/process; not safe among writers. -------
    // Wait-free. The heartbeat is stored before the sequence goes odd, so a
    // reader that sees an odd sequence also sees a heartbeat no older than the
    // start of this store (guaranteed by x86 TSO; on weaker hardware a reader
    // could see a slightly stale heartbeat, which the double-check in load()
    // narrows but does not formally exclude).
    void store(const T& value) noexcept {
        uint64_t words[kWords];
        std::memcpy(words, &value, sizeof(T)); // local, non-shared: plain copy is fine
        const uint32_t s = seq_.load(std::memory_order_relaxed);
        assert((s & 1u) == 0 && "overlapping writers, or a previous writer died mid-store");
        heartbeat_ns_.store(static_cast<uint64_t>(steady_now_ns()), std::memory_order_relaxed);
        seq_.store(s + 1u, kSeqOrder);
        if constexpr (!kSeqlockSeqCstFallback) {
            std::atomic_thread_fence(std::memory_order_release);
        }
        for (size_t i = 0; i < kWords; ++i) {
            data_[i].store(words[i], kDataOrder);
        }
        if constexpr (!kSeqlockSeqCstFallback) {
            std::atomic_thread_fence(std::memory_order_release);
        }
        seq_.store(s + 2u, kSeqOrder);
    }

    // FAULT INJECTION ONLY (tests): performs the first half of store() and
    // returns with the sequence left odd, exactly the state a writer killed
    // mid-store leaves behind.
    void begin_store_and_abandon_for_test(const T& value) noexcept {
        uint64_t words[kWords];
        std::memcpy(words, &value, sizeof(T));
        const uint32_t s = seq_.load(std::memory_order_relaxed);
        heartbeat_ns_.store(static_cast<uint64_t>(steady_now_ns()), std::memory_order_relaxed);
        seq_.store(s + 1u, kSeqOrder);
        if constexpr (!kSeqlockSeqCstFallback) {
            std::atomic_thread_fence(std::memory_order_release);
        }
        for (size_t i = 0; i < kWords / 2; ++i) {
            data_[i].store(words[i], kDataOrder);
        }
    }

    // TEST ONLY: positions the sequence (must be even) to exercise uint32 wrap.
    void set_sequence_for_test(uint32_t even_seq) noexcept { seq_.store(even_seq, std::memory_order_relaxed); }

    // ---- Reader: any number of threads/processes; const, writes nothing. ---
    // Copies the value into `out` only on Ok (a torn copy never reaches the
    // caller). At most max_retries+1 attempts. WriterDead iff the sequence is
    // odd, the heartbeat is older than `timeout`, and a second look at the
    // sequence still shows the same odd value.
    ReadStatus load(T& out, ReadStats& stats, uint32_t max_retries = 64,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds{500}) const noexcept {
        for (uint32_t attempt = 0; attempt <= max_retries; ++attempt) {
            // Acquire LOAD of seq1: the data loads
            // below cannot be reordered before it, on any architecture.
            const uint32_t s1 = seq_.load(kSeqLoadFirst);
            if ((s1 & 1u) == 0) {
                uint64_t words[kWords];
                for (size_t i = 0; i < kWords; ++i) {
                    words[i] = data_[i].load(kDataOrder);
                }
                if constexpr (!kSeqlockSeqCstFallback) {
                    // Orders the data loads before the seq2 load.
                    std::atomic_thread_fence(std::memory_order_acquire);
                }
                const uint32_t s2 = seq_.load(kSeqOrder);
                if (s1 == s2) { // != compare, not <: wrap-safe
                    std::memcpy(&out, words, sizeof(T));
                    ++stats.reads_ok;
                    return ReadStatus::Ok;
                }
                ++stats.torn_retries;
            } else {
                ++stats.odd_retries;
            }
            cpu_relax();
        }
        const uint32_t s = seq_.load(kSeqLoadFirst);
        if ((s & 1u) != 0) {
            const int64_t age = steady_now_ns() - static_cast<int64_t>(heartbeat_ns_.load(std::memory_order_relaxed));
            const int64_t limit = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
            if (age > limit && seq_.load(kSeqLoadFirst) == s) {
                ++stats.writer_dead;
                return ReadStatus::WriterDead;
            }
        }
        ++stats.retry_exhausted;
        return ReadStatus::Retry;
    }

    uint32_t sequence() const noexcept { return seq_.load(std::memory_order_acquire); }
    // steady_clock ns at the start of the writer's most recent store().
    int64_t heartbeat_ns() const noexcept {
        return static_cast<int64_t>(heartbeat_ns_.load(std::memory_order_relaxed));
    }

private:
    static constexpr std::memory_order kSeqOrder =
        kSeqlockSeqCstFallback ? std::memory_order_seq_cst : std::memory_order_relaxed;
    static constexpr std::memory_order kDataOrder =
        kSeqlockSeqCstFallback ? std::memory_order_seq_cst : std::memory_order_relaxed;
    static constexpr std::memory_order kSeqLoadFirst =
        kSeqlockSeqCstFallback ? std::memory_order_seq_cst : std::memory_order_acquire;

    alignas(64) std::atomic<uint32_t> seq_;
    std::atomic<uint64_t> heartbeat_ns_;
    alignas(64) std::atomic<uint64_t> data_[kWords];
};

} // namespace mde::ipc

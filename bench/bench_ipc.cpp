// Stage 9 benchmark: shared-memory seqlock snapshot publisher.
//
// Three questions, each with its caveats printed next to the numbers:
//  A. What does publishing cost per message?
//       A1  isolated primitives: Seqlock::store, publish_snapshot (stamp +
//           checksum + store), publish(book) (assemble from the book + the
//           rest). Tight loop, same snapshot, hot caches: a LOWER bound.
//       A2  consumer-thread replay of the real sample, publishing OFF vs ON
//           (cadence 1, one tracked symbol), interleaved repetitions.
//       A3  the SPSC pipeline with the publish hook OFF vs ON (end to end,
//           includes the parser thread, so the delta is noisy).
//  B. How long until a second PROCESS observes a published snapshot?
//       Writer in this process, reader = ipc_reader_helper. Latency =
//       reader's steady_clock after a validated read minus the writer's
//       steady_clock stamp inside the snapshot, recorded once per distinct
//       sequence number the reader happened to see.
//  C. Retry rate (torn + odd-sequence retries per successful read) from B.
//
// Caveats (also copied into docs/performance_log.md): same-host shared
// memory, not network IPC; the reader spins at 100% CPU; no core pinning, no
// isolation, no huge pages; steady_clock is CLOCK_MONOTONIC (Linux) / QPC
// (Windows, 100 ns tick on MSVC) and is only comparable across processes
// because both read the same system-wide clock; WSL2 is a VM, so TSC
// behaviour differs from bare metal.

#include "bench_util.h"
#include "ipc/book_snapshot_shm.h"
#include "ipc/shared_memory.h"
#include "ipc/snapshot_publisher.h"
#include "ipc_test_helpers.h"
#include "parser/binary_reader.h"
#include "parser/itch_parser.h"
#include "pipeline/pipeline.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#ifndef MDE_PROJECT_ROOT
#error "MDE_PROJECT_ROOT must be defined by the build"
#endif
#ifndef MDE_IPC_HELPER_PATH
#error "MDE_IPC_HELPER_PATH must be defined by the build"
#endif

using namespace mde;
using namespace mde::ipc;
using Clock = std::chrono::steady_clock;
using Mode = SharedMemoryRegion::Mode;

namespace {

constexpr const char* kSampleRelativePath = "/data/itch_sample_12302019_100mb.bin";

double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

std::string cpu_model() {
#if defined(_WIN32)
    const char* e = std::getenv("PROCESSOR_IDENTIFIER");
    return e ? e : "unknown";
#else
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("model name", 0) == 0) {
            const auto c = line.find(':');
            return c == std::string::npos ? line : line.substr(c + 2);
        }
    }
    return "unknown";
#endif
}

void print_environment() {
    std::cout << "=== Environment ===\n";
    std::cout << "cpu: " << cpu_model() << "\n";
    std::cout << "hardware_concurrency: " << std::thread::hardware_concurrency() << "\n";
#if defined(_MSC_VER)
    std::cout << "compiler: MSVC " << _MSC_VER << "\n";
#else
    std::cout << "compiler: GCC/Clang " << __VERSION__ << "\n";
#endif
#ifdef NDEBUG
    std::cout << "build: NDEBUG (optimised)\n";
#else
    std::cout << "build: assertions ON (NOT a release build; numbers are not meaningful)\n";
#endif
    std::cout << "seqlock path: " << (kSeqlockSeqCstFallback ? "SEQ_CST FALLBACK (TSan build; numbers not meaningful)" : "fence-based (production)")
              << "\n";
    std::cout << "sizeof(BookSnapshot)=" << sizeof(BookSnapshot) << " sizeof(Seqlock<BookSnapshot>)=" << sizeof(Seqlock<BookSnapshot>)
              << " sizeof(ShmLayout)=" << sizeof(ShmLayout) << "\n\n";
}

struct Region {
    std::string name;
    SharedMemoryRegion region;
    ShmLayout* layout = nullptr;
    explicit Region(const char* tag, uint16_t locate) {
        name = SharedMemoryRegion::make_unique_name(tag);
        region = SharedMemoryRegion(name, sizeof(ShmLayout), Mode::Create);
        if (!region.valid()) {
            throw std::runtime_error("create region: " + region.error());
        }
        layout = ShmLayout::init(region.data(), region.size(), locate);
    }
};

// ---- A1 --------------------------------------------------------------------

template <typename F>
double ns_per_op(size_t iters, F&& f) {
    for (size_t i = 0; i < iters / 10; ++i) { // warm
        f(i);
    }
    const auto t0 = Clock::now();
    for (size_t i = 0; i < iters; ++i) {
        f(i);
    }
    return secs(t0, Clock::now()) * 1e9 / static_cast<double>(iters);
}

void run_isolated(const std::vector<ItchMessage>& msgs, uint16_t locate) {
    std::cout << "=== A1. Isolated publish primitives (tight loop, hot cache; lower bound) ===\n";
    constexpr size_t kIters = 3'000'000;
    constexpr int kReps = 7;
    Region r("bench_a1", locate);
    SnapshotPublisher pub(*r.layout, locate, 1);

    BookManager mgr;
    for (const auto& m : msgs) {
        mgr.process(m);
    }
    const auto* book = mgr.get_book(locate);
    if (book == nullptr) {
        std::cout << "(tracked locate not present in the sample; skipping book-assembly row)\n";
    }

    BookSnapshot base = testing::make_test_snapshot(1, 1);
    std::vector<double> store_ns, stamp_ns, book_ns;
    for (int rep = 0; rep < kReps; ++rep) {
        store_ns.push_back(ns_per_op(kIters, [&](size_t i) {
            base.sequence_number = i;
            r.layout->snapshot.store(base);
        }));
        stamp_ns.push_back(ns_per_op(kIters, [&](size_t i) {
            base.sequence_number = i;
            pub.publish_snapshot(base);
        }));
        if (book != nullptr) {
            book_ns.push_back(ns_per_op(kIters, [&](size_t) { pub.publish(*book); }));
        }
    }
    auto row = [](const char* name, const std::vector<double>& v) {
        if (v.empty()) {
            return;
        }
        const double m = bench::mean(v);
        std::printf("  %-52s mean %7.1f ns  stddev %5.1f  min %7.1f  (n=%zu reps)\n", name, m, bench::sample_stddev(v, m),
                    *std::min_element(v.begin(), v.end()), v.size());
    };
    row("Seqlock::store (24 words, 2 fences, heartbeat)", store_ns);
    row("publish_snapshot (+ clock read + checksum)", stamp_ns);
    row("publish(book) (+ best bid/ask, 2x depth(5))", book_ns);
    std::cout << "\n";
}

// ---- A2 --------------------------------------------------------------------

void run_replay(const std::vector<ItchMessage>& msgs, uint16_t locate) {
    std::cout << "=== A2. Consumer-thread replay of the real sample, publish OFF vs ON ===\n";
    constexpr int kReps = 25;
    constexpr int kDiscard = 3;
    std::vector<double> off, on;
    uint64_t publishes = 0;
    Region r("bench_a2", locate);
    for (int rep = 0; rep < kReps; ++rep) {
        { // OFF
            BookManager mgr;
            const auto t0 = Clock::now();
            for (const auto& m : msgs) {
                mgr.process(m);
            }
            const double s = secs(t0, Clock::now());
            if (rep >= kDiscard) {
                off.push_back(s * 1e9 / static_cast<double>(msgs.size()));
            }
        }
        { // ON (fresh publisher each rep: sequence restarts; the region is reused)
            BookManager mgr;
            SnapshotPublisher pub(*r.layout, locate, 1);
            const auto t0 = Clock::now();
            for (const auto& m : msgs) {
                pub.on_processed(mgr, mgr.process(m));
            }
            const double s = secs(t0, Clock::now());
            publishes = pub.published();
            if (rep >= kDiscard) {
                on.push_back(s * 1e9 / static_cast<double>(msgs.size()));
            }
        }
    }
    const double m_off = bench::mean(off);
    const double m_on = bench::mean(on);
    std::printf("  messages/run: %zu, publishes/run: %llu (symbol locate %u only, cadence 1)\n", msgs.size(),
                static_cast<unsigned long long>(publishes), locate);
    std::printf("  OFF: %7.1f ns/msg  stddev %5.1f  (n=%zu)\n", m_off, bench::sample_stddev(off, m_off), off.size());
    std::printf("  ON : %7.1f ns/msg  stddev %5.1f  (n=%zu)\n", m_on, bench::sample_stddev(on, m_on), on.size());
    std::printf("  delta: %.1f ns per message, %.1f ns per publish (delta * msgs / publishes)\n", m_on - m_off,
                (m_on - m_off) * static_cast<double>(msgs.size()) / static_cast<double>(std::max<uint64_t>(publishes, 1)));
    std::cout << "  (publish cost here includes cache effects of interleaving with real book work)\n\n";
}

// ---- A3 --------------------------------------------------------------------

void run_pipeline(const std::vector<uint8_t>& buffer, uint16_t locate) {
    std::cout << "=== A3. SPSC pipeline, publish hook OFF vs ON (end to end) ===\n";
    constexpr int kReps = 7;
    const MessageSource source = make_buffer_source(buffer);
    std::vector<double> off, on;
    uint64_t messages = 0;
    uint64_t publishes = 0;
    Region r("bench_a3", locate);
    for (int rep = 0; rep < kReps; ++rep) {
        {
            const auto res = run_spsc_pipeline<kDefaultQueueCapacity, BookManager>(source);
            messages = res.stats.messages;
            if (rep > 0) {
                off.push_back(res.stats.elapsed_seconds);
            }
        }
        {
            SnapshotPublisher pub(*r.layout, locate, 1);
            const PostProcessHook<BookManager> hook = [&pub](const BookManager& m, std::optional<uint16_t> mutated) {
                pub.on_processed(m, mutated);
            };
            const auto res = run_spsc_pipeline<kDefaultQueueCapacity, BookManager>(source, nullptr, nullptr, nullptr, &hook);
            publishes = pub.published();
            if (rep > 0) {
                on.push_back(res.stats.elapsed_seconds);
            }
        }
    }
    const double m_off = bench::mean(off);
    const double m_on = bench::mean(on);
    std::printf("  messages/run: %llu, publishes/run: %llu\n", static_cast<unsigned long long>(messages),
                static_cast<unsigned long long>(publishes));
    std::printf("  OFF: mean %.4f s stddev %.4f (n=%zu)   ON: mean %.4f s stddev %.4f (n=%zu)\n", m_off,
                bench::sample_stddev(off, m_off), off.size(), m_on, bench::sample_stddev(on, m_on), on.size());
    std::printf("  delta: %.1f ns per message  (wall time includes the parser thread, which dominates;\n"
                "         a delta inside the stddev is not distinguishable from noise)\n\n",
                (m_on - m_off) / static_cast<double>(messages) * 1e9);
}

// ---- B / C -----------------------------------------------------------------

struct LatRun {
    std::string label;
    uint64_t published = 0;
    std::map<std::string, std::string> kv;
    int exit_code = -1;
};

LatRun run_latency(const char* label, uint64_t count, uint64_t interval_ns) {
    Region r("bench_b", 1);
    SnapshotPublisher pub(*r.layout, 1, 1);
    BookSnapshot first = testing::make_test_snapshot(1, 1);
    pub.publish_snapshot(first);

    testing::ChildProcess kid = testing::spawn_helper(
        MDE_IPC_HELPER_PATH, {"--name", r.name, "--max-ms", "4500", "--attach-ms", "3000"});
    LatRun out;
    out.label = label;
    if (!kid.wait_for_output("ATTACHED")) {
        std::cerr << "[FAIL] reader did not attach: " << kid.read_output() << "\n";
        return out;
    }
    uint64_t next = static_cast<uint64_t>(steady_now_ns());
    for (uint64_t seq = 2; seq <= count; ++seq) {
        if (interval_ns != 0) {
            next += interval_ns;
            while (static_cast<uint64_t>(steady_now_ns()) < next) {
                cpu_relax();
            }
        }
        BookSnapshot s = testing::make_test_snapshot(1, seq);
        pub.publish_snapshot(s);
    }
    pub.finish();
    out.published = count;
    const auto wr = kid.wait();
    out.exit_code = wr.timed_out ? -2 : wr.exit_code;
    out.kv = testing::parse_kv(kid.read_output());
    return out;
}

void run_cross_process() {
    std::cout << "=== B/C. Cross-process observation latency and retry rate ===\n";
    std::cout << "  writer: this process; reader: ipc_reader_helper (spin loop, 100% CPU, unpinned)\n";
    struct Cfg {
        const char* label;
        uint64_t count;
        uint64_t interval_ns;
    };
    const Cfg cfgs[] = {{"paced 100us", 20000, 100000}, {"paced 10us", 100000, 10000}, {"paced 1us", 200000, 1000},
                        {"unpaced (max rate)", 500000, 0}};
    std::printf("  %-20s %9s %9s %8s %9s %9s %9s %9s %10s\n", "writer pace", "published", "seen", "seen%", "p50 ns", "p99 ns",
                "max ns", "clamped", "retry/read");
    for (const auto& c : cfgs) {
        const LatRun l = run_latency(c.label, c.count, c.interval_ns);
        if (l.exit_code != 0) {
            std::printf("  %-20s FAILED (exit %d)\n", c.label, l.exit_code);
            continue;
        }
        auto u = [&](const char* k) { return testing::kv_u64(l.kv, k); };
        const double reads = static_cast<double>(u("reads_ok"));
        const double retries = static_cast<double>(u("torn_retries") + u("odd_retries") + u("retry_exhausted"));
        std::printf("  %-20s %9llu %9llu %7.1f%% %9llu %9llu %9llu %9llu %10.4f\n", c.label,
                    static_cast<unsigned long long>(l.published), static_cast<unsigned long long>(u("distinct_seqs")),
                    100.0 * static_cast<double>(u("distinct_seqs")) / static_cast<double>(l.published),
                    static_cast<unsigned long long>(u("lat_p50_ns")), static_cast<unsigned long long>(u("lat_p99_ns")),
                    static_cast<unsigned long long>(u("lat_max_ns")), static_cast<unsigned long long>(u("lat_clamped")),
                    reads > 0 ? retries / reads : 0.0);
        std::printf("      reads_ok=%llu torn=%llu odd=%llu exhausted=%llu corrupt=%llu regress=%llu\n",
                    static_cast<unsigned long long>(u("reads_ok")), static_cast<unsigned long long>(u("torn_retries")),
                    static_cast<unsigned long long>(u("odd_retries")), static_cast<unsigned long long>(u("retry_exhausted")),
                    static_cast<unsigned long long>(u("corrupt")), static_cast<unsigned long long>(u("seq_regressions")));
    }
    std::cout << "  'seen' = distinct sequence numbers the reader observed; a reader faster than the writer sees\n"
                 "  every one, a slower one skips (latest-value semantics). Latency is per SEEN snapshot. A clamped\n"
                 "  sample is a non-positive cross-process delta (clock disagreement), recorded as 1 ns.\n\n";
}

} // namespace

int main() {
    try {
        print_environment();
        const std::string path = std::string(MDE_PROJECT_ROOT) + kSampleRelativePath;
        if (!std::filesystem::exists(path)) {
            std::cerr << "[FAIL] sample file not found: " << path << "\n";
            return 1;
        }
        const uintmax_t size_bytes = std::filesystem::file_size(path);
        std::vector<uint8_t> buffer(static_cast<size_t>(size_bytes));
        {
            std::ifstream f(path, std::ios::binary);
            if (!f.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size_bytes))) {
                std::cerr << "[FAIL] could not read " << path << "\n";
                return 1;
            }
        }
        std::vector<ItchMessage> msgs;
        msgs.reserve(60000);
        try {
            parse_buffer(buffer.data(), buffer.size(), [&](const ItchMessage& m) { msgs.push_back(m); });
        } catch (const BufferUnderrunError&) {
            // truncated capture: expected
        }
        // Busiest symbol = the one tracked by the publisher.
        std::map<uint16_t, uint64_t> per_locate;
        {
            BookManager mgr;
            for (const auto& m : msgs) {
                if (auto loc = mgr.process(m)) {
                    ++per_locate[*loc];
                }
            }
        }
        uint16_t locate = 0;
        uint64_t best = 0;
        for (const auto& kv : per_locate) {
            if (kv.second > best) {
                best = kv.second;
                locate = kv.first;
            }
        }
        std::cout << "sample: " << msgs.size() << " messages; tracked symbol locate=" << locate << " ("
                  << best << " book-mutating messages)\n\n";

        run_isolated(msgs, locate);
        run_replay(msgs, locate);
        run_pipeline(buffer, locate);
        run_cross_process();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

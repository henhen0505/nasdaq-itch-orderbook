// Stage 8b benchmark: per-message latency histogram, clock-read cost, observer
// effect and jitter report over the real ITCH sample. No database.
//
// WHAT IS MEASURED (two histograms):
//  1. end-to-end: (consumer steady_clock after BookManager::process()) -
//     (producer steady_clock taken after parse, before the first push
//     attempt) = queue wait + processing in a CLOSED-LOOP replay.
//  2. service time: consumer clock before process() -> after process(), all on
//     the consumer thread; excludes queue wait. Two clock reads bracket a
//     sub-microsecond op, so values near the clock cost are not meaningful, and
//     on MSVC (100 ns tick) it is unusable.
// Neither is response time under a fixed arrival rate:
// coordinated omission does not apply because the producer is
// backpressure-limited, not rate-limited, and the numbers do not predict
// latency under a rate-driven live feed.
//
// COMPARABILITY: the instrumented queue slot is TimestampedMessage
// (ItchMessage + int64), larger than the ItchMessage slot used by Stages
// 6/7/8a. Instrumented throughput is therefore NOT comparable with those
// stages; the observer-effect table compares like with like within this run.
//
// ENVIRONMENT: no CPU pinning (default). Tail percentiles on an unpinned
// virtualised host include OS / hypervisor scheduling noise and queue-wait; see the caveats printed at the end.
//
// Thread affinity is deliberately not implemented (not trivial without
// touching the pipeline internals); everything runs unpinned.

#include "bench_util.h"
#include "pipeline/latency_histogram.h"
#include "pipeline/pipeline.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#ifndef MDE_PROJECT_ROOT
#error "MDE_PROJECT_ROOT must be defined by the build -- see CMakeLists.txt"
#endif

using namespace mde;

namespace {

constexpr size_t kRuns = 3;
constexpr const char* kSampleRelativePath = "/data/itch_sample_12302019_100mb.bin";
constexpr size_t kClockSamples = 5'000'000;     // back-to-back pairs for the histogram
constexpr size_t kClockLoopCalls = 10'000'000;  // tight-loop average
constexpr uint64_t kOutlierMultiples[] = {10, 100}; // N in "count above N x p50"

void print_row(const char* label, const LatencyHistogram& h) {
    std::cout << "  " << std::left << std::setw(14) << label << std::right << " n=" << std::setw(9) << h.total_count()
              << " p50=" << std::setw(7) << h.percentile(50) << " p99=" << std::setw(7) << h.percentile(99)
              << " p99.9=" << std::setw(8) << h.percentile(99.9) << " max=" << std::setw(10) << h.max()
              << " stddev=" << std::fixed << std::setprecision(1) << std::setw(10) << h.stddev() << std::defaultfloat
              << " (ns)\n";
}

} // namespace

int main() {
    try {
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
        const MessageSource source = make_buffer_source(buffer);

        std::cout << "=== Stage 8b latency benchmark ===\n";
        std::cout << "Measurement: per-message SERVICE TIME in a closed-loop replay (producer timestamp after parse ->\n"
                     "consumer timestamp after process()), including queue transit and any full-queue wait.\n"
                     "NOT response time under a fixed arrival rate. Coordinated omission is not applicable (producer is\n"
                     "backpressure-limited, not rate-limited); results do not predict latency under a rate-driven feed.\n";
        std::cout << "Unpinned threads on a virtualised host; no determinism claim is made (see caveats at the end).\n";
        std::cout << "sizeof(ItchMessage)=" << sizeof(ItchMessage) << " sizeof(TimestampedMessage)="
                  << sizeof(TimestampedMessage) << " bytes; queue capacity=" << kDefaultQueueCapacity
                  << " slots (instrumented throughput NOT comparable with Stage 6/7/8a numbers)\n";
        std::cout << "hardware_concurrency=" << std::thread::hardware_concurrency() << "\n\n";

        // ---- 1. Clock read cost ------------------------------------------------
        std::cout << "--- Clock read cost (steady_clock::now) ---\n";
        auto clock_hist = std::make_unique<LatencyHistogram>();
        for (size_t i = 0; i < kClockSamples; ++i) {
            const int64_t a = detail::steady_now_ns();
            const int64_t b = detail::steady_now_ns();
            clock_hist->record(b - a);
        }
        const auto t0 = std::chrono::steady_clock::now();
        int64_t sink = 0;
        for (size_t i = 0; i < kClockLoopCalls; ++i) {
            sink += detail::steady_now_ns();
        }
        const std::chrono::duration<double> loop_s = std::chrono::steady_clock::now() - t0;
        std::cout << "  tight loop: " << kClockLoopCalls << " calls, " << loop_s.count() / kClockLoopCalls * 1e9
                  << " ns/call (sink=" << (sink & 1) << ")\n";
        std::cout << "  back-to-back delta histogram (" << kClockSamples << " pairs; delta spans roughly one read):\n";
        clock_hist->report(std::cout);
        const uint64_t clock_median = clock_hist->percentile(50);
        std::cout << "  median clock overhead used for annotation: " << clock_median << " ns\n\n";

        // ---- 2. Observer effect + 3. latency distribution ---------------------------
        const PipelineResult oracle = run_single_threaded(source); // untimed; also warms the buffer
        (void)run_spsc_pipeline<kDefaultQueueCapacity>(source);    // untimed warmups for both variants
        (void)run_latency_pipeline<kDefaultQueueCapacity>(source);

        std::vector<double> plain_s;
        std::vector<double> instr_s;
        std::vector<LatencyResult> lat_runs;
        lat_runs.reserve(kRuns);
        // Alternate U,I,U,I,U,I so slow drift hits both variants alike.
        for (size_t i = 0; i < kRuns; ++i) {
            PipelineResult u = run_spsc_pipeline<kDefaultQueueCapacity>(source);
            LatencyResult l = run_latency_pipeline<kDefaultQueueCapacity>(source);
            for (const char* which : {"uninstrumented", "instrumented"}) {
                const bool is_u = which[0] == 'u';
                const PipelineStats& st = is_u ? u.stats : l.stats;
                const std::string diff = is_u ? compare_books(oracle.books, u.books) : compare_books(oracle.books, l.books);
                if (st.messages != oracle.stats.messages || !diff.empty() || st.elapsed_seconds <= 0.0) {
                    std::cerr << "[FAIL] " << which << " run " << (i + 1) << ": messages=" << st.messages
                              << " oracle mismatch: " << diff << "\n";
                    return 1;
                }
            }
            if (l.histogram.total_count() != l.stats.messages || l.service_histogram.total_count() != l.stats.messages) {
                std::cerr << "[FAIL] histogram count " << l.histogram.total_count() << " != messages\n";
                return 1;
            }
            plain_s.push_back(u.stats.elapsed_seconds);
            instr_s.push_back(l.stats.elapsed_seconds);
            lat_runs.push_back(std::move(l));
        }
        std::cout << std::fixed << std::setprecision(4);
        const double n = static_cast<double>(oracle.stats.messages);
        const double mu = bench::mean(plain_s);
        const double mi = bench::mean(instr_s);
        std::cout << "--- Observer effect (" << kRuns << " runs each, alternating, same data, oracle equality held on all "
                  << 2 * kRuns << " runs) ---\n";
        std::cout << "  uninstrumented (ItchMessage slot):       mean=" << mu << "s stddev=" << bench::sample_stddev(plain_s, mu)
                  << "s  " << n / mu << " msg/s\n";
        std::cout << "  instrumented (TimestampedMessage slot): mean=" << mi << "s stddev=" << bench::sample_stddev(instr_s, mi)
                  << "s  " << n / mi << " msg/s\n";
        std::cout << "  delta = " << (mi - mu) / mu * 100.0 << " % of uninstrumented mean time ("
                  << (mi - mu) / n * 1e9 << " ns/message); includes clock reads, record() and the larger slot\n";
        for (size_t i = 0; i < kRuns; ++i) {
            std::cout << "  run " << i + 1 << ": uninstrumented " << plain_s[i] << "s, instrumented " << instr_s[i] << "s\n";
        }

        std::cout << "\n--- Latency per run: end-to-end (queue wait + processing), RAW (clock overhead NOT subtracted) ---\n";
        for (size_t i = 0; i < kRuns; ++i) {
            const std::string label = "run " + std::to_string(i + 1);
            print_row(label.c_str(), lat_runs[i].histogram);
        }
        std::cout << "  (median back-to-back clock delta = " << clock_median
                  << " ns; the measured interval contains parts of two clock reads, so p50 minus ~"
                  << clock_median << " ns is only an indication of the cost without the probe; raw values above are the reported numbers)\n";

        std::cout << "\n--- Latency per run: service time (consumer dequeue -> book updated), RAW ---\n";
        for (size_t i = 0; i < kRuns; ++i) {
            const std::string label = "run " + std::to_string(i + 1);
            print_row(label.c_str(), lat_runs[i].service_histogram);
            std::cout << "                 clamped(<=0 -> 1ns)=" << lat_runs[i].service_histogram.clamped_count()
                      << " overflow(>100ms)=" << lat_runs[i].service_histogram.overflow_count()
                      << " | end-to-end clamped=" << lat_runs[i].histogram.clamped_count()
                      << " overflow=" << lat_runs[i].histogram.overflow_count() << "\n";
        }
        std::cout << "  measured clock overhead (median back-to-back delta) = " << clock_median << " ns, tight-loop "
                  << std::fixed << std::setprecision(1) << loop_s.count() / kClockLoopCalls * 1e9 << std::defaultfloat
                  << " ns/call. Two reads bracket process(), so service-time\n"
                  << "  values near that cost are NOT meaningful; only values well above it carry information.\n";
#if defined(_MSC_VER) && !defined(__clang__)
        std::cout << "  MSVC: steady_clock ticks at 100 ns, so service time is UNUSABLE here (most samples are 0 and clamped to\n"
                     "  1 ns, the rest are multiples of 100 ns). Use the WSL/GCC build for service time.\n";
#endif
        std::cout << "  Service time excludes queue wait by construction; it is measured entirely on the consumer thread.\n";

        std::cout << "\n--- Jitter report (every run; unpinned) ---\n";
        for (size_t i = 0; i < kRuns; ++i) {
            const LatencyHistogram& h = lat_runs[i].histogram;
            std::cout << " run " << i + 1 << " (empty_polls=" << lat_runs[i].stats.empty_polls
                      << " full_spins=" << lat_runs[i].stats.full_spins << " max_occupancy="
                      << lat_runs[i].stats.max_occupancy << "):\n";
            h.report(std::cout);
            const uint64_t p50 = h.percentile(50);
            for (uint64_t mult : kOutlierMultiples) {
                const uint64_t thr = std::min<uint64_t>(p50 * mult, LatencyHistogram::kMaxTrackable - 1);
                std::cout << "  count above " << mult << " x p50 (" << p50 * mult << " ns, bucket-resolution lower bound): "
                          << h.count_above(thr) << " of " << h.total_count() << "\n";
            }
        }
        // Diagnostic: if the tail is queue wait (full queue under backpressure) rather than OS noise, it
        // should scale with queue capacity. One run per capacity, informational only.
        std::cout << "\n--- Queue-capacity sensitivity (1 run each, same data, oracle checked) ---\n";
        auto capacity_run = [&](const char* label, LatencyResult&& r) {
            if (r.stats.messages != oracle.stats.messages || !compare_books(oracle.books, r.books).empty()) {
                std::cerr << "[FAIL] capacity run " << label << " mismatch\n";
                std::exit(1);
            }
            print_row(label, r.histogram);
            std::cout << "                 (end-to-end above; service time below)\n";
            print_row("  service", r.service_histogram);
            std::cout << "                 max_occupancy=" << r.stats.max_occupancy << " full_spins=" << r.stats.full_spins
                      << "\n";
        };
        capacity_run("cap=64", run_latency_pipeline<64>(source));
        capacity_run("cap=4096", run_latency_pipeline<4096>(source));
        capacity_run("cap=65536", run_latency_pipeline<65536>(source));

        std::cout << "\nCaveats: the latency here is the delay from producer stamp to book update, so a message that waits\n"
                     "in a deep queue is charged for the wait. Tail values therefore reflect queue depth (set by capacity\n"
                     "and by any stall of either thread) as much as process() cost; the capacity table shows the tail\n"
                     "moving with capacity. Thread stalls are consistent with scheduler/hypervisor preemption on an\n"
                     "unpinned WSL2 guest, but that cause was not isolated here. Do not read the lowest max across runs\n"
                     "as the 'real' bound. No deterministic-latency claim is made.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

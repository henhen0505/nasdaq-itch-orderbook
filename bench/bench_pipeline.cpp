// Stage 6 benchmark: single-threaded vs. SPSC-ring pipeline vs. mutex+condvar
// pipeline over the real ITCH sample, no database.
//
// Expectation stated up front: single-threaded will most likely win. The
// parser is the bottleneck and the order book adds almost nothing, so a
// second thread has nothing to overlap with; what this measures is the
// per-message cost of the thread handoff, not an optimization.
//
// Method: the file is read into memory once, outside every timer, and each
// run parses that buffer (so file I/O is excluded from all three variants).
// For the threaded variants both threads are created before the timer and
// wait on an atomic start flag; the timer starts after both have arrived and
// the flag is released (see run_*_pipeline in src/pipeline/pipeline.h).
// 3 runs per variant, mean + sample stddev. After every run the book
// state is compared against the single-threaded oracle.

#include "bench_util.h"
#include "pipeline/pipeline.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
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

struct Series {
    std::string name;
    std::vector<double> seconds;
    std::vector<PipelineStats> stats;
};

void print_series(const Series& s, double file_mb) {
    const double m = bench::mean(s.seconds);
    const double sd = bench::sample_stddev(s.seconds, m);
    const size_t msgs = s.stats.front().messages;
    std::cout << s.name << ": mean=" << m << "s stddev=" << sd << "s runs=" << s.seconds.size() << "\n";
    std::cout << "  " << file_mb / m << " MB/sec, " << static_cast<double>(msgs) / m << " messages/sec ("
              << msgs << " messages retained per run)\n";
    for (size_t i = 0; i < s.seconds.size(); ++i) {
        const PipelineStats& st = s.stats[i];
        std::cout << "  run " << (i + 1) << ": " << s.seconds[i] << "s  max_occupancy=" << st.max_occupancy
                  << " empty_polls=" << st.empty_polls << " full_spins=" << st.full_spins << "\n";
    }
}

template <typename RunFn>
bool run_series(Series& series, const PipelineResult& oracle, RunFn&& run) {
    for (size_t i = 0; i < kRuns; ++i) {
        PipelineResult r = run();
        if (r.stats.elapsed_seconds <= 0.0) {
            std::cerr << "[FAIL] " << series.name << ": non-positive elapsed time\n";
            return false;
        }
        if (r.stats.messages != oracle.stats.messages) {
            std::cerr << "[FAIL] " << series.name << ": message count " << r.stats.messages << " != "
                      << oracle.stats.messages << "\n";
            return false;
        }
        const std::string diff = compare_books(oracle.books, r.books);
        if (!diff.empty()) {
            std::cerr << "[FAIL] " << series.name << ": oracle mismatch: " << diff << "\n";
            return false;
        }
        series.seconds.push_back(r.stats.elapsed_seconds);
        series.stats.push_back(r.stats);
    }
    return true;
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
        const double file_mb = static_cast<double>(size_bytes) / (1000.0 * 1000.0);

        std::vector<uint8_t> buffer(static_cast<size_t>(size_bytes));
        {
            std::ifstream f(path, std::ios::binary);
            if (!f.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size_bytes))) {
                std::cerr << "[FAIL] could not read " << path << "\n";
                return 1;
            }
        }
        const MessageSource source = make_buffer_source(buffer);

        std::cout << "Sample file: " << path << " (" << size_bytes << " bytes, " << file_mb << " MB)\n";
        std::cout << "sizeof(ItchMessage) = " << sizeof(ItchMessage) << " bytes\n";
        std::cout << "queue capacity = " << kDefaultQueueCapacity << " messages (both queues)\n";
        std::cout << "hardware_concurrency = " << std::thread::hardware_concurrency() << "\n\n";

        // Untimed oracle run (also warms the page cache for the buffer).
        const PipelineResult oracle = run_single_threaded(source);
        if (!oracle.stats.truncated) {
            std::cout << "note: sample did not end in a truncated frame\n";
        }

        Series single{"single_threaded", {}, {}};
        Series spsc{"spsc_pipeline", {}, {}};
        Series mtx{"mutex_pipeline", {}, {}};

        if (!run_series(single, oracle, [&] { return run_single_threaded(source); })) {
            return 1;
        }
        if (!run_series(spsc, oracle, [&] { return run_spsc_pipeline<kDefaultQueueCapacity>(source); })) {
            return 1;
        }
        if (!run_series(mtx, oracle, [&] { return run_mutex_pipeline(source, kDefaultQueueCapacity); })) {
            return 1;
        }

        std::cout << "=== Results ===\n";
        print_series(single, file_mb);
        print_series(spsc, file_mb);
        print_series(mtx, file_mb);

        const double ms = bench::mean(single.seconds);
        const double mp = bench::mean(spsc.seconds);
        const double mm = bench::mean(mtx.seconds);
        const double n = static_cast<double>(oracle.stats.messages);
        std::cout << "\nHandoff cost vs single-threaded (mean wall time delta / messages):\n";
        std::cout << "  spsc:  " << (mp - ms) << "s total, " << (mp - ms) / n * 1e9 << " ns/message\n";
        std::cout << "  mutex: " << (mm - ms) << "s total, " << (mm - ms) / n * 1e9 << " ns/message\n";
        std::cout << "Oracle equality (6 fields per stock_locate) held for all " << 3 * kRuns << " runs.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

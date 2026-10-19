// Stage 7 benchmark: StdPolicy (std::list nodes) vs PoolPolicy (intrusive list
// over OrderPool), each single-threaded and through the SPSC pipeline, over
// the real ITCH sample. No database.
//
// Headline metric is the heap-allocation count (a discrete integer measured
// by the global operator new hook in alloc_counter.cpp), not throughput; at
// 55,748 messages each run is tens of milliseconds and throughput deltas
// under the run-to-run noise are not claimable.
//
// The hook counts EVERY operator new call in the timed region (parser,
// std::function, thread/queue setup, book maps, index nodes), not just book
// nodes, and counts all threads. The Std-vs-Pool difference is what the pool
// removes. Note 46,842 is the number of book-MUTATING messages in the
// sample, not an allocation count. The pool's own counters are a cross-check.
//
// The 65,536-slot default pool assumes the parser ticker allowlist is active
// (5 symbols, one shared pool per BookManager); growth_count() must be 0.
//
// Method: file read into memory once, outside every timer. 3 runs per
// variant, mean + sample stddev. After every run the book state is compared
// (6 fields per stock_locate) against an untimed StdPolicy single-threaded
// oracle.

#include "bench_util.h"
#include "pipeline/pipeline.h"

#ifdef MDE_ALLOC_COUNTER_ENABLED
#include "alloc_counter.h"
#endif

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

struct Run {
    double seconds = 0.0;
    size_t messages = 0;
    uint64_t news = 0; // global operator new calls (0 if unavailable)
    bool has_pool = false;
    uint64_t pool_alloc = 0, pool_free = 0, pool_growth = 0, pool_peak = 0;
    bool has_diag = false;
    uint64_t index_growth = 0, pmr_overflow = 0, pmr_chunk_bytes = 0; // Stage 8a
};

struct Series {
    std::string name;
    std::vector<Run> runs;
};

uint64_t news_now() {
#ifdef MDE_ALLOC_COUNTER_ENABLED
    return alloc_counter::count();
#else
    return 0;
#endif
}

template <typename ResultT, typename RunFn>
bool run_series(Series& series, const StdPipelineResult& oracle, RunFn&& run) {
    for (size_t i = 0; i < kRuns; ++i) {
        const uint64_t before = news_now();
        ResultT r = run();
        const uint64_t after = news_now();
        Run out;
        out.seconds = r.stats.elapsed_seconds;
        out.messages = r.stats.messages;
        out.news = after - before;
        if (const OrderPool* p = r.books.pool()) {
            out.has_pool = true;
            out.pool_alloc = p->alloc_count();
            out.pool_free = p->free_count();
            out.pool_growth = p->growth_count();
            out.pool_peak = p->peak_live();
            if (p->growth_count() != 0) {
                std::cerr << "[FAIL] " << series.name << ": pool grew after startup (growth_count="
                          << p->growth_count() << ")\n";
                return false;
            }
        }
        if (const auto d = r.books.alloc_diagnostics()) {
            out.has_diag = true;
            out.index_growth = d->index_growth;
            out.pmr_overflow = d->pmr_overflow_allocs;
            out.pmr_chunk_bytes = d->pmr_chunk_bytes;
            if (d->index_growth != 0 || d->pmr_overflow_allocs != 0) {
                std::cerr << "[FAIL] " << series.name << ": index_growth=" << d->index_growth
                          << " pmr_overflow_allocs=" << d->pmr_overflow_allocs << "\n";
                return false;
            }
        }
        if (out.seconds <= 0.0 || out.messages != oracle.stats.messages) {
            std::cerr << "[FAIL] " << series.name << ": bad elapsed or message count\n";
            return false;
        }
        const std::string diff = compare_books(oracle.books, r.books);
        if (!diff.empty()) {
            std::cerr << "[FAIL] " << series.name << ": oracle mismatch: " << diff << "\n";
            return false;
        }
        series.runs.push_back(out);
    }
    return true;
}

void print_series(const Series& s) {
    std::vector<double> secs;
    for (const Run& r : s.runs) {
        secs.push_back(r.seconds);
    }
    const double m = bench::mean(secs);
    const double sd = bench::sample_stddev(secs, m);
    const size_t msgs = s.runs.front().messages;
    std::cout << s.name << ": mean=" << m << "s stddev=" << sd << "s (" << 100.0 * sd / m << "% of mean) "
              << static_cast<double>(msgs) / m << " msg/s (" << msgs << " msgs)\n";
    for (size_t i = 0; i < s.runs.size(); ++i) {
        const Run& r = s.runs[i];
        std::cout << "  run " << (i + 1) << ": " << r.seconds << "s";
#ifdef MDE_ALLOC_COUNTER_ENABLED
        std::cout << "  operator_new=" << r.news;
#else
        std::cout << "  operator_new=unavailable";
#endif
        if (r.has_pool) {
            std::cout << "  pool: alloc=" << r.pool_alloc << " free=" << r.pool_free
                      << " growth=" << r.pool_growth << " peak_live=" << r.pool_peak;
        }
        if (r.has_diag) {
            std::cout << "  index_growth=" << r.index_growth << " pmr_overflow=" << r.pmr_overflow
                      << " pmr_chunk_bytes=" << r.pmr_chunk_bytes;
        }
        std::cout << "\n";
    }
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

        std::cout << "Sample file: " << path << " (" << size_bytes << " bytes)\n";
        std::cout << "pool default capacity = " << OrderPool::kDefaultCapacity << " slots, sizeof(PoolOrder) = "
                  << sizeof(PoolOrder) << ", sizeof(Order) = " << sizeof(Order) << "\n";
        std::cout << "queue capacity = " << kDefaultQueueCapacity << "\n";
#ifndef MDE_ALLOC_COUNTER_ENABLED
        std::cout << "allocation counting unavailable under sanitizer\n";
#endif
        std::cout << "\n";

        const StdPipelineResult oracle = run_single_threaded<StdBookManager>(source); // untimed

        Series std_single{"std_single", {}};
        Series pool_single{"pool_single", {}};
        Series std_spsc{"std_spsc", {}};
        Series pool_spsc{"pool_spsc", {}};

        if (!run_series<StdPipelineResult>(std_single, oracle,
                                           [&] { return run_single_threaded<StdBookManager>(source); }) ||
            !run_series<PipelineResult>(pool_single, oracle,
                                        [&] { return run_single_threaded<BookManager>(source); }) ||
            !run_series<StdPipelineResult>(std_spsc, oracle,
                                           [&] {
                                               return run_spsc_pipeline<kDefaultQueueCapacity, StdBookManager>(
                                                   source);
                                           }) ||
            !run_series<PipelineResult>(pool_spsc, oracle, [&] {
                return run_spsc_pipeline<kDefaultQueueCapacity, BookManager>(source);
            })) {
            return 1;
        }

        std::cout << "=== Results ===\n";
        print_series(std_single);
        print_series(pool_single);
        print_series(std_spsc);
        print_series(pool_spsc);
        std::cout << "\nOracle equality (6 fields per stock_locate) held for all " << 4 * kRuns << " runs.\n";
        std::cout << "Pool growth_count() == 0, FlatOrderMap growth == 0, PMR overflow == 0 on all pool runs.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

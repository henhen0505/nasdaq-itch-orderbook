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
//
// `--scale` mode (method in bench/results/scale_preregistration.md)
// asks the same question with a wider ticker filter so the book thread has real
// work: see the CLI block below. With no arguments the Stage 6 benchmark above
// runs unchanged.

#include "bench_util.h"
#include "pipeline/pipeline.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif
#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif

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

// ---- --scale mode ----------------------------------------------------------
//
// bench_pipeline --scale --tickers fixed5|top:N|all --manager std|pool
//     [--blocks 10] [--seed S] [--invocation ID] [--platform wsl|msvc]
//     [--csv PATH] [--variants single,spsc[,mutex]] [--pilot] [--max-rss-gb 5]
//
// One process = one cell (manager x ticker filter). Every run_* call, the
// oracle included, is made from a freshly spawned and joined std::thread; the
// timers stay inside run_* (and inside parse_only/book_only/fn_probe, which
// time their own loop), so thread-spawn cost is excluded for every variant.

namespace scale {

constexpr size_t kPooledBookLimit = 256; // BookManager throws beyond this

struct Args {
    std::string tickers = "fixed5";
    std::string manager = "std";
    size_t blocks = 10;
    uint64_t seed = 1;
    std::string invocation = "0";
    std::string platform =
#ifdef _WIN32
        "msvc";
#else
        "wsl";
#endif
    std::string csv;
    std::vector<std::string> variants = {"single", "spsc"};
    bool pilot = false;
    double max_rss_gb = 5.0;
    // parsed from `tickers`
    bool all = false;
    bool fixed5 = false;
    size_t top_n = 0;
};

std::vector<std::string> split_commas(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) {
        out.push_back(item);
    }
    return out;
}

uint64_t parse_uint(const std::string& flag, const std::string& v) {
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos || v.size() > 18) {
        throw std::invalid_argument(flag + ": expected a non-negative integer, got '" + v + "'");
    }
    return std::stoull(v);
}

Args parse_args(int argc, char** argv) {
    Args a;
    bool have_scale = false;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                throw std::invalid_argument(flag + ": missing value");
            }
            return argv[++i];
        };
        if (flag == "--scale") {
            have_scale = true;
        } else if (flag == "--tickers") {
            a.tickers = value();
        } else if (flag == "--manager") {
            a.manager = value();
        } else if (flag == "--blocks") {
            a.blocks = static_cast<size_t>(parse_uint(flag, value()));
        } else if (flag == "--seed") {
            a.seed = parse_uint(flag, value());
        } else if (flag == "--invocation") {
            a.invocation = value();
        } else if (flag == "--platform") {
            a.platform = value();
        } else if (flag == "--csv") {
            a.csv = value();
        } else if (flag == "--variants") {
            a.variants = split_commas(value());
        } else if (flag == "--pilot") {
            a.pilot = true;
        } else if (flag == "--max-rss-gb") {
            a.max_rss_gb = std::stod(value());
        } else {
            throw std::invalid_argument("unknown argument '" + flag + "'");
        }
    }
    if (!have_scale) {
        throw std::invalid_argument("arguments given without --scale");
    }
    if (a.manager != "std" && a.manager != "pool") {
        throw std::invalid_argument("--manager must be std or pool");
    }
    if (a.platform != "wsl" && a.platform != "msvc") {
        throw std::invalid_argument("--platform must be wsl or msvc");
    }
    if (a.blocks < 1) {
        throw std::invalid_argument("--blocks must be >= 1");
    }
    if (!(a.max_rss_gb > 0.0)) {
        throw std::invalid_argument("--max-rss-gb must be > 0");
    }
    if (a.invocation.find(',') != std::string::npos) {
        throw std::invalid_argument("--invocation must not contain commas (CSV field)");
    }
    if (a.variants.empty()) {
        throw std::invalid_argument("--variants is empty");
    }
    for (const auto& v : a.variants) {
        if (v != "single" && v != "spsc" && v != "mutex") {
            throw std::invalid_argument("unknown variant '" + v + "' (single, spsc, mutex)");
        }
    }
    if (a.tickers == "all") {
        a.all = true;
    } else if (a.tickers == "fixed5") {
        a.fixed5 = true;
    } else if (a.tickers.rfind("top:", 0) == 0) {
        a.top_n = static_cast<size_t>(parse_uint("--tickers top:N", a.tickers.substr(4)));
        if (a.top_n == 0) {
            throw std::invalid_argument("--tickers top:0 selects nothing");
        }
    } else {
        throw std::invalid_argument("--tickers must be fixed5, top:N or all");
    }
    const bool pooled = a.manager == "pool";
    if (pooled && (a.all || a.top_n > kPooledBookLimit)) {
        throw std::invalid_argument(
            "--manager pool is limited to 256 books (BookManager guard): use fixed5 or top:N with N <= 256");
    }
    if (!pooled && std::find(a.variants.begin(), a.variants.end(), "mutex") != a.variants.end()) {
        throw std::invalid_argument(
            "mutex variant exists only for --manager pool (run_mutex_pipeline is BookManager-only)");
    }
    return a;
}

// ---- process telemetry ----

struct Proc {
    long minflt = -1, majflt = -1, nvcsw = -1, nivcsw = -1;
    double user_s = 0.0, sys_s = 0.0;
    long maxrss_kb = 0;
};

Proc proc_sample() {
    Proc p;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        throw std::runtime_error("K32GetProcessMemoryInfo failed");
    }
    p.minflt = static_cast<long>(pmc.PageFaultCount); // total faults, not split minor/major
    p.maxrss_kb = static_cast<long>(pmc.PeakWorkingSetSize / 1024);
    FILETIME create, exit_t, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &create, &exit_t, &kernel, &user)) {
        throw std::runtime_error("GetProcessTimes failed");
    }
    auto to_s = [](const FILETIME& f) {
        return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7;
    };
    p.user_s = to_s(user);
    p.sys_s = to_s(kernel);
#else
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) != 0) {
        throw std::runtime_error("getrusage failed");
    }
    p.minflt = ru.ru_minflt;
    p.majflt = ru.ru_majflt;
    p.nvcsw = ru.ru_nvcsw;
    p.nivcsw = ru.ru_nivcsw;
    p.user_s = static_cast<double>(ru.ru_utime.tv_sec) + static_cast<double>(ru.ru_utime.tv_usec) * 1e-6;
    p.sys_s = static_cast<double>(ru.ru_stime.tv_sec) + static_cast<double>(ru.ru_stime.tv_usec) * 1e-6;
    p.maxrss_kb = ru.ru_maxrss; // KiB on Linux
#endif
    return p;
}

long delta_or_na(long after, long before) {
    return (after < 0 || before < 0) ? -1 : after - before;
}

// ---- data ----

struct Diag {
    uint64_t pool_capacity = 0, pool_growth = 0, flatmap_growth = 0, pmr_overflow = 0;
};

template <typename M>
Diag diag_of(const M& m) {
    Diag d;
    if (const OrderPool* pool = m.pool()) {
        d.pool_capacity = pool->capacity();
        d.pool_growth = pool->growth_count();
    }
    if (const auto ad = m.alloc_diagnostics()) {
        d.flatmap_growth = ad->index_growth;
        d.pmr_overflow = ad->pmr_overflow_allocs;
    }
    return d;
}

struct PrePass {
    std::vector<uint64_t> book_msgs = std::vector<uint64_t>(65536, 0);
    std::vector<std::string> ticker = std::vector<std::string>(65536);
    uint64_t r_count = 0;
    uint64_t s_count = 0;
    uint64_t total = 0;
    bool truncated = false;
    size_t locates_with_books = 0;
    uint64_t book_total = 0;
};

PrePass run_prepass(const std::vector<uint8_t>& buf) {
    PrePass pp;
    MessageParser parser = MessageParser::all_symbols();
    try {
        parser.parse(buf.data(), buf.size(), [&](const ItchMessage& msg) {
            ++pp.total;
            std::visit(
                [&](const auto& m) {
                    using T = std::decay_t<decltype(m)>;
                    if constexpr (std::is_same_v<T, StockDirectoryMessage>) {
                        ++pp.r_count;
                        pp.ticker[m.header.stock_locate] = trim_itch_text(m.stock, sizeof(m.stock));
                    } else if constexpr (std::is_same_v<T, SystemEventMessage>) {
                        ++pp.s_count;
                    } else {
                        ++pp.book_msgs[m.header.stock_locate];
                    }
                },
                msg);
        });
    } catch (const BufferUnderrunError&) {
        pp.truncated = true;
    }
    for (uint64_t c : pp.book_msgs) {
        pp.locates_with_books += c > 0 ? 1 : 0;
        pp.book_total += c;
    }
    return pp;
}

struct Selection {
    std::vector<uint16_t> locates; // ascending
    uint64_t book_msgs = 0;
    bool all = false;
    std::unordered_set<std::string> tickers;
    std::vector<std::string> ranked_tickers; // by book msgs desc, ties by locate asc
};

Selection select_tickers(const Args& a, const PrePass& pp) {
    std::vector<uint16_t> ranked;
    for (uint32_t loc = 0; loc <= 0xFFFF; ++loc) {
        if (pp.book_msgs[loc] > 0) {
            ranked.push_back(static_cast<uint16_t>(loc));
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [&](uint16_t x, uint16_t y) { return pp.book_msgs[x] > pp.book_msgs[y]; });

    Selection sel;
    sel.all = a.all;
    std::vector<uint16_t> chosen; // rank order
    if (a.all) {
        chosen = ranked;
    } else if (a.fixed5) {
        for (uint16_t loc : ranked) {
            if (target_tickers().count(pp.ticker[loc]) > 0) {
                chosen.push_back(loc);
            }
        }
        if (chosen.size() != target_tickers().size()) {
            throw std::runtime_error("fixed5: found " + std::to_string(chosen.size()) +
                                     " of the 5 target tickers with book messages");
        }
    } else {
        if (a.top_n > ranked.size()) {
            throw std::invalid_argument("top:" + std::to_string(a.top_n) + " exceeds the " +
                                        std::to_string(ranked.size()) + " locates with book messages");
        }
        chosen.assign(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(a.top_n));
    }
    for (uint16_t loc : chosen) {
        if (!a.all && pp.ticker[loc].empty()) {
            throw std::runtime_error("locate " + std::to_string(loc) +
                                     " has book messages but no Stock Directory ticker");
        }
        sel.ranked_tickers.push_back(pp.ticker[loc]);
        sel.tickers.insert(pp.ticker[loc]);
        sel.book_msgs += pp.book_msgs[loc];
    }
    sel.locates = chosen;
    std::sort(sel.locates.begin(), sel.locates.end());
    return sel;
}

MessageParser make_parser(const Selection& sel) {
    return sel.all ? MessageParser::all_symbols() : MessageParser(sel.tickers);
}

// Runs `f` on a fresh thread and joins it. Exceptions are carried back.
template <typename F>
auto on_thread(F&& f) {
    using R = decltype(f());
    std::optional<R> out;
    std::exception_ptr err;
    std::thread t([&] {
        try {
            out.emplace(f());
        } catch (...) {
            err = std::current_exception();
        }
    });
    t.join();
    if (err) {
        std::rethrow_exception(err);
    }
    return std::move(*out);
}

struct RunRecord {
    std::string variant;
    size_t block = 0;
    size_t order = 0;
    bool warmup = false;
    double seconds = 0.0;
    size_t retained = 0;
    long books = -1;
    bool truncated = false;
    long minflt = -1, majflt = -1, nvcsw = -1, nivcsw = -1;
    double user_s = 0.0, sys_s = 0.0;
    long maxrss_kb = 0;
    uint64_t max_occupancy = 0, empty_polls = 0, full_spins = 0;
    Diag diag;
};

const char* const kCsvHeader =
    "invocation,platform,seed,manager,tickers,n_symbols,variant,block,order_in_block,is_warmup,seconds,retained,"
    "book_msgs,books,truncated,minflt,majflt,nvcsw,nivcsw,cpu_user_s,cpu_sys_s,maxrss_kb,max_occupancy,empty_polls,"
    "full_spins,pool_capacity,pool_growth,flatmap_growth,pmr_overflow";

std::vector<size_t> shuffled_order(size_t n, std::mt19937_64& rng) {
    std::vector<size_t> idx(n);
    for (size_t i = 0; i < n; ++i) {
        idx[i] = i;
    }
    for (size_t i = n; i > 1; --i) { // Fisher-Yates; std::shuffle is not portable across standard libraries
        std::swap(idx[i - 1], idx[static_cast<size_t>(rng() % i)]);
    }
    return idx;
}

template <typename M>
constexpr bool kPooled = std::is_same_v<M, BookManager>;

template <typename M>
class Cell {
public:
    Cell(const Args& a, const std::vector<uint8_t>& buf, const Selection& sel, const PrePass& pp)
        : a_(a), buf_(buf), sel_(sel), pp_(pp),
          expected_retained_(sel.book_msgs + pp.r_count + (sel.all ? pp.s_count : 0)) {
        source_ = [this](const ItchMessageCallback& cb) {
            MessageParser p = make_parser(sel_);
            p.parse(buf_.data(), buf_.size(), cb);
        };
    }

    int run() {
        std::cout << "cell: manager=" << a_.manager << " tickers=" << a_.tickers << " N=" << sel_.locates.size()
                  << " expected_retained=" << expected_retained_ << " (book_msgs=" << sel_.book_msgs
                  << " R=" << pp_.r_count << " S=" << (sel_.all ? pp_.s_count : 0) << ")\n";
        // Untimed oracle (also warms caches).
        oracle_.emplace(on_thread([&] { return run_single_threaded<StdBookManager>(source_); }));
        check_rss(proc_sample());
        if (oracle_->stats.messages != expected_retained_) {
            throw std::runtime_error("oracle retained " + std::to_string(oracle_->stats.messages) +
                                     " != expected " + std::to_string(expected_retained_));
        }
        check_books(oracle_->books, "oracle");
        truncated_ = oracle_->stats.truncated;
        std::cout << "oracle: " << oracle_->stats.messages << " retained, truncated=" << truncated_ << "\n";

        std::vector<std::string> variants = a_.variants;
        if (a_.pilot) {
            variants = {"parse_only", "book_only"};
            if constexpr (kPooled<M>) {
                variants.push_back("fn_probe");
                creation_profile();
            }
        }

        std::mt19937_64 rng(a_.seed);
        std::cout << "seed=" << a_.seed << " variants=" << join(variants) << "\n";
        for (size_t block = 0; block <= a_.blocks; ++block) {
            const std::vector<size_t> order = shuffled_order(variants.size(), rng);
            std::string names;
            for (size_t i : order) {
                names += (names.empty() ? "" : ",") + variants[i];
            }
            std::cout << (block == 0 ? std::string("warm-up") : "block " + std::to_string(block))
                      << " order: " << names << "\n";
            for (size_t pos = 0; pos < order.size(); ++pos) {
                RunRecord r = execute(variants[order[pos]]);
                r.block = block;
                r.order = pos + 1;
                r.warmup = block == 0;
                report(r);
                records_.push_back(std::move(r));
            }
        }
        summary();
        return 0;
    }

private:
    static std::string join(const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v) {
            s += (s.empty() ? "" : ",") + x;
        }
        return s;
    }

    void check_rss(const Proc& p) const {
        const double gb = static_cast<double>(p.maxrss_kb) / (1024.0 * 1024.0);
        if (gb > a_.max_rss_gb) {
            throw std::runtime_error("maxrss " + std::to_string(gb) + " GiB exceeds --max-rss-gb " +
                                     std::to_string(a_.max_rss_gb));
        }
    }

    // books created == N exactly, and exactly the selected locates.
    template <typename Mgr>
    long check_books(const Mgr& m, const char* what) const {
        long count = 0;
        for (uint32_t loc = 0; loc <= 0xFFFF; ++loc) {
            if (m.get_book(static_cast<uint16_t>(loc)) != nullptr) {
                ++count;
            }
        }
        bool all_selected_present = true;
        for (uint16_t loc : sel_.locates) {
            all_selected_present = all_selected_present && m.get_book(loc) != nullptr;
        }
        if (static_cast<size_t>(count) != sel_.locates.size() || !all_selected_present) {
            throw std::runtime_error(std::string(what) + ": books created " + std::to_string(count) + " != N " +
                                     std::to_string(sel_.locates.size()) + " (or wrong locates)");
        }
        return count;
    }

    void fill_proc(RunRecord& r, const Proc& b, const Proc& e) const {
        r.minflt = delta_or_na(e.minflt, b.minflt);
        r.majflt = delta_or_na(e.majflt, b.majflt);
        r.nvcsw = delta_or_na(e.nvcsw, b.nvcsw);
        r.nivcsw = delta_or_na(e.nivcsw, b.nivcsw);
        r.user_s = e.user_s - b.user_s;
        r.sys_s = e.sys_s - b.sys_s;
        r.maxrss_kb = e.maxrss_kb;
        check_rss(e);
    }

    void common_guards(const std::string& name, const PipelineStats& st) const {
        if (!(st.elapsed_seconds > 0.0)) {
            throw std::runtime_error(name + ": non-positive elapsed time");
        }
        if (st.messages != expected_retained_) {
            throw std::runtime_error(name + ": retained " + std::to_string(st.messages) + " != expected " +
                                     std::to_string(expected_retained_));
        }
        if (st.truncated != truncated_) {
            throw std::runtime_error(name + ": truncated flag differs from the oracle");
        }
    }

    template <typename Result>
    RunRecord finish_pipeline(const std::string& name, Result& res, const Proc& b, const Proc& e) const {
        RunRecord r;
        r.variant = name;
        fill_proc(r, b, e);
        common_guards(name, res.stats);
        r.books = check_books(res.books, name.c_str());
        const std::string diff = compare_books(oracle_->books, res.books);
        if (!diff.empty()) {
            throw std::runtime_error(name + ": oracle mismatch: " + diff);
        }
        r.seconds = res.stats.elapsed_seconds;
        r.retained = res.stats.messages;
        r.truncated = res.stats.truncated;
        r.max_occupancy = res.stats.max_occupancy;
        r.empty_polls = res.stats.empty_polls;
        r.full_spins = res.stats.full_spins;
        r.diag = diag_of(res.books);
        return r;
    }

    std::vector<ItchMessage> preparse() const {
        std::vector<ItchMessage> v;
        v.reserve(expected_retained_);
        try {
            MessageParser p = make_parser(sel_);
            p.parse(buf_.data(), buf_.size(), [&](const ItchMessage& m) { v.push_back(m); });
        } catch (const BufferUnderrunError&) {
        }
        return v;
    }

    RunRecord execute(const std::string& name) {
        if (name == "single") {
            const Proc b = proc_sample();
            auto res = on_thread([&] { return run_single_threaded<M>(source_); });
            return finish_pipeline(name, res, b, proc_sample());
        }
        if (name == "spsc") {
            const Proc b = proc_sample();
            auto res = on_thread([&] { return run_spsc_pipeline<kDefaultQueueCapacity, M>(source_); });
            return finish_pipeline(name, res, b, proc_sample());
        }
        if (name == "mutex") {
            if constexpr (kPooled<M>) {
                const Proc b = proc_sample();
                auto res = on_thread([&] { return run_mutex_pipeline(source_, kDefaultQueueCapacity); });
                return finish_pipeline(name, res, b, proc_sample());
            }
            throw std::logic_error("mutex variant requires the pooled manager");
        }
        if (name == "parse_only") {
            const Proc b = proc_sample();
            PipelineStats st = on_thread([&] {
                PipelineStats s;
                size_t count = 0;
                MessageParser p = make_parser(sel_);
                const auto start = std::chrono::steady_clock::now();
                try {
                    p.parse(buf_.data(), buf_.size(), [&](const ItchMessage&) { ++count; });
                } catch (const BufferUnderrunError&) {
                    s.truncated = true;
                }
                const std::chrono::duration<double> el = std::chrono::steady_clock::now() - start;
                s.messages = count;
                s.elapsed_seconds = el.count();
                return s;
            });
            RunRecord r;
            r.variant = name;
            fill_proc(r, b, proc_sample());
            common_guards(name, st);
            r.seconds = st.elapsed_seconds;
            r.retained = st.messages;
            r.truncated = st.truncated;
            return r;
        }
        if (name == "book_only") {
            // The pre-parsed vector lives only inside this call: freed before the next run starts.
            std::vector<ItchMessage> msgs = preparse();
            const Proc b = proc_sample();
            auto res = on_thread([&] {
                PipelineResultT<M> out;
                const auto start = std::chrono::steady_clock::now();
                for (const ItchMessage& m : msgs) {
                    out.books.process(m);
                }
                const std::chrono::duration<double> el = std::chrono::steady_clock::now() - start;
                out.stats.messages = msgs.size();
                out.stats.truncated = truncated_; // the vector holds exactly what the truncated parse delivered
                out.stats.elapsed_seconds = el.count();
                return out;
            });
            const Proc e = proc_sample();
            std::vector<ItchMessage>().swap(msgs);
            return finish_pipeline(name, res, b, e);
        }
        if (name == "fn_probe") {
            if constexpr (kPooled<M>) {
                return fn_probe();
            }
            throw std::logic_error("fn_probe requires the pooled manager");
        }
        throw std::logic_error("unknown variant " + name);
    }

    // F(N): time to create the N selected books on a fresh pooled manager, one
    // synthetic Add + Delete per locate.
    RunRecord fn_probe() const {
        struct Out {
            PipelineStats st;
            long books = 0;
            Diag diag;
        };
        const Proc b = proc_sample();
        const Out o = on_thread([&] {
            M mgr;
            AddOrderMessage add{};
            add.header.message_type = 'A';
            add.order_reference_number = 1;
            add.buy_sell_indicator = 'B';
            add.shares = 100;
            add.price_raw = 1000000;
            OrderDeleteMessage del{};
            del.header.message_type = 'D';
            del.order_reference_number = 1;
            const auto start = std::chrono::steady_clock::now();
            for (uint16_t loc : sel_.locates) {
                add.header.stock_locate = loc;
                del.header.stock_locate = loc;
                mgr.process(ItchMessage{add});
                mgr.process(ItchMessage{del});
            }
            const std::chrono::duration<double> el = std::chrono::steady_clock::now() - start;
            Out out;
            out.st.messages = 2 * sel_.locates.size();
            out.st.elapsed_seconds = el.count();
            out.books = check_books(mgr, "fn_probe");
            out.diag = diag_of(mgr);
            return out;
        });
        RunRecord r;
        r.variant = "fn_probe";
        fill_proc(r, b, proc_sample());
        if (!(o.st.elapsed_seconds > 0.0)) {
            throw std::runtime_error("fn_probe: non-positive elapsed time");
        }
        r.seconds = o.st.elapsed_seconds;
        r.retained = o.st.messages;
        r.books = o.books;
        r.diag = o.diag;
        return r;
    }

    // Untimed: pool capacity at the moment each selected book first appears.
    void creation_profile() const {
        if constexpr (kPooled<M>) {
            std::vector<ItchMessage> msgs = preparse();
            const std::vector<uint64_t> caps = on_thread([&] {
                M mgr;
                std::vector<bool> seen(65536, false);
                std::vector<uint64_t> out;
                for (const ItchMessage& m : msgs) {
                    const uint16_t loc = std::visit([](const auto& x) { return x.header.stock_locate; }, m);
                    const bool is_book = !std::holds_alternative<SystemEventMessage>(m) &&
                                         !std::holds_alternative<StockDirectoryMessage>(m);
                    if (is_book && !seen[loc]) {
                        seen[loc] = true;
                        out.push_back(mgr.pool()->capacity()); // read before process(): the book is built inside it
                    }
                    mgr.process(m);
                }
                return out;
            });
            std::vector<ItchMessage>().swap(msgs);
            if (caps.size() != sel_.locates.size()) {
                throw std::runtime_error("creation profile: " + std::to_string(caps.size()) + " books created, expected " +
                                         std::to_string(sel_.locates.size()));
            }
            const auto mm = std::minmax_element(caps.begin(), caps.end());
            const auto late = std::count_if(caps.begin(), caps.end(), [&](uint64_t c) { return c > *mm.first; });
            std::cout << "pool capacity at book creation: min=" << *mm.first << " max=" << *mm.second
                      << " books=" << caps.size() << " created_after_first_growth=" << late << "\n";
        }
    }

    void report(const RunRecord& r) const {
        std::cout << "  " << (r.warmup ? "[warmup] " : "") << r.variant << " block=" << r.block << " pos=" << r.order
                  << " " << std::fixed << std::setprecision(4) << r.seconds << "s" << std::defaultfloat
                  << std::setprecision(6) << " retained=" << r.retained << " books=" << r.books
                  << " minflt=" << r.minflt << " maxrss_kb=" << r.maxrss_kb << " occ=" << r.max_occupancy
                  << " empty=" << r.empty_polls << " full=" << r.full_spins << " pool_cap=" << r.diag.pool_capacity
                  << " pool_growth=" << r.diag.pool_growth << " flat_growth=" << r.diag.flatmap_growth
                  << " pmr_over=" << r.diag.pmr_overflow << "\n";
        if (a_.csv.empty()) {
            return;
        }
        const bool fresh = !std::filesystem::exists(a_.csv) || std::filesystem::file_size(a_.csv) == 0;
        std::ofstream f(a_.csv, std::ios::app);
        if (!f) {
            throw std::runtime_error("cannot open csv " + a_.csv);
        }
        if (fresh) {
            f << kCsvHeader << "\n";
        }
        f << a_.invocation << ',' << a_.platform << ',' << a_.seed << ',' << a_.manager << ',' << a_.tickers << ','
          << sel_.locates.size() << ',' << r.variant << ',' << r.block << ',' << r.order << ','
          << (r.warmup ? 1 : 0) << ',' << std::setprecision(9) << r.seconds << ',' << r.retained << ','
          << sel_.book_msgs << ',' << r.books << ',' << (r.truncated ? 1 : 0) << ',' << r.minflt << ',' << r.majflt
          << ',' << r.nvcsw << ',' << r.nivcsw << ',' << r.user_s << ',' << r.sys_s << ',' << r.maxrss_kb << ','
          << r.max_occupancy << ',' << r.empty_polls << ',' << r.full_spins << ',' << r.diag.pool_capacity << ','
          << r.diag.pool_growth << ',' << r.diag.flatmap_growth << ',' << r.diag.pmr_overflow << "\n";
        if (!f) {
            throw std::runtime_error("csv write failed: " + a_.csv);
        }
    }

    void summary() const {
        std::cout << "summary (median seconds over " << a_.blocks << " timed blocks; descriptive only):\n";
        std::vector<std::string> seen;
        for (const auto& r : records_) {
            if (std::find(seen.begin(), seen.end(), r.variant) == seen.end()) {
                seen.push_back(r.variant);
            }
        }
        for (const auto& v : seen) {
            std::vector<double> xs;
            for (const auto& r : records_) {
                if (r.variant == v && !r.warmup) {
                    xs.push_back(r.seconds);
                }
            }
            std::sort(xs.begin(), xs.end());
            const size_t n = xs.size();
            const double med = n % 2 ? xs[n / 2] : (xs[n / 2 - 1] + xs[n / 2]) / 2.0;
            std::cout << "  " << v << ": " << med << "s (n=" << n << ")\n";
        }
        std::cout << "final maxrss_kb=" << proc_sample().maxrss_kb << "\n";
    }

    const Args& a_;
    const std::vector<uint8_t>& buf_;
    const Selection& sel_;
    const PrePass& pp_;
    const uint64_t expected_retained_;
    MessageSource source_;
    std::optional<StdPipelineResult> oracle_;
    bool truncated_ = false;
    std::vector<RunRecord> records_;
};

int run(int argc, char** argv) {
    const Args a = parse_args(argc, argv);

    std::cout << "bench_pipeline --scale  platform=" << a.platform << " invocation=" << a.invocation
              << " seed=" << a.seed << "\n";
#ifndef _WIN32
    const char* tun = std::getenv("GLIBC_TUNABLES");
    std::cout << "GLIBC_TUNABLES=" << (tun != nullptr ? tun : "(unset)") << "\n";
#endif
#ifdef __GLIBC__
    std::cout << "glibc " << gnu_get_libc_version() << "\n";
#endif

    const std::string path = std::string(MDE_PROJECT_ROOT) + kSampleRelativePath;
    if (!std::filesystem::exists(path)) {
        throw std::runtime_error("sample file not found: " + path);
    }
    const uintmax_t size_bytes = std::filesystem::file_size(path);
    std::vector<uint8_t> buffer(static_cast<size_t>(size_bytes));
    {
        std::ifstream f(path, std::ios::binary);
        if (!f.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size_bytes))) {
            throw std::runtime_error("could not read " + path);
        }
    }
    std::cout << "sample " << path << " (" << size_bytes << " bytes), sizeof(ItchMessage)=" << sizeof(ItchMessage)
              << ", queue capacity=" << kDefaultQueueCapacity
              << ", hardware_concurrency=" << std::thread::hardware_concurrency() << "\n";

    const PrePass pp = run_prepass(buffer);
    std::cout << "pre-pass: " << pp.total << " retained by all-symbols parser, R=" << pp.r_count
              << " S=" << pp.s_count << " book_msgs=" << pp.book_total << " over " << pp.locates_with_books
              << " locates, truncated=" << pp.truncated << "\n";

    const Selection sel = select_tickers(a, pp);
    std::cout << "selection: N=" << sel.locates.size() << " selected_book_msgs=" << sel.book_msgs
              << " first tickers:";
    for (size_t i = 0; i < std::min<size_t>(10, sel.ranked_tickers.size()); ++i) {
        std::cout << ' ' << sel.ranked_tickers[i];
    }
    std::cout << "\n";

    if (a.manager == "pool") {
        return Cell<BookManager>(a, buffer, sel, pp).run();
    }
    return Cell<StdBookManager>(a, buffer, sel, pp).run();
}

} // namespace scale

int legacy_main() {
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

int main(int argc, char** argv) {
    if (argc == 1) {
        return legacy_main();
    }
    try {
        return scale::run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

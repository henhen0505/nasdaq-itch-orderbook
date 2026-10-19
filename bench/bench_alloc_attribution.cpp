// Stage 8a attribution: WHERE do the remaining operator-new calls come from?
//
// Splits every allocation by phase (manager setup / warmup / steady state), by
// thread (SPSC producer vs consumer vs setup), and, in the steady window, by
// message type and by requested size (a node of unordered_map and a node of
// std::map have different sizes, so the size histogram separates them).
//
// Warmup boundary W (documented, tested in tests/test_pipeline.cpp): the
// number of messages applied when, for the first time, EVERY book that exists
// at the end of the stream has at least one bid level and one ask level.
// Steady state = messages with 0-based index >= W. W_books (every book
// exists) is reported too; W >= W_books.
//
// Single-threaded: messages are pre-parsed into a vector (untimed, outside any
// window) so the window contains only BookManager::process() and the parser
// is excluded by construction. SPSC: the real parser runs on the producer
// thread; the consumer window is bracketed with the pipeline's consumer hooks
// and read from the thread_local counter.
//
// Not built under sanitizers (the operator new hook is excluded there).

#include "alloc_counter.h"
#include "pipeline/pipeline.h"
#include "pipeline/warmup_boundary.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <variant>
#include <vector>

#ifndef MDE_PROJECT_ROOT
#error "MDE_PROJECT_ROOT must be defined by the build -- see CMakeLists.txt"
#endif

using namespace mde;

namespace {

char type_of(const ItchMessage& m) {
    return std::visit([](const auto& x) { return x.header.message_type; }, m);
}

using Boundary = WarmupBoundary;

void print_hist(const char* label) {
    std::cout << "    " << label << " sizes:";
    bool any = false;
    for (unsigned s = 0; s <= alloc_counter::kMaxTrackedSize; ++s) {
        const uint64_t c = alloc_counter::thread_size_count(s);
        if (c != 0) {
            std::cout << " " << s << (s == alloc_counter::kMaxTrackedSize ? "+" : "") << "B x" << c;
            any = true;
        }
    }
    std::cout << (any ? "" : " none") << "\n";
}

template <typename Manager>
void single_threaded(const char* name, const std::vector<ItchMessage>& msgs, const Boundary& b) {
    std::cout << name << " single-threaded (parser excluded), N=" << msgs.size() << " W_books=" << b.w_books
              << " W=" << b.w << "\n";
    alloc_counter::thread_size_reset();
    const uint64_t t0 = alloc_counter::thread_count();
    Manager mgr;
    const uint64_t t1 = alloc_counter::thread_count();
    print_hist("setup");
    alloc_counter::thread_size_reset();
    for (size_t i = 0; i < b.w_books; ++i) {
        mgr.process(msgs[i]);
    }
    const uint64_t t2 = alloc_counter::thread_count();
    for (size_t i = b.w_books; i < b.w; ++i) {
        mgr.process(msgs[i]);
    }
    const uint64_t t3 = alloc_counter::thread_count();
    print_hist("warmup");
    // Pre-create every key so the tally maps' own nodes are not counted as
    // book allocations inside the window.
    std::map<char, uint64_t> by_type;
    std::map<char, uint64_t> type_msgs;
    for (const ItchMessage& m : msgs) {
        by_type[type_of(m)] = 0;
        type_msgs[type_of(m)] = 0;
    }
    alloc_counter::thread_size_reset();
    const uint64_t t3b = alloc_counter::thread_count();
    for (size_t i = b.w; i < msgs.size(); ++i) {
        const uint64_t before = alloc_counter::thread_count();
        mgr.process(msgs[i]);
        const uint64_t d = alloc_counter::thread_count() - before;
        by_type[type_of(msgs[i])] += d;
        ++type_msgs[type_of(msgs[i])];
    }
    const uint64_t t4 = alloc_counter::thread_count();
    std::cout << "  setup (manager ctor):           " << (t1 - t0) << "\n";
    std::cout << "  warmup [0, W_books):            " << (t2 - t1) << "\n";
    std::cout << "  warmup [W_books, W):            " << (t3 - t2) << "\n";
    std::cout << "  steady [W, N):                  " << (t4 - t3b) << "  (" << (msgs.size() - b.w) << " messages)\n";
    print_hist("steady");
    std::cout << "  steady by message type (allocs / messages):";
    for (const auto& kv : by_type) {
        std::cout << " " << kv.first << "=" << kv.second << "/" << type_msgs[kv.first];
    }
    std::cout << "\n";
    if (const OrderPool* p = mgr.pool()) {
        std::cout << "  pool: alloc=" << p->alloc_count() << " free=" << p->free_count()
                  << " growth=" << p->growth_count() << " peak_live=" << p->peak_live() << "\n";
    }
    if (const auto d = mgr.alloc_diagnostics()) {
        std::cout << "  index_growth=" << d->index_growth << " pmr_overflow_allocs=" << d->pmr_overflow_allocs
                  << " pmr_chunk_requests=" << d->pmr_chunk_requests << " pmr_chunk_bytes=" << d->pmr_chunk_bytes
                  << " (sum over books; arena per book = " << PoolMapState::kDefaultArenaBytes << " B)\n";
        for (uint32_t l = 0; l <= 0xFFFF; ++l) {
            if (const auto* bk = mgr.get_book(static_cast<uint16_t>(l))) {
                const auto bd = *bk->alloc_diagnostics();
                std::cout << "    locate " << l << ": chunk_requests=" << bd.pmr_chunk_requests
                          << " chunk_bytes=" << bd.pmr_chunk_bytes << "\n";
            }
        }
    }
}

template <typename Manager>
void spsc(const char* name, const std::vector<uint8_t>& buffer, const Boundary& b, size_t n_msgs) {
    std::cout << name << " SPSC (real parser on producer thread)\n";
    MessageSource inner = make_buffer_source(buffer);
    uint64_t prod_start = 0, prod_end = 0;
    MessageSource source = [&](const ItchMessageCallback& cb) {
        prod_start = alloc_counter::thread_count();
        try {
            inner(cb);
        } catch (...) {
            prod_end = alloc_counter::thread_count();
            throw;
        }
        prod_end = alloc_counter::thread_count();
    };
    uint64_t c_first = 0, c_w = 0, c_end = 0;
    bool seen_first = false;
    const std::function<void(uint64_t)> hook = [&](uint64_t consumed) {
        if (!seen_first) {
            seen_first = true;
            c_first = alloc_counter::thread_count();
        }
        if (consumed == b.w) {
            c_w = alloc_counter::thread_count();
        }
    };
    const std::function<void(uint64_t)> done = [&](uint64_t) { c_end = alloc_counter::thread_count(); };
    const uint64_t g0 = alloc_counter::count();
    auto r = run_spsc_pipeline<kDefaultQueueCapacity, Manager>(source, nullptr, &hook, &done);
    const uint64_t g1 = alloc_counter::count();
    if (r.stats.messages != n_msgs) {
        std::cout << "  [FAIL] message count mismatch\n";
        return;
    }
    const uint64_t global = g1 - g0;
    const uint64_t producer = prod_end - prod_start;
    const uint64_t cons_warm = c_w - c_first;
    const uint64_t cons_steady = c_end - c_w;
    std::cout << "  global total:                       " << global << "\n";
    std::cout << "  producer thread (parser):           " << producer << "\n";
    std::cout << "  consumer warmup  [0, W):            " << cons_warm << "\n";
    std::cout << "  consumer steady  [W, N) (headline): " << cons_steady << "\n";
    std::cout << "  other (main thread: result/manager ctor, queue, thread start): "
              << (global - producer - cons_warm - cons_steady) << "\n";
}

} // namespace

int main() {
    try {
        const std::string path = std::string(MDE_PROJECT_ROOT) + "/data/itch_sample_12302019_100mb.bin";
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
            // expected: the sample is a truncated capture
        }
        const Boundary b = find_warmup_boundary(msgs);
        if (b.w == 0 || b.w >= msgs.size()) {
            std::cerr << "[FAIL] no warmup boundary found\n";
            return 1;
        }
        std::cout << "messages=" << msgs.size() << " books=" << b.books << " W_books=" << b.w_books << " W=" << b.w
                  << "\n\n";
        single_threaded<StdBookManager>("StdPolicy", msgs, b);
        std::cout << "\n";
        single_threaded<BookManager>("PoolPolicy", msgs, b);
        std::cout << "\n";
        spsc<StdBookManager>("StdPolicy", buffer, b, msgs.size());
        std::cout << "\n";
        spsc<BookManager>("PoolPolicy", buffer, b, msgs.size());
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}

#include "pipeline/pipeline.h"
#include "pipeline/warmup_boundary.h"

#include <gtest/gtest.h>

#ifdef MDE_ALLOC_COUNTER_ENABLED
#include "alloc_counter.h"
#endif

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mde;

namespace {

// --- Synthetic message generation -----------------------------------------

MessageHeader hdr(char type, uint16_t locate) {
    MessageHeader h{};
    h.message_type = type;
    h.stock_locate = locate;
    h.tracking_number = 1;
    h.timestamp_ns = 34200000000000ull;
    return h;
}

// Deterministic mix of add/execute/cancel/delete/replace over 3 locates,
// including references to unknown orders and over-quantity executions so the
// unresolved / anomaly counters are exercised.
std::vector<ItchMessage> make_messages(size_t n) {
    std::vector<ItchMessage> out;
    out.reserve(n);
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto rnd = [&state]() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(state >> 33);
    };
    uint64_t next_ref = 1;
    for (size_t i = 0; i < n; ++i) {
        const uint16_t locate = static_cast<uint16_t>(1 + rnd() % 3);
        const uint32_t pick = rnd() % 100;
        const uint64_t some_ref = next_ref > 1 ? 1 + rnd() % (next_ref + 3) : 1; // may be unknown
        if (pick < 45 || next_ref == 1) {
            AddOrderMessage m{};
            m.header = hdr('A', locate);
            m.order_reference_number = next_ref++;
            m.buy_sell_indicator = (rnd() & 1) ? 'B' : 'S';
            m.shares = 100 + rnd() % 500;
            m.price_raw = 1000000 + (rnd() % 40) * 100;
            out.emplace_back(m);
        } else if (pick < 65) {
            OrderExecutedMessage m{};
            m.header = hdr('E', locate);
            m.order_reference_number = some_ref;
            m.executed_shares = 1 + rnd() % 700; // sometimes > remaining
            m.match_number = i;
            out.emplace_back(m);
        } else if (pick < 80) {
            OrderCancelMessage m{};
            m.header = hdr('X', locate);
            m.order_reference_number = some_ref;
            m.cancelled_shares = 1 + rnd() % 300;
            out.emplace_back(m);
        } else if (pick < 92) {
            OrderDeleteMessage m{};
            m.header = hdr('D', locate);
            m.order_reference_number = some_ref;
            out.emplace_back(m);
        } else {
            OrderReplaceMessage m{};
            m.header = hdr('U', locate);
            m.original_order_reference_number = some_ref;
            m.new_order_reference_number = next_ref++;
            m.shares = 100 + rnd() % 500;
            m.price_raw = 1000000 + (rnd() % 40) * 100;
            out.emplace_back(m);
        }
    }
    return out;
}

// Source emitting `msgs[0..limit)`, then optionally throwing.
enum class EndWith { Normal, Underrun, Runtime };

MessageSource vector_source(const std::vector<ItchMessage>& msgs, size_t limit, EndWith end) {
    return [&msgs, limit, end](const ItchMessageCallback& cb) {
        for (size_t i = 0; i < limit; ++i) {
            cb(msgs[i]);
        }
        if (end == EndWith::Underrun) {
            throw BufferUnderrunError("synthetic truncation");
        }
        if (end == EndWith::Runtime) {
            throw std::runtime_error("synthetic producer failure");
        }
    };
}

// --- Minimal ITCH byte-stream builder (independent of the parser) ----------

void put(std::vector<uint8_t>& b, uint64_t v, int bytes) {
    for (int s = (bytes - 1) * 8; s >= 0; s -= 8) {
        b.push_back(static_cast<uint8_t>((v >> s) & 0xFF));
    }
}

void put_text(std::vector<uint8_t>& b, const std::string& t, size_t w) {
    std::string p = t;
    p.resize(w, ' ');
    b.insert(b.end(), p.begin(), p.end());
}

std::vector<uint8_t> body_header(char type, uint16_t locate) {
    std::vector<uint8_t> b;
    b.push_back(static_cast<uint8_t>(type));
    put(b, locate, 2);
    put(b, 1, 2);
    put(b, 34200000000000ull, 6);
    return b;
}

void frame(std::vector<uint8_t>& stream, const std::vector<uint8_t>& body) {
    put(stream, body.size(), 2);
    stream.insert(stream.end(), body.begin(), body.end());
}

void frame_directory(std::vector<uint8_t>& s, uint16_t locate, const std::string& ticker) {
    auto b = body_header('R', locate);
    put_text(b, ticker, 8);
    b.push_back('N');
    b.push_back(' ');
    put(b, 100, 4);
    b.push_back('N');
    b.push_back('C');
    put_text(b, "CS", 2);
    b.push_back('P');
    b.push_back('N');
    b.push_back('N');
    b.push_back('1');
    b.push_back('N');
    put(b, 0, 4);
    b.push_back('N');
    frame(s, b);
}

void frame_add(std::vector<uint8_t>& s, uint16_t locate, uint64_t ref, char side, uint32_t shares,
               uint32_t price) {
    auto b = body_header('A', locate);
    put(b, ref, 8);
    b.push_back(static_cast<uint8_t>(side));
    put(b, shares, 4);
    put_text(b, "AAPL", 8);
    put(b, price, 4);
    frame(s, b);
}

void frame_exec(std::vector<uint8_t>& s, uint16_t locate, uint64_t ref, uint32_t shares) {
    auto b = body_header('E', locate);
    put(b, ref, 8);
    put(b, shares, 4);
    put(b, 77, 8);
    frame(s, b);
}

void frame_cancel(std::vector<uint8_t>& s, uint16_t locate, uint64_t ref, uint32_t shares) {
    auto b = body_header('X', locate);
    put(b, ref, 8);
    put(b, shares, 4);
    frame(s, b);
}

void frame_delete(std::vector<uint8_t>& s, uint16_t locate, uint64_t ref) {
    auto b = body_header('D', locate);
    put(b, ref, 8);
    frame(s, b);
}

void frame_replace(std::vector<uint8_t>& s, uint16_t locate, uint64_t orig, uint64_t neu, uint32_t shares,
                   uint32_t price) {
    auto b = body_header('U', locate);
    put(b, orig, 8);
    put(b, neu, 8);
    put(b, shares, 4);
    put(b, price, 4);
    frame(s, b);
}

std::vector<uint8_t> fixture_stream() {
    std::vector<uint8_t> s;
    frame_directory(s, 1, "AAPL");
    frame_directory(s, 2, "MSFT");
    for (uint64_t i = 0; i < 200; ++i) {
        const uint16_t loc = static_cast<uint16_t>(1 + (i & 1));
        frame_add(s, loc, 1000 + i, (i % 3 == 0) ? 'S' : 'B', 100 + static_cast<uint32_t>(i),
                  1500000 + static_cast<uint32_t>(i % 7) * 100);
    }
    frame_exec(s, 1, 1000, 50);
    frame_exec(s, 1, 1002, 99999); // anomaly: clamped
    frame_cancel(s, 2, 1001, 10);
    frame_delete(s, 1, 1004);
    frame_delete(s, 1, 424242); // unresolved
    frame_replace(s, 2, 1003, 5000, 321, 1500500);
    return s;
}

void expect_same(const PipelineResult& expected, const PipelineResult& actual, const char* what) {
    EXPECT_EQ(compare_books(expected.books, actual.books), "") << what;
    EXPECT_EQ(expected.stats.messages, actual.stats.messages) << what;
    EXPECT_EQ(expected.stats.truncated, actual.stats.truncated) << what;
}

} // namespace

TEST(PipelineTest, SyntheticStreamMatchesAcrossRunnersAndCapacities) {
    const auto msgs = make_messages(50000);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);

    PipelineResult base = run_single_threaded(src);
    ASSERT_EQ(base.stats.messages, msgs.size());
    // The generator must actually exercise the anomaly counters.
    bool any_unresolved = false;
    for (uint16_t loc = 1; loc <= 3; ++loc) {
        ASSERT_NE(base.books.get_book(loc), nullptr);
        any_unresolved = any_unresolved || base.books.get_book(loc)->unresolved_reference_count() > 0;
    }
    EXPECT_TRUE(any_unresolved);

    expect_same(base, run_spsc_pipeline<1>(src), "spsc<1>");
    expect_same(base, run_spsc_pipeline<2>(src), "spsc<2>");
    expect_same(base, run_spsc_pipeline<8>(src), "spsc<8>");
    expect_same(base, run_spsc_pipeline<4096>(src), "spsc<4096>");
    expect_same(base, run_mutex_pipeline(src, 1), "mutex cap 1");
    expect_same(base, run_mutex_pipeline(src, 64), "mutex cap 64");
}

TEST(PipelineTest, ByteStreamFixtureMatchesAcrossRunners) {
    const std::vector<uint8_t> stream = fixture_stream();
    const auto src = make_buffer_source(stream);

    PipelineResult base = run_single_threaded(src);
    EXPECT_FALSE(base.stats.truncated);
    EXPECT_EQ(base.stats.messages, 2u + 200u + 6u);
    ASSERT_NE(base.books.get_book(1), nullptr);
    EXPECT_GE(base.books.get_book(1)->quantity_anomaly_count(), 1u);
    EXPECT_GE(base.books.get_book(1)->unresolved_reference_count(), 1u);

    expect_same(base, run_spsc_pipeline<2>(src), "spsc<2>");
    expect_same(base, run_spsc_pipeline<kDefaultQueueCapacity>(src), "spsc default");
    expect_same(base, run_mutex_pipeline(src, 4), "mutex");
}

TEST(PipelineTest, TruncatedInputDeliversEverythingBeforeTheCut) {
    std::vector<uint8_t> stream = fixture_stream();
    // Append a frame that claims 40 bytes but supplies only 5.
    put(stream, 40, 2);
    for (int i = 0; i < 5; ++i) {
        stream.push_back('A');
    }
    const auto src = make_buffer_source(stream);

    PipelineResult base = run_single_threaded(src);
    EXPECT_TRUE(base.stats.truncated);
    EXPECT_EQ(base.stats.messages, 2u + 200u + 6u);

    PipelineResult spsc = run_spsc_pipeline<2>(src);
    EXPECT_TRUE(spsc.stats.truncated);
    expect_same(base, spsc, "spsc truncated");
    expect_same(base, run_mutex_pipeline(src, 2), "mutex truncated");
}

TEST(PipelineTest, SourceUnderrunAfterKMessagesIsCleanStop) {
    const auto msgs = make_messages(5000);
    const auto src = vector_source(msgs, 3000, EndWith::Underrun);
    PipelineResult base = run_single_threaded(src);
    EXPECT_EQ(base.stats.messages, 3000u);
    EXPECT_TRUE(base.stats.truncated);
    expect_same(base, run_spsc_pipeline<4>(src), "spsc<4>");
    expect_same(base, run_mutex_pipeline(src, 4), "mutex");
}

TEST(PipelineTest, ProducerExceptionTerminatesConsumerAndRethrowsOnJoin) {
    const auto msgs = make_messages(10000);
    const auto src = vector_source(msgs, 7777, EndWith::Runtime);

    PipelineStats spsc_stats;
    EXPECT_THROW(run_spsc_pipeline<2>(src, &spsc_stats), std::runtime_error);
    // The consumer drained everything the producer published before it failed.
    EXPECT_EQ(spsc_stats.messages, 7777u);

    PipelineStats mutex_stats;
    EXPECT_THROW(run_mutex_pipeline(src, 2, &mutex_stats), std::runtime_error);
    EXPECT_EQ(mutex_stats.messages, 7777u);

    // Exception on the very first message: nothing published, still terminates.
    const auto none = vector_source(msgs, 0, EndWith::Runtime);
    PipelineStats empty_stats;
    EXPECT_THROW(run_spsc_pipeline<1>(none, &empty_stats), std::runtime_error);
    EXPECT_EQ(empty_stats.messages, 0u);
}

TEST(PipelineTest, ConsumerExceptionUnblocksProducerAndRethrowsOnJoin) {
    // Long source + tiny queue: the producer is certainly blocked on a full
    // queue when the consumer dies, so a hang here means the abort path broke.
    const auto msgs = make_messages(20000);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);
    constexpr uint64_t kFailAfter = 1000;
    const std::function<void(uint64_t)> hook = [kFailAfter](uint64_t consumed) {
        if (consumed == kFailAfter) {
            throw std::runtime_error("synthetic consumer failure");
        }
    };

    PipelineStats s1, s2, s8;
    EXPECT_THROW(run_spsc_pipeline<1>(src, &s1, &hook), std::runtime_error);
    EXPECT_EQ(s1.messages, kFailAfter);
    EXPECT_THROW(run_spsc_pipeline<2>(src, &s2, &hook), std::runtime_error);
    EXPECT_EQ(s2.messages, kFailAfter);
    EXPECT_THROW(run_spsc_pipeline<8>(src, &s8, &hook), std::runtime_error);
    EXPECT_EQ(s8.messages, kFailAfter);
}

TEST(PipelineTest, EmptySourceProducesEmptyBooks) {
    const std::vector<ItchMessage> none;
    const auto src = vector_source(none, 0, EndWith::Normal);
    PipelineResult r = run_spsc_pipeline<2>(src);
    EXPECT_EQ(r.stats.messages, 0u);
    EXPECT_EQ(r.books.get_book(1), nullptr);
}

// --- Stage 7: StdPolicy (old) vs PoolPolicy (new) oracle equality ----------

namespace {

void expect_pool_matches_std(const MessageSource& src, const char* what) {
    StdPipelineResult old_single = run_single_threaded<StdBookManager>(src);
    PipelineResult new_single = run_single_threaded<BookManager>(src);
    EXPECT_EQ(compare_books(old_single.books, new_single.books), "") << what << " single";
    EXPECT_EQ(old_single.stats.messages, new_single.stats.messages) << what;
    ASSERT_NE(new_single.books.pool(), nullptr);
    EXPECT_EQ(new_single.books.pool()->growth_count(), 0u) << what << ": default pool must not grow";

    PipelineResult new_spsc = run_spsc_pipeline<8, BookManager>(src);
    EXPECT_EQ(compare_books(old_single.books, new_spsc.books), "") << what << " pool spsc";
    EXPECT_EQ(new_spsc.books.pool()->growth_count(), 0u) << what;
    StdPipelineResult old_spsc = run_spsc_pipeline<8, StdBookManager>(src);
    EXPECT_EQ(compare_books(old_spsc.books, new_spsc.books), "") << what << " std spsc vs pool spsc";
}

std::vector<uint8_t> read_real_sample_or_empty() {
#ifdef MDE_PROJECT_ROOT
    const std::string path = std::string(MDE_PROJECT_ROOT) + "/data/itch_sample_12302019_100mb.bin";
    if (!std::filesystem::exists(path)) {
        return {};
    }
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    const std::streamsize size = f.tellg();
    f.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    if (!f.read(reinterpret_cast<char*>(buf.data()), size)) {
        return {};
    }
    return buf;
#else
    return {};
#endif
}

} // namespace

TEST(PipelineTest, PoolMatchesStdOnSyntheticStream) {
    const auto msgs = make_messages(50000);
    expect_pool_matches_std(vector_source(msgs, msgs.size(), EndWith::Normal), "synthetic");
}

TEST(PipelineTest, PoolMatchesStdOnByteStreamFixture) {
    const std::vector<uint8_t> stream = fixture_stream();
    expect_pool_matches_std(make_buffer_source(stream), "fixture");
}

TEST(PipelineTest, PoolMatchesStdOnRealSample) {
    const std::vector<uint8_t> buf = read_real_sample_or_empty();
    if (buf.empty()) {
        GTEST_SKIP() << "real sample not present";
    }
    expect_pool_matches_std(make_buffer_source(buf), "real sample");
}

TEST(PipelineTest, RealSampleMatchesAcrossRunners) {
#ifndef MDE_PROJECT_ROOT
    GTEST_SKIP() << "MDE_PROJECT_ROOT not defined";
#else
    const std::string path = std::string(MDE_PROJECT_ROOT) + "/data/itch_sample_12302019_100mb.bin";
    if (!std::filesystem::exists(path)) {
        GTEST_SKIP() << "sample not present: " << path;
    }
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(f.good());
    const std::streamsize size = f.tellg();
    f.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    ASSERT_TRUE(static_cast<bool>(f.read(reinterpret_cast<char*>(buf.data()), size)));

    const auto src = make_buffer_source(buf);
    PipelineResult base = run_single_threaded(src);
    EXPECT_GT(base.stats.messages, 0u);
    expect_same(base, run_spsc_pipeline<kDefaultQueueCapacity>(src), "spsc real");
    expect_same(base, run_spsc_pipeline<8>(src), "spsc<8> real");
    expect_same(base, run_mutex_pipeline(src), "mutex real");
#endif
}

// --- Stage 8a: no allocation after warmup -----------------------------------

namespace {

AddOrderMessage add_msg(uint16_t locate, uint64_t ref, char side, uint32_t price) {
    AddOrderMessage m{};
    m.header = hdr('A', locate);
    m.order_reference_number = ref;
    m.buy_sell_indicator = side;
    m.shares = 100;
    m.price_raw = price;
    return m;
}

// Counters that work in every build (sanitizers included): the PoolPolicy
// manager must report no index growth, no level-map overflow to the heap, and
// no order-pool growth.
void expect_no_growth_events(const BookManager& books, const char* what) {
    ASSERT_NE(books.pool(), nullptr) << what;
    EXPECT_EQ(books.pool()->growth_count(), 0u) << what << ": order pool grew";
    const auto d = books.alloc_diagnostics();
    ASSERT_TRUE(d.has_value()) << what;
    EXPECT_EQ(d->index_growth, 0u) << what << ": FlatOrderMap grew";
    EXPECT_EQ(d->pmr_overflow_allocs, 0u) << what << ": level-map arena overflowed to operator new";
}

} // namespace

TEST(WarmupBoundaryTest, IsTheFirstCountAtWhichEveryBookHasBothSides) {
    std::vector<ItchMessage> msgs;
    msgs.emplace_back(add_msg(1, 1, 'B', 1000)); // 1 applied: book 1 has a bid
    msgs.emplace_back(add_msg(2, 2, 'S', 1100)); // 2 applied: book 2 exists (w_books = 2)
    msgs.emplace_back(add_msg(1, 3, 'S', 1200)); // 3 applied: book 1 complete, book 2 not
    msgs.emplace_back(add_msg(2, 4, 'B', 1000)); // 4 applied: both complete -> w = 4
    msgs.emplace_back(add_msg(1, 5, 'B', 1001));
    const WarmupBoundary b = find_warmup_boundary(msgs);
    EXPECT_EQ(b.books, 2u);
    EXPECT_EQ(b.w_books, 2u);
    EXPECT_EQ(b.w, 4u);

    // Off-by-one check against the oracle itself: with w-1 messages applied
    // some book is still one-sided, with w applied none is.
    auto all_sided_after = [&](size_t n) {
        StdBookManager m;
        for (size_t i = 0; i < n; ++i) {
            m.process(msgs[i]);
        }
        for (uint16_t loc = 1; loc <= 2; ++loc) {
            const auto* bk = m.get_book(loc);
            if (bk == nullptr || !bk->best_bid() || !bk->best_ask()) {
                return false;
            }
        }
        return true;
    };
    EXPECT_FALSE(all_sided_after(b.w - 1));
    EXPECT_TRUE(all_sided_after(b.w));
}

TEST(WarmupBoundaryTest, StreamThatNeverGetsBothSidesHasNoBoundary) {
    std::vector<ItchMessage> bids_only;
    bids_only.emplace_back(add_msg(1, 1, 'B', 1000));
    bids_only.emplace_back(add_msg(1, 2, 'B', 1001));
    EXPECT_EQ(find_warmup_boundary(bids_only).w, 0u);
    EXPECT_EQ(find_warmup_boundary({}).w, 0u);
    EXPECT_EQ(find_warmup_boundary({}).books, 0u);
}

TEST(WarmupBoundaryTest, FirstLevelOnEitherSideTakesTheNodePoolsFirstChunk) {
    OrderBook book;
    ASSERT_TRUE(book.alloc_diagnostics().has_value());
    // When the node pool takes its first chunk is implementation-specific.
    // libstdc++: lazily, on the first node (the map header lives inside the
    // map), so the first level must request one. MSVC: eagerly at construction
    // (its std::map allocates a sentinel node through the allocator). Either
    // way "one bid and one ask level per book" is a sufficient warmup, and the
    // chunk must come from the arena, never the heap.
    const uint64_t at_construction = book.alloc_diagnostics()->pmr_chunk_requests;
    book.add_order(1, 'B', 1000, 10);
    const auto after_bid = *book.alloc_diagnostics();
#if defined(__GLIBCXX__)
    EXPECT_GT(after_bid.pmr_chunk_requests, at_construction)
        << "the first level must take the node pool's first chunk (this is why warmup needs a level per side)";
#else
    EXPECT_GE(after_bid.pmr_chunk_requests, at_construction);
#endif
    EXPECT_EQ(after_bid.pmr_overflow_allocs, 0u);
    book.add_order(2, 'S', 1100, 10);
    EXPECT_EQ(book.alloc_diagnostics()->pmr_overflow_allocs, 0u);
    // A third and fourth level are served from recycled/ already-taken storage
    // or further arena chunks, never the heap.
    book.add_order(3, 'B', 999, 10);
    book.add_order(4, 'S', 1101, 10);
    EXPECT_EQ(book.alloc_diagnostics()->pmr_overflow_allocs, 0u);
    EXPECT_EQ(book.alloc_diagnostics()->index_growth, 0u);
}

TEST(PipelineTest, StructuralNoGrowthCountersAreZeroOnSyntheticAndFixtureStreams) {
    const auto msgs = make_messages(50000);
    const auto syn = vector_source(msgs, msgs.size(), EndWith::Normal);
    PipelineResult single = run_single_threaded<BookManager>(syn);
    expect_no_growth_events(single.books, "synthetic single");
    PipelineResult spsc = run_spsc_pipeline<8, BookManager>(syn);
    expect_no_growth_events(spsc.books, "synthetic spsc");

    const std::vector<uint8_t> stream = fixture_stream();
    const auto fx = make_buffer_source(stream);
    PipelineResult f1 = run_single_threaded<BookManager>(fx);
    expect_no_growth_events(f1.books, "fixture single");
    PipelineResult f2 = run_spsc_pipeline<8, BookManager>(fx);
    expect_no_growth_events(f2.books, "fixture spsc");
}

TEST(PipelineTest, StructuralNoGrowthCountersAreZeroOnRealSample) {
    const std::vector<uint8_t> buf = read_real_sample_or_empty();
    if (buf.empty()) {
        GTEST_SKIP() << "real sample not present";
    }
    const auto src = make_buffer_source(buf);
    PipelineResult single = run_single_threaded<BookManager>(src);
    expect_no_growth_events(single.books, "real single");
    PipelineResult spsc = run_spsc_pipeline<kDefaultQueueCapacity, BookManager>(src);
    expect_no_growth_events(spsc.books, "real spsc");
}

#ifdef MDE_ALLOC_COUNTER_ENABLED

namespace {

// Applies msgs[0..w) then returns the calling thread's operator-new count
// over msgs[w..n) -- the steady-state window.
template <typename Manager>
uint64_t steady_state_allocs(const std::vector<ItchMessage>& msgs, size_t w, Manager& mgr) {
    for (size_t i = 0; i < w; ++i) {
        mgr.process(msgs[i]);
    }
    const uint64_t before = alloc_counter::thread_count();
    for (size_t i = w; i < msgs.size(); ++i) {
        mgr.process(msgs[i]);
    }
    return alloc_counter::thread_count() - before;
}

std::vector<ItchMessage> parse_all(const std::vector<uint8_t>& buf) {
    std::vector<ItchMessage> msgs;
    msgs.reserve(60000);
    try {
        parse_buffer(buf.data(), buf.size(), [&](const ItchMessage& m) { msgs.push_back(m); });
    } catch (const BufferUnderrunError&) {
        // truncated capture: expected
    }
    return msgs;
}

// Runs the SPSC pipeline and returns the CONSUMER thread's operator-new count
// over messages [w, N), via the consumer hooks and the thread_local counter.
// (The global counter would also include the producer thread's parser.)
template <size_t Capacity>
uint64_t spsc_consumer_steady_allocs(const MessageSource& src, size_t w, size_t expected_messages) {
    uint64_t at_w = 0;
    uint64_t at_end = 0;
    bool saw_w = false;
    bool saw_end = false;
    const std::function<void(uint64_t)> hook = [&](uint64_t consumed) {
        if (consumed == w) {
            at_w = alloc_counter::thread_count();
            saw_w = true;
        }
    };
    const std::function<void(uint64_t)> done = [&](uint64_t total) {
        at_end = alloc_counter::thread_count();
        saw_end = (total == expected_messages);
    };
    PipelineResult r = run_spsc_pipeline<Capacity, BookManager>(src, nullptr, &hook, &done);
    EXPECT_EQ(r.stats.messages, expected_messages);
    EXPECT_TRUE(saw_w) << "consumer never reached the warmup boundary";
    EXPECT_TRUE(saw_end);
    return at_end - at_w;
}

} // namespace

TEST(AllocationTest, CounterIsLiveAndStdPolicyAllocatesInTheSteadyStateWindow) {
    const auto msgs = make_messages(50000);
    const WarmupBoundary b = find_warmup_boundary(msgs);
    ASSERT_GT(b.w, 0u);
    ASSERT_LT(b.w, msgs.size());
    StdBookManager std_mgr;
    EXPECT_GT(steady_state_allocs(msgs, b.w, std_mgr), 1000u) << "negative control: the hook must see StdPolicy allocations";
}

TEST(AllocationTest, FirstTouchAllocationsHappenBeforeTheBoundary) {
    const auto msgs = make_messages(50000);
    const WarmupBoundary b = find_warmup_boundary(msgs);
    ASSERT_GT(b.w, 0u);
    const uint64_t t0 = alloc_counter::thread_count();
    BookManager mgr;
    for (size_t i = 0; i < b.w; ++i) {
        mgr.process(msgs[i]);
    }
    EXPECT_GT(alloc_counter::thread_count() - t0, 0u) << "construction + first touch of each book allocates";
}

TEST(AllocationTest, PoolPolicySingleThreadedSteadyStateIsZeroOnSyntheticStream) {
    const auto msgs = make_messages(50000);
    const WarmupBoundary b = find_warmup_boundary(msgs);
    ASSERT_GT(b.w, 0u);
    ASSERT_LT(b.w, msgs.size());
    BookManager mgr;
    EXPECT_EQ(steady_state_allocs(msgs, b.w, mgr), 0u);
    expect_no_growth_events(mgr, "synthetic steady");
}

TEST(AllocationTest, PoolPolicySpscConsumerSteadyStateIsZeroOnSyntheticStream) {
    const auto msgs = make_messages(50000);
    const WarmupBoundary b = find_warmup_boundary(msgs);
    ASSERT_GT(b.w, 0u);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);
    EXPECT_EQ(spsc_consumer_steady_allocs<8>(src, b.w, msgs.size()), 0u);
    EXPECT_EQ(spsc_consumer_steady_allocs<kDefaultQueueCapacity>(src, b.w, msgs.size()), 0u);
}

TEST(AllocationTest, PoolPolicySteadyStateIsZeroOnRealSample) {
    const std::vector<uint8_t> buf = read_real_sample_or_empty();
    if (buf.empty()) {
        GTEST_SKIP() << "real sample not present";
    }
    const std::vector<ItchMessage> msgs = parse_all(buf);
    ASSERT_GT(msgs.size(), 1000u);
    const WarmupBoundary b = find_warmup_boundary(msgs);
    ASSERT_GT(b.w, 0u);
    ASSERT_LT(b.w, msgs.size());

    // Single-threaded: the book's own allocations (parser excluded).
    BookManager mgr;
    EXPECT_EQ(steady_state_allocs(msgs, b.w, mgr), 0u) << "single-threaded, W=" << b.w;
    expect_no_growth_events(mgr, "real steady");

    // SPSC: consumer thread via the thread_local counter, real parser on the
    // producer thread.
    const auto src = make_buffer_source(buf);
    EXPECT_EQ(spsc_consumer_steady_allocs<kDefaultQueueCapacity>(src, b.w, msgs.size()), 0u)
        << "SPSC consumer, W=" << b.w;
}

#endif // MDE_ALLOC_COUNTER_ENABLED

// --- Stage 8b: instrumented (latency) pipeline -------------------------------

static_assert(std::is_trivially_copyable_v<TimestampedMessage>);

namespace {

void expect_latency_matches(const PipelineResult& base, const LatencyResult& lat, const char* what) {
    EXPECT_EQ(compare_books(base.books, lat.books), "") << what;
    EXPECT_EQ(base.stats.messages, lat.stats.messages) << what;
    EXPECT_EQ(base.stats.truncated, lat.stats.truncated) << what;
    EXPECT_EQ(lat.histogram.total_count(), lat.stats.messages) << what;
    if (lat.stats.messages > 0) {
        EXPECT_GE(lat.histogram.min(), 1u) << what;
        EXPECT_GE(lat.histogram.max(), lat.histogram.min()) << what;
    }
    // Service histogram: one sample per message, same accounting rules.
    const LatencyHistogram& s = lat.service_histogram;
    EXPECT_EQ(s.total_count(), lat.stats.messages) << what;
    EXPECT_LE(s.clamped_count(), s.total_count()) << what;
    EXPECT_LE(s.overflow_count(), s.total_count()) << what;
    EXPECT_LE(lat.histogram.clamped_count(), lat.histogram.total_count()) << what;
    EXPECT_LE(lat.histogram.overflow_count(), lat.histogram.total_count()) << what;
    if (lat.stats.messages > 0) {
        EXPECT_GE(s.min(), 1u) << what;
        EXPECT_GE(s.max(), s.min()) << what;
    }
}

} // namespace

TEST(LatencyPipelineTest, MatchesSingleThreadedOracleOnSyntheticAndFixture) {
    const auto msgs = make_messages(50000);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);
    PipelineResult base = run_single_threaded(src);
    expect_latency_matches(base, run_latency_pipeline<1>(src), "latency<1>");
    expect_latency_matches(base, run_latency_pipeline<8>(src), "latency<8>");
    expect_latency_matches(base, run_latency_pipeline<kDefaultQueueCapacity>(src), "latency<default>");

    const std::vector<uint8_t> stream = fixture_stream();
    const auto fsrc = make_buffer_source(stream);
    PipelineResult fbase = run_single_threaded(fsrc);
    LatencyResult f = run_latency_pipeline<2>(fsrc);
    expect_latency_matches(fbase, f, "fixture");
    EXPECT_EQ(f.histogram.total_count(), 2u + 200u + 6u);
}

TEST(LatencyPipelineTest, EmptySourceHasEmptyHistogram) {
    std::vector<ItchMessage> none;
    LatencyResult r = run_latency_pipeline<2>(vector_source(none, 0, EndWith::Normal));
    EXPECT_EQ(r.stats.messages, 0u);
    EXPECT_EQ(r.histogram.total_count(), 0u);
    EXPECT_EQ(r.service_histogram.total_count(), 0u);
}

// Fast in-memory producer, small queue: the queue is mostly full, so each
// message waits behind others. Both clocks are the same steady_clock and the
// service interval is nested inside the end-to-end interval for every sample
// (producer stamp happens-before dequeue), so histogram-level order statistics
// must satisfy service <= end-to-end. Asserted on p50 and mean (float64).
TEST(LatencyPipelineTest, ServiceTimeIsBelowEndToEndOnFastProducer) {
    const auto msgs = make_messages(50000);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);
    PipelineResult base = run_single_threaded(src);
    LatencyResult r = run_latency_pipeline<8>(src);
    expect_latency_matches(base, r, "service vs e2e");
    EXPECT_LE(r.service_histogram.percentile(50), r.histogram.percentile(50));
    EXPECT_LE(r.service_histogram.mean(), r.histogram.mean());
    EXPECT_EQ(r.service_histogram.total_count(), r.histogram.total_count());
}

TEST(LatencyPipelineTest, ConsumerExceptionPropagates) {
    const auto msgs = make_messages(1000);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);
    const std::function<void(uint64_t)> hook = [](uint64_t n) {
        if (n == 10) {
            throw std::runtime_error("consumer boom");
        }
    };
    PipelineStats partial;
    EXPECT_THROW(run_latency_pipeline<2>(src, &partial, &hook), std::runtime_error);
}

TEST(LatencyPipelineTest, RealSampleMatchesOracle) {
    const std::vector<uint8_t> buf = read_real_sample_or_empty();
    if (buf.empty()) {
        GTEST_SKIP() << "real sample not present";
    }
    const auto src = make_buffer_source(buf);
    PipelineResult base = run_single_threaded(src);
    expect_latency_matches(base, run_latency_pipeline<kDefaultQueueCapacity>(src), "latency real");
}

#ifdef MDE_ALLOC_COUNTER_ENABLED
TEST(AllocationTest, LatencyPipelineConsumerLoopIsZeroAllocAfterWarmup) {
    const auto msgs = make_messages(50000);
    const WarmupBoundary b = find_warmup_boundary(msgs);
    ASSERT_GT(b.w, 0u);
    const auto src = vector_source(msgs, msgs.size(), EndWith::Normal);
    uint64_t at_w = 0;
    uint64_t at_end = 0;
    bool saw_w = false;
    const std::function<void(uint64_t)> hook = [&](uint64_t consumed) {
        if (consumed == b.w) {
            at_w = alloc_counter::thread_count();
            saw_w = true;
        }
    };
    const std::function<void(uint64_t)> done = [&](uint64_t) { at_end = alloc_counter::thread_count(); };
    LatencyResult r = run_latency_pipeline<kDefaultQueueCapacity>(src, nullptr, &hook, &done);
    EXPECT_EQ(r.stats.messages, msgs.size());
    ASSERT_TRUE(saw_w);
    EXPECT_EQ(at_end - at_w, 0u) << "clock read + histogram record + pop must not allocate";
}
#endif

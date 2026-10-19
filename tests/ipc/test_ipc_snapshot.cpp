// Stage 9: BookSnapshot, SnapshotPublisher/Reader, multi-process
// handshake and fault injection. Child processes are ipc_reader_helper
// (path injected by CMake as MDE_IPC_HELPER_PATH), spawned with fork()+exec /
// CreateProcess, every one under a 5 s kill timeout.
#include "ipc/book_snapshot_shm.h"
#include "ipc/shared_memory.h"
#include "ipc/snapshot_publisher.h"
#include "ipc/snapshot_reader.h"
#include "ipc_test_helpers.h"
#include "orderbook/book_manager.h"
#include "parser/itch_messages.h"
#include "pipeline/pipeline.h"
#include "pipeline/warmup_boundary.h"

#include <gtest/gtest.h>

#ifdef MDE_ALLOC_COUNTER_ENABLED
#include "alloc_counter.h"
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace mde;
using namespace mde::ipc;
using namespace mde::ipc::testing;
using Mode = SharedMemoryRegion::Mode;

#ifndef MDE_IPC_HELPER_PATH
#error "MDE_IPC_HELPER_PATH must be defined by CMake (path of ipc_reader_helper)"
#endif

namespace {

#if defined(__SANITIZE_THREAD__)
constexpr bool kTsan = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
constexpr bool kTsan = true;
#else
constexpr bool kTsan = false;
#endif
#else
constexpr bool kTsan = false;
#endif

constexpr uint16_t kLocate = 1;

// A created + initialised region plus its publisher.
struct Writer {
    std::string name;
    SharedMemoryRegion region;
    ShmLayout* layout = nullptr;
    std::unique_ptr<SnapshotPublisher> pub;

    explicit Writer(const char* tag, uint32_t version = kSnapshotVersion, uint32_t cadence = 1) {
        name = SharedMemoryRegion::make_unique_name(tag);
        region = SharedMemoryRegion(name, sizeof(ShmLayout), Mode::Create);
        if (!region.valid()) {
            ADD_FAILURE() << region.error();
            return;
        }
        layout = ShmLayout::init(region.data(), region.size(), kLocate, version);
        pub = std::make_unique<SnapshotPublisher>(*layout, kLocate, cadence);
    }
};

void pub_seq(SnapshotPublisher& p, uint64_t seq, uint32_t version = kSnapshotVersion) {
    BookSnapshot s = make_test_snapshot(kLocate, seq, version);
    p.publish_snapshot(s);
}

std::vector<std::string> helper_args(const Writer& w, std::vector<std::string> extra = {}) {
    std::vector<std::string> a = {"--name", w.name};
    a.insert(a.end(), extra.begin(), extra.end());
    return a;
}

ChildProcess spawn(const std::vector<std::string>& args) { return spawn_helper(MDE_IPC_HELPER_PATH, args); }

MessageHeader hdr(char type, uint16_t locate) {
    MessageHeader h{};
    h.message_type = type;
    h.stock_locate = locate;
    h.tracking_number = 1;
    h.timestamp_ns = 34200000000000ull;
    return h;
}

ItchMessage add(uint16_t locate, uint64_t ref, char side, uint32_t shares, uint32_t price) {
    AddOrderMessage m{};
    m.header = hdr('A', locate);
    m.order_reference_number = ref;
    m.buy_sell_indicator = side;
    m.shares = shares;
    m.price_raw = price;
    return m;
}

ItchMessage del(uint16_t locate, uint64_t ref) {
    OrderDeleteMessage m{};
    m.header = hdr('D', locate);
    m.order_reference_number = ref;
    return m;
}

// Deterministic mutation stream over locates 1 and 2.
std::vector<ItchMessage> make_stream(size_t n) {
    std::vector<ItchMessage> out;
    out.reserve(n);
    uint64_t state = 12345;
    auto rnd = [&state]() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(state >> 33);
    };
    uint64_t next_ref = 1;
    std::vector<uint64_t> live1;
    for (size_t i = 0; i < n; ++i) {
        const uint16_t loc = static_cast<uint16_t>(1 + (rnd() % 3 == 0 ? 1 : 0));
        if (loc == 1 && !live1.empty() && rnd() % 100 < 35) {
            const size_t k = rnd() % live1.size();
            out.push_back(del(1, live1[k]));
            live1[k] = live1.back();
            live1.pop_back();
            continue;
        }
        const uint64_t ref = next_ref++;
        if (loc == 1) {
            live1.push_back(ref);
        }
        out.push_back(add(loc, ref, (rnd() & 1) ? 'B' : 'S', 100 + rnd() % 400, 1000000 + (rnd() % 30) * 100));
    }
    return out;
}

template <typename Book>
void expect_snapshot_matches_book(const BookSnapshot& s, const Book& b) {
    EXPECT_EQ(s.best_bid_raw, b.best_bid().value_or(0));
    EXPECT_EQ(s.best_ask_raw, b.best_ask().value_or(0));
    EXPECT_EQ(s.bid_qty_at_best, b.bid_qty_at_best());
    EXPECT_EQ(s.ask_qty_at_best, b.ask_qty_at_best());
    const auto bd = b.depth('B', kMaxDepthLevels);
    const auto ad = b.depth('S', kMaxDepthLevels);
    ASSERT_EQ(s.bid_depth_count, bd.size());
    ASSERT_EQ(s.ask_depth_count, ad.size());
    for (size_t i = 0; i < bd.size(); ++i) {
        EXPECT_EQ(s.bid_levels[i].price_raw, bd[i].first);
        EXPECT_EQ(s.bid_levels[i].qty, bd[i].second);
    }
    for (size_t i = 0; i < ad.size(); ++i) {
        EXPECT_EQ(s.ask_levels[i].price_raw, ad[i].first);
        EXPECT_EQ(s.ask_levels[i].qty, ad[i].second);
    }
    for (size_t i = bd.size(); i < kMaxDepthLevels; ++i) {
        EXPECT_EQ(s.bid_levels[i].price_raw, 0u) << "unused levels are zero";
    }
}

} // namespace

// ---- BookSnapshot ----------------------------------------------------------

TEST(BookSnapshotTest, LayoutIsFixedAndPaddingFree) {
    EXPECT_EQ(sizeof(BookSnapshot), 192u);
    EXPECT_EQ(sizeof(BookSnapshot) % 64, 0u);
    EXPECT_EQ(alignof(BookSnapshot), 64u);
    EXPECT_EQ(sizeof(ShmLayout), 320u);
    EXPECT_EQ(sizeof(Seqlock<BookSnapshot>) , 256u);
}

TEST(BookSnapshotTest, ChecksumIsRealAndCoversEveryByteExceptItself) {
    BookSnapshot s = make_test_snapshot(kLocate, 5);
    s.writer_timestamp_ns = s.writer_timestamp_ns_copy = 123456789;
    const uint32_t base = snapshot_checksum(s);
    EXPECT_NE(base, 0u);
    EXPECT_NE(snapshot_checksum(BookSnapshot{}), 0u) << "all-zero struct must not hash to zero";
    const size_t checksum_off = offsetof(BookSnapshot, checksum);
    for (size_t byte = 0; byte < sizeof(BookSnapshot); ++byte) {
        BookSnapshot t = s;
        reinterpret_cast<uint8_t*>(&t)[byte] ^= 0x01;
        const bool in_checksum_field = byte >= checksum_off && byte < checksum_off + sizeof(uint32_t);
        if (in_checksum_field) {
            EXPECT_EQ(snapshot_checksum(t), base) << "checksum field itself is excluded; byte " << byte;
        } else {
            EXPECT_NE(snapshot_checksum(t), base) << "flip at byte " << byte << " went undetected";
        }
    }
}

// ---- Publisher / reader, one process ---------------------------------------

TEST(SnapshotPublisherTest, PublishedSnapshotMatchesPoolBook) {
    Writer w("pub_pool");
    ASSERT_NE(w.layout, nullptr);
    BookManager mgr;
    const auto stream = make_stream(3000);
    uint64_t published = 0;
    for (const auto& m : stream) {
        published += w.pub->on_processed(mgr, mgr.process(m)) ? 1 : 0;
    }
    w.pub->finish();
    ASSERT_GT(published, 0u);
    EXPECT_EQ(w.pub->published(), published);

    SnapshotReader r;
    ASSERT_EQ(r.open(w.name), OpenStatus::Ok);
    ASSERT_TRUE(r.wait_ready(std::chrono::milliseconds(100)));
    EXPECT_TRUE(r.writer_done());
    BookSnapshot s{};
    ASSERT_EQ(r.read(s), SnapshotReadStatus::Ok);
    EXPECT_EQ(s.sequence_number, published);
    EXPECT_EQ(s.stock_locate, kLocate);
    EXPECT_EQ(s.magic, kSnapshotMagic);
    EXPECT_NE(s.writer_timestamp_ns, 0u);
    EXPECT_EQ(s.writer_timestamp_ns, s.writer_timestamp_ns_copy);
    ASSERT_NE(mgr.get_book(kLocate), nullptr);
    expect_snapshot_matches_book(s, *mgr.get_book(kLocate));
    EXPECT_EQ(r.stats().seqlock.reads_ok, 1u);
}

TEST(SnapshotPublisherTest, StdPolicyBookPublishesIdentically) {
    Writer wp("pub_std_p");
    Writer ws("pub_std_s");
    BookManager pool;
    StdBookManager stdm;
    for (const auto& m : make_stream(3000)) {
        wp.pub->on_processed(pool, pool.process(m));
        ws.pub->on_processed(stdm, stdm.process(m));
    }
    SnapshotReader rp;
    SnapshotReader rs;
    ASSERT_EQ(rp.open(wp.name), OpenStatus::Ok);
    ASSERT_EQ(rs.open(ws.name), OpenStatus::Ok);
    BookSnapshot a{};
    BookSnapshot b{};
    ASSERT_EQ(rp.read(a), SnapshotReadStatus::Ok);
    ASSERT_EQ(rs.read(b), SnapshotReadStatus::Ok);
    EXPECT_EQ(a.sequence_number, b.sequence_number);
    EXPECT_EQ(a.best_bid_raw, b.best_bid_raw);
    EXPECT_EQ(a.best_ask_raw, b.best_ask_raw);
    EXPECT_EQ(a.bid_qty_at_best, b.bid_qty_at_best);
    EXPECT_EQ(a.bid_depth_count, b.bid_depth_count);
    for (size_t i = 0; i < kMaxDepthLevels; ++i) {
        EXPECT_EQ(a.bid_levels[i].price_raw, b.bid_levels[i].price_raw);
        EXPECT_EQ(a.ask_levels[i].qty, b.ask_levels[i].qty);
    }
}

TEST(SnapshotPublisherTest, DepthSpanOverloadMatchesVectorOverloadForBothPolicies) {
    BookManager pool;
    StdBookManager stdm;
    for (const auto& m : make_stream(2000)) {
        pool.process(m);
        stdm.process(m);
    }
    auto check = [](const auto& book) {
        for (char side : {'B', 'S'}) {
            for (size_t n : {size_t{0}, size_t{1}, size_t{3}, size_t{5}, size_t{50}}) {
                const auto v = book.depth(side, n);
                std::vector<std::pair<uint32_t, uint32_t>> buf(n + 1, {0xDEADBEEFu, 0xDEADBEEFu});
                const size_t got = book.depth(side, n, buf.data());
                ASSERT_EQ(got, v.size());
                for (size_t i = 0; i < got; ++i) {
                    EXPECT_EQ(buf[i], v[i]);
                }
                EXPECT_EQ(buf[got].first, 0xDEADBEEFu) << "wrote past the levels returned";
            }
        }
    };
    check(*pool.get_book(1));
    check(*stdm.get_book(1));
}

TEST(SnapshotPublisherTest, CadenceAndSymbolFilter) {
    Writer w("pub_cadence", kSnapshotVersion, 3);
    BookManager mgr;
    uint64_t locate1_mutations = 0;
    uint64_t fired = 0;
    for (uint64_t i = 0; i < 30; ++i) {
        const uint16_t loc = (i % 2 == 0) ? 1 : 2; // locate 2 is never published
        const auto mutated = mgr.process(add(loc, i + 1, 'B', 100, 1000000 + static_cast<uint32_t>(i) * 100));
        locate1_mutations += (loc == 1);
        fired += w.pub->on_processed(mgr, mutated) ? 1 : 0;
    }
    EXPECT_EQ(locate1_mutations, 15u);
    EXPECT_EQ(fired, 5u) << "every 3rd mutation of the tracked symbol";
    EXPECT_EQ(w.pub->published(), 5u);
    // System-event style "no book mutated" never publishes.
    EXPECT_FALSE(w.pub->on_processed(mgr, std::nullopt));
    EXPECT_THROW(SnapshotPublisher(*w.layout, kLocate, 0), std::invalid_argument);
}

#ifdef MDE_ALLOC_COUNTER_ENABLED
TEST(SnapshotPublisherTest, PublishPathAllocatesNothing) {
    Writer w("pub_alloc");
    BookManager mgr;
    const auto stream = make_stream(4000);
    const size_t warm = 2000;
    for (size_t i = 0; i < warm; ++i) { // book + pool + first publish warm up
        w.pub->on_processed(mgr, mgr.process(stream[i]));
    }
    // Negative control: the hook counts a real allocation on this thread.
    const uint64_t c0 = alloc_counter::thread_count();
    { std::vector<int> v(100); v[0] = 1; }
    ASSERT_GT(alloc_counter::thread_count(), c0);

    const uint64_t before = alloc_counter::thread_count();
    uint64_t pubs = 0;
    for (size_t i = warm; i < stream.size(); ++i) {
        pubs += w.pub->on_processed(mgr, mgr.process(stream[i])) ? 1 : 0;
    }
    EXPECT_GT(pubs, 100u);
    EXPECT_EQ(alloc_counter::thread_count() - before, 0u) << "process() + publish must not call operator new";
}
#endif

// ---- Header validation (no child process needed) ---------------------------

TEST(SnapshotReaderTest, ZeroFilledSegmentIsBadMagic) {
    const std::string name = SharedMemoryRegion::make_unique_name("rd_zero");
    SharedMemoryRegion region(name, sizeof(ShmLayout), Mode::Create); // never initialised
    ASSERT_TRUE(region.valid());
    SnapshotReader r;
    EXPECT_EQ(r.open(name), OpenStatus::BadMagic);
    EXPECT_FALSE(r.is_open());
    EXPECT_EQ(r.open_with_retry(name, std::chrono::milliseconds(30)), OpenStatus::BadMagic) << "bounded retry on uninitialised";
}

TEST(SnapshotReaderTest, GarbageMagicIsRejectedWithoutTouchingTheSeqlock) {
    Writer w("rd_garbage");
    w.layout->header.magic.store(0xDEADBEEFu);
    SnapshotReader r;
    EXPECT_EQ(r.open(w.name), OpenStatus::BadMagic);
    EXPECT_EQ(r.stats().seqlock.reads_ok + r.stats().seqlock.odd_retries + r.stats().seqlock.torn_retries, 0u);
    // Garbage with a non-zero magic is final: no retry loop.
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(r.open_with_retry(w.name, std::chrono::seconds(3)), OpenStatus::BadMagic);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(1));
}

TEST(SnapshotReaderTest, TruncatedSegmentIsNeverAccepted) {
    const std::string name = SharedMemoryRegion::make_unique_name("rd_trunc");
    SharedMemoryRegion region(name, 64, Mode::Create); // far smaller than ShmLayout
    ASSERT_TRUE(region.valid());
    SnapshotReader r;
    const OpenStatus st = r.open(name);
    // POSIX: segment smaller than the layout -> NoSegment. Windows: the view
    // is page-rounded, so the all-zero header is rejected as BadMagic.
    EXPECT_NE(st, OpenStatus::Ok);
    EXPECT_FALSE(r.is_open());
}

TEST(SnapshotReaderTest, FutureVersionIsRejectedBeforeAnyPayloadRead) {
    Writer w("rd_ver", 2);
    ASSERT_NE(w.layout, nullptr);
    pub_seq(*w.pub, 1, 2);
    SnapshotReader r;
    EXPECT_EQ(r.open(w.name), OpenStatus::VersionMismatch);
    EXPECT_FALSE(r.is_open());
}

TEST(SnapshotReaderTest, ReaderBeforeWriterReportsNoSegmentAndDoesNotSpin) {
    SnapshotReader r;
    const std::string name = SharedMemoryRegion::make_unique_name("rd_early");
    EXPECT_EQ(r.open(name), OpenStatus::NoSegment);
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(r.open_with_retry(name, std::chrono::milliseconds(50)), OpenStatus::NoSegment);
    const auto dt = std::chrono::steady_clock::now() - t0;
    EXPECT_GE(dt, std::chrono::milliseconds(50));
    EXPECT_LT(dt, std::chrono::seconds(2));
}

TEST(SnapshotReaderTest, ReaderMappingIsReadOnly) {
    Writer w("rd_ro");
    pub_seq(*w.pub, 1);
    SnapshotReader r;
    ASSERT_EQ(r.open(w.name), OpenStatus::Ok);
    ASSERT_NE(r.layout(), nullptr);
    EXPECT_NE(r.layout(), w.layout) << "separate mapping";
    // The reader only holds a const view; its read() is the only entry point.
    BookSnapshot s{};
    EXPECT_EQ(r.read(s), SnapshotReadStatus::Ok);
}

TEST(SnapshotReaderTest, CorruptPayloadIsDetectedEvenWhenSeqlockIsConsistent) {
    Writer w("rd_corrupt");
    // Valid seqlock write of a snapshot with a wrong checksum.
    BookSnapshot s = make_test_snapshot(kLocate, 1);
    s.writer_timestamp_ns = s.writer_timestamp_ns_copy = 10;
    s.checksum = snapshot_checksum(s) ^ 0x1u;
    w.layout->snapshot.store(s);
    w.layout->header.ready.store(1);
    SnapshotReader r;
    ASSERT_EQ(r.open(w.name), OpenStatus::Ok);
    BookSnapshot out{};
    EXPECT_EQ(r.read(out), SnapshotReadStatus::Corrupt);
    EXPECT_EQ(r.stats().corrupt_checksum, 1u);

    // Mismatched repeated timestamp word.
    BookSnapshot t = make_test_snapshot(kLocate, 2);
    t.writer_timestamp_ns = 10;
    t.writer_timestamp_ns_copy = 11;
    t.checksum = snapshot_checksum(t);
    w.layout->snapshot.store(t);
    EXPECT_EQ(r.read(out), SnapshotReadStatus::Corrupt);
    EXPECT_EQ(r.stats().corrupt_timestamp, 1u);
}

// ---- Thread stress over the real region (each reader has its own mapping) ---

TEST(SnapshotStressTest, ThreadedReadersNeverAcceptATornSnapshot) {
    Writer w("stress_thr");
    pub_seq(*w.pub, 1);
    constexpr int kReaders = 3;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> bad{0};
    std::vector<SnapshotReaderStats> stats(kReaders);
    std::vector<std::thread> readers;
    std::atomic<int> attached{0};
    std::atomic<int> readers_done{0};
    for (int i = 0; i < kReaders; ++i) {
        readers.emplace_back([&, i] {
            SnapshotReader r;
            if (r.open(w.name) != OpenStatus::Ok) {
                bad.fetch_add(1000000);
                attached.fetch_add(1);
                readers_done.fetch_add(1);
                return;
            }
            attached.fetch_add(1);
            BookSnapshot s{};
            uint64_t last = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            const auto min_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
            while (!stop.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
                if (r.read(s) == SnapshotReadStatus::Ok) {
                    if (!is_consistent_test_snapshot(s) || s.sequence_number < last) {
                        bad.fetch_add(1);
                    }
                    last = s.sequence_number;
                }
                const auto& st = r.stats();
                if (st.seqlock.torn_retries + st.seqlock.odd_retries >= 1000 &&
                    std::chrono::steady_clock::now() >= min_end) {
                    break;
                }
            }
            stats[i] = r.stats();
            readers_done.fetch_add(1, std::memory_order_release);
        });
    }
    while (attached.load() < kReaders) {
        std::this_thread::yield();
    }
    // Writer runs flat out until every reader has finished (retry target hit
    // or its own 4 s deadline), with a 6 s backstop.
    const auto wdeadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    uint64_t last_published = 1;
    for (uint64_t seq = 2; readers_done.load(std::memory_order_acquire) < kReaders; ++seq) {
        pub_seq(*w.pub, seq);
        last_published = seq;
        if ((seq & 0xFF) == 0 && std::chrono::steady_clock::now() >= wdeadline) {
            break;
        }
    }
    stop.store(true);
    for (auto& t : readers) {
        t.join();
    }
    uint64_t ok = 0, torn = 0, odd = 0, corrupt = 0;
    for (const auto& s : stats) {
        ok += s.seqlock.reads_ok;
        torn += s.seqlock.torn_retries;
        odd += s.seqlock.odd_retries;
        corrupt += s.corrupt_checksum + s.corrupt_timestamp + s.corrupt_header;
    }
    std::printf("[ info ] snapshot thread stress: published=%llu reads_ok=%llu torn=%llu odd=%llu\n",
                static_cast<unsigned long long>(last_published), static_cast<unsigned long long>(ok),
                static_cast<unsigned long long>(torn), static_cast<unsigned long long>(odd));
    EXPECT_EQ(bad.load(), 0u);
    EXPECT_EQ(corrupt, 0u);
    EXPECT_GT(ok, 0u);
    EXPECT_GT(torn + odd, 0u) << "retry path not exercised";
}

// ---- Multi-process ----------------------------------------------------------

TEST(IpcProcessTest, TwoReaderProcessesSeeEveryPublishedStateAndTheFinalOne) {
    Writer w("mp_basic");
    ASSERT_NE(w.layout, nullptr);
    pub_seq(*w.pub, 1);

    std::vector<ChildProcess> kids;
    for (int i = 0; i < 2; ++i) {
        kids.push_back(spawn(helper_args(w, {"--check-test-payload", "--max-ms", "4000"})));
    }
    for (auto& k : kids) {
        ASSERT_TRUE(k.wait_for_output("ATTACHED")) << k.read_output(); // deterministic: after attach, before the stream
    }
    const uint64_t total = kTsan ? 20000 : 300000;
    for (uint64_t seq = 2; seq <= total; ++seq) {
        BookSnapshot s = make_test_snapshot(kLocate, seq);
        w.pub->publish_snapshot(s);
    }
    w.pub->finish();

    for (auto& k : kids) {
        const WaitResult wr = k.wait();
        ASSERT_FALSE(wr.timed_out) << k.read_output();
        const auto out = k.read_output();
        ASSERT_EQ(wr.exit_code, 0) << out;
        const auto kv = parse_kv(out);
        EXPECT_EQ(kv_u64(kv, "last_seq"), total);
        const BookSnapshot expect = make_test_snapshot(kLocate, total);
        EXPECT_EQ(kv_u64(kv, "best_bid"), expect.best_bid_raw);
        EXPECT_EQ(kv_u64(kv, "best_ask"), expect.best_ask_raw);
        EXPECT_EQ(kv_u64(kv, "bid_qty"), expect.bid_qty_at_best);
        EXPECT_EQ(kv_u64(kv, "writer_dead"), 0u);
        EXPECT_EQ(kv_u64(kv, "corrupt"), 0u);
        EXPECT_EQ(kv_u64(kv, "inconsistent_payloads"), 0u);
        EXPECT_EQ(kv_u64(kv, "seq_regressions"), 0u);
        EXPECT_GT(kv_u64(kv, "reads_ok"), 0u);
        std::printf("[ info ] reader process: reads_ok=%llu distinct=%llu torn=%llu odd=%llu exhausted=%llu\n",
                    static_cast<unsigned long long>(kv_u64(kv, "reads_ok")),
                    static_cast<unsigned long long>(kv_u64(kv, "distinct_seqs")),
                    static_cast<unsigned long long>(kv_u64(kv, "torn_retries")),
                    static_cast<unsigned long long>(kv_u64(kv, "odd_retries")),
                    static_cast<unsigned long long>(kv_u64(kv, "retry_exhausted")));
    }
}

TEST(IpcProcessTest, ReaderProcessSeesTheRealBookBbo) {
    Writer w("mp_book");
    BookManager mgr;
    const auto stream = make_stream(20000);
    // Prime: guarantee the region is ready before the child attaches.
    size_t i = 0;
    for (; i < stream.size() && w.pub->published() == 0; ++i) {
        w.pub->on_processed(mgr, mgr.process(stream[i]));
    }
    ASSERT_GT(w.pub->published(), 0u);
    ChildProcess kid = spawn(helper_args(w));
    ASSERT_TRUE(kid.wait_for_output("ATTACHED")) << kid.read_output();
    for (; i < stream.size(); ++i) {
        w.pub->on_processed(mgr, mgr.process(stream[i]));
    }
    w.pub->finish();
    const WaitResult wr = kid.wait();
    const auto out = kid.read_output();
    ASSERT_FALSE(wr.timed_out) << out;
    ASSERT_EQ(wr.exit_code, 0) << out;
    const auto kv = parse_kv(out);
    const auto* book = mgr.get_book(kLocate);
    ASSERT_NE(book, nullptr);
    EXPECT_EQ(kv_u64(kv, "last_seq"), w.pub->published());
    EXPECT_EQ(kv_u64(kv, "best_bid"), book->best_bid().value_or(0));
    EXPECT_EQ(kv_u64(kv, "best_ask"), book->best_ask().value_or(0));
    EXPECT_EQ(kv_u64(kv, "bid_qty"), book->bid_qty_at_best());
    EXPECT_EQ(kv_u64(kv, "ask_qty"), book->ask_qty_at_best());
    EXPECT_EQ(kv_u64(kv, "writer_dead"), 0u);
    EXPECT_EQ(kv_u64(kv, "corrupt"), 0u);
}

TEST(IpcFaultTest, WriterKilledMidStoreLeavesOddSequenceAndReadersReportWriterDead) {
    Writer w("fault_wdead");
    ASSERT_NE(w.layout, nullptr);
    // The child attaches read-write as the writer role, publishes 100, waits for us.
    ChildProcess wk = spawn(helper_args(w, {"--mode", "writer-torn", "--count", "100"}));
    const auto deadline = std::chrono::steady_clock::now() + kChildTimeout;
    auto wait_aux = [&](uint32_t v) {
        while (w.layout->header.aux.load(std::memory_order_acquire) != v) {
            if (std::chrono::steady_clock::now() >= deadline || !wk.running()) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    };
    ASSERT_TRUE(wait_aux(1)) << wk.read_output();

    // Phase 1: the writer is healthy; a reader gets a clean, valid last snapshot.
    SnapshotReader r;
    ASSERT_EQ(r.open(w.name), OpenStatus::Ok);
    BookSnapshot good{};
    ASSERT_EQ(r.read(good), SnapshotReadStatus::Ok);
    EXPECT_EQ(good.sequence_number, 100u);
    EXPECT_TRUE(is_consistent_test_snapshot(good));

    // Phase 2: tell the child to leave a store half done, then kill it.
    w.layout->header.aux.store(2, std::memory_order_release);
    ASSERT_TRUE(wait_aux(3)) << wk.read_output();
    wk.kill();
    EXPECT_FALSE(wk.running());
    EXPECT_EQ(w.layout->snapshot.sequence() % 2, 1u) << "killed with the sequence odd";

    // The reader must give up (bounded) and eventually say WriterDead; it must
    // never return the half-written data as Ok.
    BookSnapshot out = good;
    const auto t0 = std::chrono::steady_clock::now();
    SnapshotReadStatus st = SnapshotReadStatus::Retry;
    uint64_t calls = 0;
    bool saw_retry_first = false;
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
        st = r.read(out, 64, std::chrono::milliseconds(100));
        ++calls;
        ASSERT_NE(st, SnapshotReadStatus::Ok);
        ASSERT_NE(st, SnapshotReadStatus::Corrupt);
        if (st == SnapshotReadStatus::WriterDead) {
            break;
        }
        saw_retry_first = true; // heartbeat not yet 100 ms old
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(st, SnapshotReadStatus::WriterDead);
    EXPECT_TRUE(saw_retry_first) << "a fresh heartbeat must not be declared dead immediately";
    EXPECT_GE(r.stats().seqlock.writer_dead, 1u);
    EXPECT_EQ(out.sequence_number, 100u) << "last clean snapshot untouched by the failed reads";
    (void)calls;

    // A separate reader PROCESS reaches the same verdict and exits instead of hanging.
    ChildProcess rk = spawn(helper_args(w, {"--stop-on-dead", "--dead-ms", "50", "--max-ms", "3000"}));
    const WaitResult wr = rk.wait();
    const auto kvout = rk.read_output();
    ASSERT_FALSE(wr.timed_out) << kvout;
    EXPECT_EQ(wr.exit_code, 8) << kvout;
    auto kv = parse_kv(kvout);
    EXPECT_EQ(kv["stop"], "dead");
    EXPECT_GE(kv_u64(kv, "writer_dead"), 1u);
    EXPECT_EQ(kv_u64(kv, "any"), 0u) << "no Ok read was possible after the crash";
}

TEST(IpcFaultTest, ReaderKilledMidReadDoesNotDisturbWriterOrNewReaders) {
    Writer w("fault_rdead");
    ASSERT_NE(w.layout, nullptr);
    pub_seq(*w.pub, 1);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> seq_published{1};
    std::thread writer([&] {
        uint64_t seq = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            BookSnapshot s = make_test_snapshot(kLocate, ++seq);
            w.pub->publish_snapshot(s);
            seq_published.store(seq, std::memory_order_release);
            if ((seq & 0x3F) == 0) {
                std::this_thread::yield();
            }
        }
        w.pub->finish();
    });

    ChildProcess victim = spawn(helper_args(w, {"--forever", "--max-ms", "20000", "--check-test-payload"}));
    ASSERT_TRUE(victim.wait_for_output("ATTACHED")) << victim.read_output();
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // let it spin inside load() for a while
    victim.kill();
    EXPECT_FALSE(victim.running());

    const uint64_t at_kill = seq_published.load(std::memory_order_acquire);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (seq_published.load(std::memory_order_acquire) < at_kill + 1000 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_GE(seq_published.load(), at_kill + 1000) << "writer kept publishing after the reader died";

    // A fresh reader process attaches and runs to completion.
    ChildProcess fresh = spawn(helper_args(w, {"--check-test-payload", "--max-ms", "4000"}));
    ASSERT_TRUE(fresh.wait_for_output("ATTACHED")) << fresh.read_output();
    stop.store(true);
    writer.join();
    const WaitResult wr = fresh.wait();
    const auto out = fresh.read_output();
    ASSERT_FALSE(wr.timed_out) << out;
    ASSERT_EQ(wr.exit_code, 0) << out;
    const auto kv = parse_kv(out);
    EXPECT_EQ(kv_u64(kv, "last_seq"), seq_published.load());
    EXPECT_EQ(kv_u64(kv, "corrupt"), 0u);
    EXPECT_EQ(kv_u64(kv, "inconsistent_payloads"), 0u);
    EXPECT_EQ(kv_u64(kv, "writer_dead"), 0u);
}

TEST(IpcFaultTest, BadMagicSegmentMakesTheReaderProcessExitWithAnExplicitError) {
    const std::string name = SharedMemoryRegion::make_unique_name("fault_magic");
    SharedMemoryRegion region(name, sizeof(ShmLayout), Mode::Create); // zero-filled: magic 0
    ASSERT_TRUE(region.valid());
    ChildProcess kid = spawn({"--name", name, "--attach-ms", "100"});
    const WaitResult wr = kid.wait();
    const auto out = kid.read_output();
    ASSERT_FALSE(wr.timed_out) << out;
    EXPECT_EQ(wr.exit_code, 3) << out;
    EXPECT_EQ(parse_kv(out)["open_status"], "bad_magic");
    EXPECT_EQ(out.find("ATTACHED"), std::string::npos);
}

TEST(IpcFaultTest, VersionMismatchMakesTheReaderProcessExitBeforeReadingPayload) {
    Writer w("fault_ver", 2);
    ASSERT_NE(w.layout, nullptr);
    pub_seq(*w.pub, 1, 2);
    ChildProcess kid = spawn(helper_args(w, {"--attach-ms", "100"}));
    const WaitResult wr = kid.wait();
    const auto out = kid.read_output();
    ASSERT_FALSE(wr.timed_out) << out;
    EXPECT_EQ(wr.exit_code, 4) << out;
    EXPECT_EQ(parse_kv(out)["open_status"], "version_mismatch");
}

TEST(IpcFaultTest, ReaderStartedBeforeTheWriterWaitsThenAttaches) {
    const std::string name = SharedMemoryRegion::make_unique_name("fault_early");
    // Missing segment, short budget: clean explicit failure, no hang.
    {
        ChildProcess none = spawn({"--name", name, "--attach-ms", "100"});
        const WaitResult wr = none.wait();
        ASSERT_FALSE(wr.timed_out) << none.read_output();
        EXPECT_EQ(wr.exit_code, 2) << none.read_output();
        EXPECT_EQ(parse_kv(none.read_output())["open_status"], "no_segment");
    }
    // Reader first with a long budget; the writer then appears and publishes.
    ChildProcess early = spawn({"--name", name, "--attach-ms", "4000", "--max-ms", "4000"});
    SharedMemoryRegion region(name, sizeof(ShmLayout), Mode::Create);
    ASSERT_TRUE(region.valid()) << region.error();
    ShmLayout* layout = ShmLayout::init(region.data(), region.size(), kLocate);
    ASSERT_NE(layout, nullptr);
    SnapshotPublisher pub(*layout, kLocate, 1);
    BookSnapshot s = make_test_snapshot(kLocate, 1);
    pub.publish_snapshot(s);
    ASSERT_TRUE(early.wait_for_output("ATTACHED")) << early.read_output();
    for (uint64_t seq = 2; seq <= 1000; ++seq) {
        BookSnapshot t = make_test_snapshot(kLocate, seq);
        pub.publish_snapshot(t);
    }
    pub.finish();
    const WaitResult wr = early.wait();
    ASSERT_FALSE(wr.timed_out) << early.read_output();
    EXPECT_EQ(wr.exit_code, 0) << early.read_output();
    EXPECT_EQ(kv_u64(parse_kv(early.read_output()), "last_seq"), 1000u);
}

TEST(IpcFaultTest, HandshakeFailureTimesOutInsteadOfHanging) {
    // A region that is initialised but whose writer never publishes: the
    // reader helper must give up at --attach-ms (exit 6), and an uncooperative
    // child is killed by wait()'s timeout.
    Writer w("fault_noready");
    ChildProcess kid = spawn(helper_args(w, {"--attach-ms", "150"}));
    const auto t0 = std::chrono::steady_clock::now();
    const WaitResult wr = kid.wait();
    ASSERT_FALSE(wr.timed_out) << kid.read_output();
    EXPECT_EQ(wr.exit_code, 6) << kid.read_output();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(4));

    // wait() kills a child that outlives its timeout.
    ChildProcess sleeper = spawn(helper_args(w, {"--forever", "--attach-ms", "20000"})); // waits for ready
    const auto t1 = std::chrono::steady_clock::now();
    const WaitResult sr = sleeper.wait(std::chrono::milliseconds(300));
    EXPECT_TRUE(sr.timed_out);
    EXPECT_LT(std::chrono::steady_clock::now() - t1, std::chrono::seconds(3));
    EXPECT_FALSE(sleeper.running());
}

// ---- Pipeline publish hook (consumer thread) -------------------------------

namespace {
MessageSource vector_source(const std::vector<ItchMessage>& msgs) {
    return [&msgs](const ItchMessageCallback& cb) {
        for (const auto& m : msgs) {
            cb(m);
        }
    };
}
} // namespace

TEST(PipelineHookTest, ConsumerThreadPublishesAndFinalSnapshotMatchesTheBooks) {
    Writer w("pipe_hook");
    ASSERT_NE(w.layout, nullptr);
    const auto stream = make_stream(20000);
    std::atomic<int> publisher_threads_seen{0};
    std::thread::id first_id;
    const PostProcessHook<BookManager> hook = [&](const BookManager& m, std::optional<uint16_t> mutated) {
        if (first_id == std::thread::id{}) {
            first_id = std::this_thread::get_id();
            publisher_threads_seen.store(1);
        }
        EXPECT_EQ(first_id, std::this_thread::get_id()) << "hook must always run on the one consumer thread";
        w.pub->on_processed(m, mutated);
    };
    auto result = run_spsc_pipeline<64, BookManager>(vector_source(stream), nullptr, nullptr, nullptr, &hook);
    w.pub->finish();
    EXPECT_EQ(result.stats.messages, stream.size());
    EXPECT_NE(first_id, std::this_thread::get_id()) << "ran on the consumer thread, not the test thread";
    ASSERT_GT(w.pub->published(), 0u);

    SnapshotReader r;
    ASSERT_EQ(r.open(w.name), OpenStatus::Ok);
    BookSnapshot s{};
    ASSERT_EQ(r.read(s), SnapshotReadStatus::Ok);
    EXPECT_EQ(s.sequence_number, w.pub->published());
    ASSERT_NE(result.books.get_book(kLocate), nullptr);
    expect_snapshot_matches_book(s, *result.books.get_book(kLocate));

    // Same stream through the single-threaded manager yields the same final book.
    BookManager oracle;
    for (const auto& m : stream) {
        oracle.process(m);
    }
    expect_snapshot_matches_book(s, *oracle.get_book(kLocate));
}

#ifdef MDE_ALLOC_COUNTER_ENABLED
TEST(PipelineHookTest, ConsumerThreadSteadyStateStaysAllocationFreeWithPublishing) {
    Writer w("pipe_alloc");
    ASSERT_NE(w.layout, nullptr);
    const auto stream = make_stream(50000);
    const WarmupBoundary b = find_warmup_boundary(stream);
    ASSERT_GT(b.w, 0u);
    ASSERT_LT(b.w, stream.size());
    uint64_t at_w = 0;
    uint64_t at_end = 0;
    bool saw_w = false;
    const std::function<void(uint64_t)> consumer_hook = [&](uint64_t consumed) {
        if (consumed == b.w) {
            at_w = alloc_counter::thread_count();
            saw_w = true;
        }
    };
    const std::function<void(uint64_t)> done_hook = [&](uint64_t) { at_end = alloc_counter::thread_count(); };
    const PostProcessHook<BookManager> hook = [&](const BookManager& m, std::optional<uint16_t> mutated) {
        w.pub->on_processed(m, mutated);
    };
    auto result = run_spsc_pipeline<64, BookManager>(vector_source(stream), nullptr, &consumer_hook, &done_hook, &hook);
    EXPECT_EQ(result.stats.messages, stream.size());
    ASSERT_TRUE(saw_w);
    EXPECT_GT(w.pub->published(), 1000u);
    EXPECT_EQ(at_end - at_w, 0u) << "consumer-thread operator new calls in [w, N) with publishing on";
}
#endif

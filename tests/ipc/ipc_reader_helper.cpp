// Stage 9 child process, spawned by test_ipc_snapshot.cpp and bench_ipc.cpp.
//
//   --mode read   (default) attach READ-ONLY, read until the writer sets
//                 `done`, print key=value results. Never writes shared memory.
//   --mode writer-torn  attach read-write as a second "writer" role, publish N
//                 snapshots, then abandon a store with the sequence odd (the
//                 state of a writer killed mid-store) and wait to be killed.
//
// Handshake is through the shared region (header.ready / done / aux); the
// only child -> parent text signal is the line "ATTACHED", printed after the
// segment was opened, validated and the writer's first publish was seen.
// Every wait here is bounded, so a broken peer makes the helper exit with a
// distinct non-zero code rather than hang.
//
// Exit codes: 0 ok; 2 no segment; 3 bad magic; 4 version mismatch;
// 5 size mismatch; 6 writer never became ready; 7 loop timeout;
// 8 stopped on WriterDead (only with --stop-on-dead; results still printed);
// 9 usage error; 10 writer-torn handshake failure.

#include "ipc/book_snapshot_shm.h"
#include "ipc/shared_memory.h"
#include "ipc/snapshot_publisher.h"
#include "ipc/snapshot_reader.h"
#include "ipc_test_helpers.h"
#include "pipeline/latency_histogram.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>

using namespace mde;
using namespace mde::ipc;

namespace {

std::map<std::string, std::string> parse_args(int argc, char** argv) {
    std::map<std::string, std::string> a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k.rfind("--", 0) != 0) {
            continue;
        }
        k = k.substr(2);
        if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
            a[k] = argv[++i];
        } else {
            a[k] = "1";
        }
    }
    return a;
}

uint64_t arg_u64(const std::map<std::string, std::string>& a, const char* k, uint64_t dflt) {
    const auto it = a.find(k);
    return it == a.end() ? dflt : std::stoull(it->second);
}

int open_exit_code(OpenStatus s) {
    switch (s) {
    case OpenStatus::Ok: return 0;
    case OpenStatus::NoSegment: return 2;
    case OpenStatus::BadMagic: return 3;
    case OpenStatus::VersionMismatch: return 4;
    case OpenStatus::SizeMismatch: return 5;
    }
    return 9;
}

int run_read(const std::map<std::string, std::string>& args) {
    const std::string name = args.at("name");
    const auto attach_ms = std::chrono::milliseconds(arg_u64(args, "attach-ms", 2000));
    const auto max_ms = std::chrono::milliseconds(arg_u64(args, "max-ms", 4000));
    const auto dead_ms = std::chrono::milliseconds(arg_u64(args, "dead-ms", 500));
    const bool stop_on_dead = args.count("stop-on-dead") != 0;
    const bool forever = args.count("forever") != 0; // run until max-ms or killed, ignoring `done`

    SnapshotReader r;
    const OpenStatus os = r.open_with_retry(name, attach_ms);
    std::printf("open_status=%s\n", to_string(os));
    if (os != OpenStatus::Ok) {
        std::fflush(stdout);
        return open_exit_code(os);
    }
    if (!r.wait_ready(attach_ms)) {
        std::printf("ready=0\n");
        std::fflush(stdout);
        return 6;
    }
    std::printf("ready=1\nATTACHED\n");
    std::fflush(stdout);

    LatencyHistogram lat;
    BookSnapshot s{};
    BookSnapshot last{};
    uint64_t last_seq = 0;
    uint64_t distinct = 0;
    uint64_t regressions = 0;
    uint64_t inconsistent = 0;
    bool any = false;
    const char* stop = "timeout";
    int code = 7;
    const auto deadline = std::chrono::steady_clock::now() + max_ms;
    while (std::chrono::steady_clock::now() < deadline) {
        const bool done_seen = !forever && r.writer_done(); // sampled BEFORE the read
        const SnapshotReadStatus st = r.read(s, 64, dead_ms);
        if (st == SnapshotReadStatus::Ok) {
            if (!any || s.sequence_number != last_seq) {
                const int64_t now = steady_now_ns();
                lat.record(now - static_cast<int64_t>(s.writer_timestamp_ns));
                ++distinct;
            }
            if (any && s.sequence_number < last_seq) {
                ++regressions;
            }
            if (args.count("check-test-payload") != 0 && !testing::is_consistent_test_snapshot(s)) {
                ++inconsistent;
            }
            last_seq = s.sequence_number;
            last = s;
            any = true;
            if (done_seen) {
                stop = "done";
                code = 0;
                break;
            }
        } else if (st == SnapshotReadStatus::WriterDead && stop_on_dead) {
            stop = "dead";
            code = 8;
            break;
        }
    }
    const SnapshotReaderStats& rs = r.stats();
    std::printf("stop=%s\n", stop);
    std::printf("any=%d\n", any ? 1 : 0);
    std::printf("last_seq=%llu\n", static_cast<unsigned long long>(last.sequence_number));
    std::printf("best_bid=%u\nbest_ask=%u\nbid_qty=%u\nask_qty=%u\n", last.best_bid_raw, last.best_ask_raw,
                last.bid_qty_at_best, last.ask_qty_at_best);
    std::printf("bid_depth=%u\nask_depth=%u\n", last.bid_depth_count, last.ask_depth_count);
    std::printf("distinct_seqs=%llu\n", static_cast<unsigned long long>(distinct));
    std::printf("seq_regressions=%llu\n", static_cast<unsigned long long>(regressions));
    std::printf("inconsistent_payloads=%llu\n", static_cast<unsigned long long>(inconsistent));
    std::printf("reads_ok=%llu\n", static_cast<unsigned long long>(rs.seqlock.reads_ok));
    std::printf("torn_retries=%llu\n", static_cast<unsigned long long>(rs.seqlock.torn_retries));
    std::printf("odd_retries=%llu\n", static_cast<unsigned long long>(rs.seqlock.odd_retries));
    std::printf("retry_exhausted=%llu\n", static_cast<unsigned long long>(rs.seqlock.retry_exhausted));
    std::printf("writer_dead=%llu\n", static_cast<unsigned long long>(rs.seqlock.writer_dead));
    std::printf("corrupt=%llu\n",
                static_cast<unsigned long long>(rs.corrupt_checksum + rs.corrupt_timestamp + rs.corrupt_header));
    std::printf("lat_samples=%llu\n", static_cast<unsigned long long>(lat.total_count()));
    std::printf("lat_p50_ns=%llu\nlat_p99_ns=%llu\nlat_max_ns=%llu\nlat_clamped=%llu\n",
                static_cast<unsigned long long>(lat.percentile(50)), static_cast<unsigned long long>(lat.percentile(99)),
                static_cast<unsigned long long>(lat.max()), static_cast<unsigned long long>(lat.clamped_count()));
    std::fflush(stdout);
    return code;
}

// aux phases: 1 = child published N snapshots; parent sets 2 = go torn;
// 3 = child left the sequence odd.
int run_writer_torn(const std::map<std::string, std::string>& args) {
    const std::string name = args.at("name");
    const uint64_t n = arg_u64(args, "count", 100);
    SharedMemoryRegion region(name, sizeof(ShmLayout), SharedMemoryRegion::Mode::Open);
    if (!region.valid()) {
        std::printf("error=%s\n", region.error().c_str());
        return 10;
    }
    auto* layout = static_cast<ShmLayout*>(region.data());
    if (layout->header.magic.load(std::memory_order_acquire) != kSnapshotMagic) {
        return 10;
    }
    SnapshotPublisher pub(*layout, 1, 1);
    for (uint64_t i = 1; i <= n; ++i) {
        BookSnapshot s = testing::make_test_snapshot(1, i);
        pub.publish_snapshot(s);
    }
    layout->header.aux.store(1, std::memory_order_release);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (layout->header.aux.load(std::memory_order_acquire) != 2) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return 10;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BookSnapshot torn = testing::make_test_snapshot(1, n + 1);
    torn.writer_timestamp_ns = torn.writer_timestamp_ns_copy = static_cast<uint64_t>(steady_now_ns());
    torn.checksum = snapshot_checksum(torn);
    layout->snapshot.begin_store_and_abandon_for_test(torn); // sequence now odd, data half-written
    layout->header.aux.store(3, std::memory_order_release);
    // Wait to be killed; self-exit bounded so a broken parent cannot leak us.
    std::this_thread::sleep_for(std::chrono::seconds(20));
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const auto args = parse_args(argc, argv);
    if (args.count("name") == 0) {
        std::fprintf(stderr, "usage: ipc_reader_helper --name <segment> [--mode read|writer-torn] ...\n");
        return 9;
    }
    const std::string mode = args.count("mode") != 0 ? args.at("mode") : "read";
    try {
        if (mode == "read") {
            return run_read(args);
        }
        if (mode == "writer-torn") {
            return run_writer_torn(args);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "helper exception: %s\n", e.what());
        return 9;
    }
    return 9;
}

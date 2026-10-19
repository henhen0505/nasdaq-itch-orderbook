#pragma once

#include "orderbook/book_manager.h"
#include "parser/binary_reader.h"
#include "parser/itch_messages.h"
#include "parser/itch_parser.h"
#include "pipeline/latency_histogram.h"
#include "pipeline/spsc_queue.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace mde {

// A message source drives `callback` once per message, in order, on the
// calling thread. It may throw: BufferUnderrunError is the expected clean
// stop for a truncated file; anything else is a failure that the runners
// propagate to the caller.
using MessageSource = std::function<void(const ItchMessageCallback&)>;

// Reads `path` fully inside the source call, then parses it.
MessageSource make_file_source(std::string path);
// Parses an already-resident buffer (which must outlive the source).
MessageSource make_buffer_source(const std::vector<uint8_t>& buffer);

struct PipelineStats {
    size_t messages = 0;          // messages applied to the book
    bool truncated = false;       // source ended with BufferUnderrunError
    double elapsed_seconds = 0.0; // start barrier release -> both threads joined
    uint64_t max_occupancy = 0;   // queue high-water mark seen by the consumer (lower bound)
    uint64_t empty_polls = 0;     // consumer found the queue empty
    uint64_t full_spins = 0;      // producer found the queue full (backpressure, never drops)
};

template <typename Manager>
struct PipelineResultT {
    Manager books;
    PipelineStats stats;
};
using PipelineResult = PipelineResultT<BookManager>;
using StdPipelineResult = PipelineResultT<StdBookManager>;

constexpr size_t kDefaultQueueCapacity = 4096;

// Parse and apply on one thread. Baseline.
template <typename Manager = BookManager>
PipelineResultT<Manager> run_single_threaded(const MessageSource& source);

// Parser thread -> SpscQueue -> book thread. A full queue is waited out
// (spin + yield), never dropped. A non-BufferUnderrunError exception from the
// source is rethrown to the caller after both threads are joined; if
// `partial_stats` is non-null it receives the stats gathered up to that point.
//
// `consumer_hook` (test seam, may be null) is called on the consumer thread
// with the number of messages already applied, before each message is applied;
// it may throw to simulate a consumer failure.
//
// `consumer_done_hook` (test/bench seam, may be null) is called once on the
// consumer thread with the total number of messages applied, after the last
// message is applied (not called if the consumer failed). Together with
// `consumer_hook` it brackets a window on the consumer thread (Stage 8a:
// thread_local allocation counting).
//
// `post_process_hook` (Stage 9 publish seam, may be null) is called on the
// consumer thread immediately after each Manager::process() with the manager
// and process()'s return value (the stock_locate that was mutated, or nullopt).
// The shared-memory SnapshotPublisher plugs in here. Invoking a std::function
// does not allocate; the hook must not either (asserted for the publisher in
// tests/ipc/test_ipc_snapshot.cpp).
template <typename Manager>
using PostProcessHook = std::function<void(const Manager&, std::optional<uint16_t>)>;
template <size_t Capacity = kDefaultQueueCapacity, typename Manager = BookManager>
PipelineResultT<Manager> run_spsc_pipeline(const MessageSource& source, PipelineStats* partial_stats = nullptr,
                                 const std::function<void(uint64_t)>* consumer_hook = nullptr,
                                 const std::function<void(uint64_t)>* consumer_done_hook = nullptr,
                                 const PostProcessHook<Manager>* post_process_hook = nullptr);

// ---- Stage 8b: instrumented pipeline --------------------------------------

// Queue slot for the latency pipeline: the parsed message plus the producer's
// steady_clock reading (ns). This makes a slot larger than the bare ItchMessage
// slot of run_spsc_pipeline, so throughput of run_latency_pipeline is NOT
// comparable with Stages 6/7/8a (different element size); only the observer
// effect comparison in bench_latency is meaningful, and it includes this size
// change as part of "instrumentation".
struct TimestampedMessage {
    ItchMessage msg;
    int64_t producer_ns; // steady_clock::now() since epoch, in ns, after parse and before enqueue
};
static_assert(std::is_trivially_copyable_v<TimestampedMessage>, "must be valid for the SPSC ring");

template <typename Manager>
struct LatencyResultT {
    Manager books;
    PipelineStats stats;
    // Per-message producer-timestamp -> consumer-after-process() delta. Fixed
    // size, constructed with the result, i.e. before the timed window.
    LatencyHistogram histogram;
    // Service time, measured entirely on the consumer thread: steady_clock read
    // immediately before BookManager::process() (after dequeue and after the
    // test hook) -> read immediately after it returns. Excludes queue wait.
    // Two clock reads (~20-40 ns) bracket a sub-microsecond operation, so values
    // near the clock cost are not meaningful; on MSVC steady_clock ticks at 100 ns
    // and this metric is unusable (mostly clamped zeros).
    LatencyHistogram service_histogram;
};
using LatencyResult = LatencyResultT<BookManager>;

namespace detail {
inline int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace detail

// Same topology and failure semantics as run_spsc_pipeline, plus a producer
// timestamp per message and a consumer-side histogram of
// (consumer time after process()) - (producer time after parse). The producer
// stamps BEFORE its first push attempt, so a full-queue wait is included.
// Closed-loop replay: this is per-message service time under backpressure, not
// response time under a fixed arrival rate (coordinated omission does not
// apply, and the result does not predict latency under a rate-driven feed).
// Hooks are the same test/bench seams as run_spsc_pipeline.
template <size_t Capacity = kDefaultQueueCapacity, typename Manager = BookManager>
LatencyResultT<Manager> run_latency_pipeline(const MessageSource& source, PipelineStats* partial_stats = nullptr,
                                             const std::function<void(uint64_t)>* consumer_hook = nullptr,
                                             const std::function<void(uint64_t)>* consumer_done_hook = nullptr);

// Same topology with a mutex + condition_variable bounded std::queue.
PipelineResult run_mutex_pipeline(const MessageSource& source, size_t capacity = kDefaultQueueCapacity,
                                  PipelineStats* partial_stats = nullptr);

// Correctness oracle: compares every stock_locate's book on best_bid,
// best_ask, bid_qty_at_best, ask_qty_at_best, unresolved_reference_count and
// quantity_anomaly_count. Returns an empty string if identical, otherwise a
// description of the first difference.
// Works across manager types (StdBookManager vs BookManager).
template <typename ManagerA, typename ManagerB>
std::string compare_books(const ManagerA& a, const ManagerB& b);

namespace detail {

// Two-thread start barrier: each thread calls arrive_and_wait(); the
// coordinator calls wait_ready(n), reads the clock, then release().
class StartBarrier {
public:
    void arrive_and_wait() {
        ready_.fetch_add(1, std::memory_order_acq_rel);
        while (!go_.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
    void wait_ready(int n) const {
        while (ready_.load(std::memory_order_acquire) < n) {
            std::this_thread::yield();
        }
    }
    void release() { go_.store(true, std::memory_order_release); }

private:
    std::atomic<int> ready_{0};
    std::atomic<bool> go_{false};
};

// Thrown inside the producer's callback to unwind the source when the
// consumer has failed (so the producer never spins on a queue nobody drains).
struct ConsumerAborted {};

} // namespace detail

template <size_t Capacity, typename Manager>
PipelineResultT<Manager> run_spsc_pipeline(const MessageSource& source, PipelineStats* partial_stats,
                                 const std::function<void(uint64_t)>* consumer_hook,
                                 const std::function<void(uint64_t)>* consumer_done_hook,
                                 const PostProcessHook<Manager>* post_process_hook) {
    static_assert(std::is_trivially_copyable_v<ItchMessage>, "ItchMessage must be trivially copyable for the ring");
    using Queue = SpscQueue<ItchMessage, Capacity>;

    // Allocated once, up front; the queue machinery never allocates after this.
    auto queue = std::make_unique<Queue>();
    PipelineResultT<Manager> result;
    detail::StartBarrier barrier;
    std::atomic<bool> done{false};
    std::atomic<bool> consumer_failed{false};
    std::exception_ptr producer_error;
    std::exception_ptr consumer_error;
    uint64_t produced = 0; // producer-thread local until join
    uint64_t consumed = 0; // consumer-thread local until join
    bool truncated = false;

    std::thread producer([&] {
        barrier.arrive_and_wait();
        try {
            source([&](const ItchMessage& msg) {
                unsigned spins = 0;
                while (!queue->try_push(msg)) {
                    if (consumer_failed.load(std::memory_order_acquire)) {
                        throw detail::ConsumerAborted{};
                    }
                    if ((++spins & 63u) == 0) {
                        std::this_thread::yield();
                    }
                }
                ++produced;
            });
        } catch (const BufferUnderrunError&) {
            truncated = true; // expected stop; everything parsed so far is already published
        } catch (const detail::ConsumerAborted&) {
            // consumer_error carries the real failure
        } catch (...) {
            producer_error = std::current_exception();
        }
        done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        barrier.arrive_and_wait();
        try {
            ItchMessage msg;
            unsigned spins = 0;
            for (;;) {
                if (queue->try_pop(msg)) {
                    if (consumer_hook != nullptr) {
                        (*consumer_hook)(consumed);
                    }
                    {
                        const auto mutated = result.books.process(msg);
                        if (post_process_hook != nullptr) {
                            (*post_process_hook)(result.books, mutated);
                        }
                    }
                    ++consumed;
                    continue;
                }
                if (done.load(std::memory_order_acquire)) {
                    // Producer finished: re-check once, since items may have
                    // been published between the failed pop and the done load.
                    if (queue->try_pop(msg)) {
                        if (consumer_hook != nullptr) {
                            (*consumer_hook)(consumed);
                        }
                        {
                            const auto mutated = result.books.process(msg);
                            if (post_process_hook != nullptr) {
                                (*post_process_hook)(result.books, mutated);
                            }
                        }
                        ++consumed;
                        continue;
                    }
                    break;
                }
                if ((++spins & 63u) == 0) {
                    std::this_thread::yield();
                }
            }
            if (consumer_done_hook != nullptr) {
                (*consumer_done_hook)(consumed);
            }
        } catch (...) {
            consumer_error = std::current_exception();
            consumer_failed.store(true, std::memory_order_release);
        }
    });

    barrier.wait_ready(2);
    const auto start = std::chrono::steady_clock::now();
    barrier.release();
    producer.join();
    consumer.join();
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;

    PipelineStats stats;
    stats.messages = static_cast<size_t>(consumed);
    stats.truncated = truncated;
    stats.elapsed_seconds = elapsed.count();
    stats.max_occupancy = queue->max_occupancy();
    stats.empty_polls = queue->empty_polls();
    stats.full_spins = queue->full_spins();

    if (consumer_error || producer_error) {
        if (partial_stats != nullptr) {
            *partial_stats = stats;
        }
        std::rethrow_exception(consumer_error ? consumer_error : producer_error);
    }
    if (produced != consumed) {
        throw std::logic_error("run_spsc_pipeline: produced != consumed (message lost)");
    }
    result.stats = stats;
    return result;
}

template <size_t Capacity, typename Manager>
LatencyResultT<Manager> run_latency_pipeline(const MessageSource& source, PipelineStats* partial_stats,
                                             const std::function<void(uint64_t)>* consumer_hook,
                                             const std::function<void(uint64_t)>* consumer_done_hook) {
    using Queue = SpscQueue<TimestampedMessage, Capacity>;

    auto queue = std::make_unique<Queue>(); // allocated once, up front
    LatencyResultT<Manager> result;         // histogram storage lives here, before the timed window
    detail::StartBarrier barrier;
    std::atomic<bool> done{false};
    std::atomic<bool> consumer_failed{false};
    std::exception_ptr producer_error;
    std::exception_ptr consumer_error;
    uint64_t produced = 0;
    uint64_t consumed = 0;
    bool truncated = false;

    std::thread producer([&] {
        barrier.arrive_and_wait();
        try {
            source([&](const ItchMessage& msg) {
                TimestampedMessage tm{msg, detail::steady_now_ns()};
                unsigned spins = 0;
                while (!queue->try_push(tm)) {
                    if (consumer_failed.load(std::memory_order_acquire)) {
                        throw detail::ConsumerAborted{};
                    }
                    if ((++spins & 63u) == 0) {
                        std::this_thread::yield();
                    }
                }
                ++produced;
            });
        } catch (const BufferUnderrunError&) {
            truncated = true;
        } catch (const detail::ConsumerAborted&) {
        } catch (...) {
            producer_error = std::current_exception();
        }
        done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        barrier.arrive_and_wait();
        try {
            TimestampedMessage tm;
            unsigned spins = 0;
            auto apply = [&] {
                if (consumer_hook != nullptr) {
                    (*consumer_hook)(consumed);
                }
                const int64_t t_start = detail::steady_now_ns();
                result.books.process(tm.msg);
                const int64_t t_end = detail::steady_now_ns();
                result.service_histogram.record(t_end - t_start);
                result.histogram.record(t_end - tm.producer_ns);
                ++consumed;
            };
            for (;;) {
                if (queue->try_pop(tm)) {
                    apply();
                    continue;
                }
                if (done.load(std::memory_order_acquire)) {
                    if (queue->try_pop(tm)) {
                        apply();
                        continue;
                    }
                    break;
                }
                if ((++spins & 63u) == 0) {
                    std::this_thread::yield();
                }
            }
            if (consumer_done_hook != nullptr) {
                (*consumer_done_hook)(consumed);
            }
        } catch (...) {
            consumer_error = std::current_exception();
            consumer_failed.store(true, std::memory_order_release);
        }
    });

    barrier.wait_ready(2);
    const auto start = std::chrono::steady_clock::now();
    barrier.release();
    producer.join();
    consumer.join();
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;

    PipelineStats stats;
    stats.messages = static_cast<size_t>(consumed);
    stats.truncated = truncated;
    stats.elapsed_seconds = elapsed.count();
    stats.max_occupancy = queue->max_occupancy();
    stats.empty_polls = queue->empty_polls();
    stats.full_spins = queue->full_spins();

    if (consumer_error || producer_error) {
        if (partial_stats != nullptr) {
            *partial_stats = stats;
        }
        std::rethrow_exception(consumer_error ? consumer_error : producer_error);
    }
    if (produced != consumed) {
        throw std::logic_error("run_latency_pipeline: produced != consumed (message lost)");
    }
    result.stats = stats;
    return result;
}

} // namespace mde

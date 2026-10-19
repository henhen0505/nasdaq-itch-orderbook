#include "pipeline/pipeline.h"

#include <condition_variable>
#include <mutex>
#include <queue>
#include <sstream>

namespace mde {

MessageSource make_file_source(std::string path) {
    return [path = std::move(path)](const ItchMessageCallback& cb) { parse_file(path, cb); };
}

MessageSource make_buffer_source(const std::vector<uint8_t>& buffer) {
    return [&buffer](const ItchMessageCallback& cb) { parse_buffer(buffer.data(), buffer.size(), cb); };
}

template <typename Manager>
PipelineResultT<Manager> run_single_threaded(const MessageSource& source) {
    PipelineResultT<Manager> result;
    size_t count = 0;
    const auto start = std::chrono::steady_clock::now();
    try {
        source([&](const ItchMessage& msg) {
            result.books.process(msg);
            ++count;
        });
    } catch (const BufferUnderrunError&) {
        result.stats.truncated = true;
    }
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    result.stats.messages = count;
    result.stats.elapsed_seconds = elapsed.count();
    return result;
}

PipelineResult run_mutex_pipeline(const MessageSource& source, size_t capacity, PipelineStats* partial_stats) {
    if (capacity == 0) {
        throw std::invalid_argument("run_mutex_pipeline: capacity must be > 0");
    }
    PipelineResult result;
    detail::StartBarrier barrier;

    std::mutex mu;
    std::condition_variable not_empty;
    std::condition_variable not_full;
    std::queue<ItchMessage> q; // guarded by mu, as are the flags/counters below
    bool done = false;
    bool consumer_failed = false;
    uint64_t max_occupancy = 0;
    uint64_t empty_waits = 0;
    uint64_t full_waits = 0;
    uint64_t produced = 0;
    uint64_t consumed = 0; // consumer-thread local until join
    bool truncated = false;
    std::exception_ptr producer_error;
    std::exception_ptr consumer_error;

    std::thread producer([&] {
        barrier.arrive_and_wait();
        try {
            source([&](const ItchMessage& msg) {
                std::unique_lock<std::mutex> lock(mu);
                while (q.size() >= capacity && !consumer_failed) {
                    ++full_waits;
                    not_full.wait(lock);
                }
                if (consumer_failed) {
                    throw detail::ConsumerAborted{};
                }
                q.push(msg);
                if (q.size() > max_occupancy) {
                    max_occupancy = q.size();
                }
                ++produced;
                lock.unlock();
                not_empty.notify_one();
            });
        } catch (const BufferUnderrunError&) {
            truncated = true;
        } catch (const detail::ConsumerAborted&) {
            // consumer_error carries the real failure
        } catch (...) {
            producer_error = std::current_exception();
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            done = true;
        }
        not_empty.notify_one();
    });

    std::thread consumer([&] {
        barrier.arrive_and_wait();
        try {
            for (;;) {
                ItchMessage msg;
                {
                    std::unique_lock<std::mutex> lock(mu);
                    while (q.empty() && !done) {
                        ++empty_waits;
                        not_empty.wait(lock);
                    }
                    if (q.empty()) {
                        break; // done and drained
                    }
                    msg = q.front();
                    q.pop();
                }
                not_full.notify_one();
                result.books.process(msg);
                ++consumed;
            }
        } catch (...) {
            consumer_error = std::current_exception();
            {
                std::lock_guard<std::mutex> lock(mu);
                consumer_failed = true;
            }
            not_full.notify_all();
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
    stats.max_occupancy = max_occupancy;
    stats.empty_polls = empty_waits;
    stats.full_spins = full_waits;

    if (consumer_error || producer_error) {
        if (partial_stats != nullptr) {
            *partial_stats = stats;
        }
        std::rethrow_exception(consumer_error ? consumer_error : producer_error);
    }
    if (produced != consumed) {
        throw std::logic_error("run_mutex_pipeline: produced != consumed (message lost)");
    }
    result.stats = stats;
    return result;
}

template <typename ManagerA, typename ManagerB>
std::string compare_books(const ManagerA& a, const ManagerB& b) {
    for (uint32_t loc = 0; loc <= 0xFFFF; ++loc) {
        const auto locate = static_cast<uint16_t>(loc);
        const auto* ba = a.get_book(locate);
        const auto* bb = b.get_book(locate);
        std::ostringstream err;
        err << "stock_locate " << locate << ": ";
        if ((ba == nullptr) != (bb == nullptr)) {
            err << "book present in only one manager";
            return err.str();
        }
        if (ba == nullptr) {
            continue;
        }
        if (ba->best_bid() != bb->best_bid()) {
            err << "best_bid differs";
            return err.str();
        }
        if (ba->best_ask() != bb->best_ask()) {
            err << "best_ask differs";
            return err.str();
        }
        if (ba->bid_qty_at_best() != bb->bid_qty_at_best()) {
            err << "bid_qty_at_best differs";
            return err.str();
        }
        if (ba->ask_qty_at_best() != bb->ask_qty_at_best()) {
            err << "ask_qty_at_best differs";
            return err.str();
        }
        if (ba->unresolved_reference_count() != bb->unresolved_reference_count()) {
            err << "unresolved_reference_count differs";
            return err.str();
        }
        if (ba->quantity_anomaly_count() != bb->quantity_anomaly_count()) {
            err << "quantity_anomaly_count differs";
            return err.str();
        }
    }
    return std::string();
}

template PipelineResultT<BookManager> run_single_threaded<BookManager>(const MessageSource&);
template PipelineResultT<StdBookManager> run_single_threaded<StdBookManager>(const MessageSource&);
template std::string compare_books(const BookManager&, const BookManager&);
template std::string compare_books(const StdBookManager&, const StdBookManager&);
template std::string compare_books(const StdBookManager&, const BookManager&);
template std::string compare_books(const BookManager&, const StdBookManager&);

} // namespace mde

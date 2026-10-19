#pragma once

// Stage 10 test helpers: sanitizer detection, real-sample loading, a hard-
// timeout watchdog, hand-built ITCH frames / Mold datagrams, and the end-to-end
// run harness (sender -> FaultyChannel -> receiver -> BookManager, compared
// against the direct parse_buffer baseline with the Stage 6-9 oracle).

#include "feed/faulty_channel.h"
#include "feed/mold_receiver.h"
#include "feed/mold_sender.h"
#include "feed/retransmit.h"
#include "parser/itch_parser.h"
#include "pipeline/pipeline.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace mde::feed::testing {

#if defined(__SANITIZE_THREAD__)
inline constexpr bool kTsan = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
inline constexpr bool kTsan = true;
#else
inline constexpr bool kTsan = false;
#endif
#else
inline constexpr bool kTsan = false;
#endif

#if defined(__SANITIZE_ADDRESS__)
inline constexpr bool kAsan = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
inline constexpr bool kAsan = true;
#else
inline constexpr bool kAsan = false;
#endif
#else
inline constexpr bool kAsan = false;
#endif

inline constexpr bool kSanitized = kTsan || kAsan;

// --- Real sample ----------------------------------------------------------

inline const std::vector<uint8_t>& real_sample() {
    static const std::vector<uint8_t> buf = [] {
        std::vector<uint8_t> out;
#ifdef MDE_PROJECT_ROOT
        const std::string path = std::string(MDE_PROJECT_ROOT) + "/data/itch_sample_12302019_100mb.bin";
        if (!std::filesystem::exists(path)) {
            return out;
        }
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        const std::streamsize size = f.tellg();
        f.seekg(0);
        out.resize(static_cast<size_t>(size));
        if (!f.read(reinterpret_cast<char*>(out.data()), size)) {
            out.clear();
        }
#endif
        return out;
    }();
    return buf;
}

// Largest frame-aligned prefix length <= max_bytes (whole frames only).
inline size_t frame_prefix(const std::vector<uint8_t>& buf, size_t max_bytes) {
    size_t pos = 0;
    while (pos + 2 <= buf.size()) {
        const size_t flen = (static_cast<size_t>(buf[pos]) << 8) | buf[pos + 1];
        if (pos + 2 + flen > buf.size() || pos + 2 + flen > max_bytes) {
            break;
        }
        pos += 2 + flen;
    }
    return pos;
}

// Every 'R' frame plus every frame of an allowlisted ticker from the real
// sample, in original order (~2.4 MB). It parses to EXACTLY the same 55,748
// retained messages as the full sample.
inline const std::vector<uint8_t>& compact_sample() {
    static const std::vector<uint8_t> stream = [] {
        std::vector<uint8_t> out;
        const auto& buf = real_sample();
        if (buf.empty()) return out;
        std::set<uint16_t> allowed;
        size_t pos = 0;
        while (pos + 2 <= buf.size()) {
            const size_t flen = (static_cast<size_t>(buf[pos]) << 8) | buf[pos + 1];
            if (pos + 2 + flen > buf.size()) break;
            const uint8_t* f = buf.data() + pos + 2;
            bool keep = false;
            if (flen >= 11) {
                const char type = static_cast<char>(f[0]);
                const uint16_t locate = static_cast<uint16_t>((f[1] << 8) | f[2]);
                if (type == 'R') {
                    keep = true;
                    std::string ticker(reinterpret_cast<const char*>(f + 11), 8);
                    while (!ticker.empty() && ticker.back() == ' ') ticker.pop_back();
                    if (target_tickers().count(ticker) > 0) allowed.insert(locate);
                } else if (std::string("SAFEXCDU").find(type) != std::string::npos && allowed.count(locate) > 0) {
                    keep = true;
                }
            }
            if (keep) out.insert(out.end(), buf.begin() + static_cast<std::ptrdiff_t>(pos), buf.begin() + static_cast<std::ptrdiff_t>(pos + 2 + flen));
            pos += 2 + flen;
        }
        return out;
    }();
    return stream;
}

// --- Hard-timeout watchdog -------------------------------------------------

// On expiry: runs the registered closers (typically FaultyChannel::close(), which
// unblocks every sender/receiver) and records the firing so the test can fail.
// If the process is STILL running `hard_extra` later it prints a message and
// _Exit(3)s: a wedged test must not hang CI.
class Watchdog {
public:
    explicit Watchdog(std::chrono::seconds soft, std::chrono::seconds hard_extra = std::chrono::seconds(30))
        : thread_([this, soft, hard_extra] {
              std::unique_lock<std::mutex> lock(mu_);
              if (cv_.wait_for(lock, soft, [this] { return done_; })) {
                  return;
              }
              fired_.store(true);
              for (auto& c : closers_) {
                  c();
              }
              if (!cv_.wait_for(lock, hard_extra, [this] { return done_; })) {
                  std::fprintf(stderr, "WATCHDOG: test wedged past hard timeout, aborting process\n");
                  std::fflush(stderr);
                  std::_Exit(3);
              }
          }) {}
    ~Watchdog() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    // Register BEFORE starting the work being guarded.
    void add_closer(std::function<void()> c) {
        std::lock_guard<std::mutex> lock(mu_);
        closers_.push_back(std::move(c));
    }
    bool fired() const { return fired_.load(); }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_ = false;
    std::vector<std::function<void()>> closers_;
    std::atomic<bool> fired_{false};
    std::thread thread_; // last: starts after the members above exist
};

// --- Hand-built ITCH frames and Mold datagrams -----------------------------

inline void put16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}
inline void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 3; i >= 0; --i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
inline void put48(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 5; i >= 0; --i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
inline void put64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 7; i >= 0; --i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
inline void put_stock(std::vector<uint8_t>& v, const char* s) {
    char buf[8];
    std::memset(buf, ' ', 8);
    for (int i = 0; i < 8 && s[i]; ++i) buf[i] = s[i];
    v.insert(v.end(), buf, buf + 8);
}

// 'R' Stock Directory frame (2-byte length prefix + 39 bytes). Always emitted
// by the parser, so each one is a countable, identifiable message.
inline std::vector<uint8_t> frame_R(uint16_t locate, const char* stock = "AAPL") {
    std::vector<uint8_t> f;
    put16(f, 39);
    f.push_back('R');
    put16(f, locate);
    put16(f, 0);
    put48(f, 1000);
    put_stock(f, stock);
    f.push_back('Q');
    f.push_back('N');
    put32(f, 100);
    f.push_back('N');
    f.push_back('C');
    f.push_back(' ');
    f.push_back(' ');
    f.push_back('P');
    f.push_back('N');
    f.push_back(' ');
    f.push_back('1');
    f.push_back('N');
    put32(f, 0);
    f.push_back('N');
    return f;
}

// 'A' Add Order frame (2-byte prefix + 36 bytes).
inline std::vector<uint8_t> frame_A(uint16_t locate, uint64_t ref, char side, uint32_t shares, const char* stock,
                                    uint32_t price) {
    std::vector<uint8_t> f;
    put16(f, 36);
    f.push_back('A');
    put16(f, locate);
    put16(f, 0);
    put48(f, 2000 + ref);
    put64(f, ref);
    f.push_back(static_cast<uint8_t>(side));
    put32(f, shares);
    put_stock(f, stock);
    put32(f, price);
    return f;
}

inline std::vector<uint8_t> concat(const std::vector<std::vector<uint8_t>>& frames) {
    std::vector<uint8_t> out;
    for (const auto& f : frames) out.insert(out.end(), f.begin(), f.end());
    return out;
}

inline std::vector<uint8_t> make_data_packet(const char* session_name, uint64_t seq,
                                             const std::vector<std::vector<uint8_t>>& frames) {
    char session[kSessionSize];
    make_session(session, session_name);
    std::vector<uint8_t> pkt(kMoldHeaderSize);
    encode_mold_header(pkt.data(), session, seq, static_cast<uint16_t>(frames.size()));
    for (const auto& f : frames) pkt.insert(pkt.end(), f.begin(), f.end());
    return pkt;
}

inline std::vector<uint8_t> make_control_packet(const char* session_name, uint64_t seq, uint16_t count) {
    char session[kSessionSize];
    make_session(session, session_name);
    std::vector<uint8_t> pkt(kMoldHeaderSize);
    encode_mold_header(pkt.data(), session, seq, count);
    return pkt;
}

// Packet carrying R frames for locates [first_locate, first_locate+n) with
// first message sequence `seq`: message with sequence s has locate == s when
// first_locate == seq, which makes delivered order trivially checkable.
inline std::vector<uint8_t> r_packet(const char* session, uint64_t seq, uint16_t n) {
    std::vector<std::vector<uint8_t>> frames;
    for (uint16_t i = 0; i < n; ++i) frames.push_back(frame_R(static_cast<uint16_t>(seq + i)));
    return make_data_packet(session, seq, frames);
}

struct Collector {
    std::vector<uint16_t> locates; // stock_locate of every delivered 'R'
    ItchMessageCallback callback() {
        return [this](const ItchMessage& m) {
            if (const auto* r = std::get_if<StockDirectoryMessage>(&m)) {
                locates.push_back(r->header.stock_locate);
            } else {
                locates.push_back(0xFFFF);
            }
        };
    }
};

// Transport that never has anything to receive and discards sends.
class NullTransport : public DatagramTransport {
public:
    int send(const uint8_t*, size_t len) override { return static_cast<int>(len); }
    int recv(uint8_t*, size_t, int) override { return 0; }
};

// Counts sends only (dry-run packet counting).
class CountingTransport : public DatagramTransport {
public:
    int send(const uint8_t*, size_t len) override {
        ++sends;
        return static_cast<int>(len);
    }
    int recv(uint8_t*, size_t, int) override { return -1; }
    uint64_t sends = 0;
};

// Retransmit client that records calls; `accept` decides the return value.
class RecordingClient : public RetransmitClient {
public:
    struct Call {
        uint64_t first;
        uint16_t count;
    };
    bool request(const char*, uint64_t first_seq, uint16_t count) override {
        calls.push_back({first_seq, count});
        return accept;
    }
    std::vector<Call> calls;
    bool accept = true;
};

// Drops a fraction of retransmit responses (own seeded RNG; only the receiver
// thread calls it, so it is deterministic) before they reach the data channel.
class LossyInjector : public DatagramTransport {
public:
    LossyInjector(FaultyChannel& ch, uint64_t seed, double drop_rate) : port_(ch), rng_(seed), drop_(drop_rate) {}
    int send(const uint8_t* data, size_t len) override {
        if (rng_.next_real() < drop_) {
            ++dropped;
            return static_cast<int>(len);
        }
        return port_.send(data, len);
    }
    int recv(uint8_t*, size_t, int) override { return -1; }
    uint64_t dropped = 0;

private:
    FaultyChannel::InjectPort port_;
    PortableRng rng_;
    double drop_;
};

// --- End-to-end harness ----------------------------------------------------

struct RunOptions {
    bool threaded = false;          // sender on its own thread, bounded channel queue
    bool retransmit = true;         // false = nullptr client
    double retransmit_drop = 0.0;   // >0: responses go through a LossyInjector
    uint64_t retransmit_seed = 1;
    MoldSender::Config sender;      // session defaulted below
    MoldReceiverConfig receiver;
    size_t ring_capacity = 0;       // 0 = sized from a dry run (sequential) / 16384 (threaded)
    size_t queue_capacity = 4096;   // threaded mode channel bound
    std::chrono::seconds timeout{120};
    bool use_spsc = false;          // receiver feeds run_spsc_pipeline instead of run_single_threaded
};

struct RunResult {
    bool halted = false;
    GapReason reason = GapReason::OutOfWindow;
    std::string halt_what;
    std::string books_diff;       // valid only if !halted
    size_t messages = 0;          // valid only if !halted
    size_t baseline_messages = 0;
    MoldReceiverStats rx;
    FaultyChannel::Stats channel;
    uint64_t packets_sent = 0;
    uint64_t retransmit_requests_served = 0;
    uint64_t retransmit_packets_resent = 0;
    uint64_t ring_evicted = 0;
    bool watchdog_fired = false;
    double receiver_seconds = 0.0;
};

inline MessageSource buffer_source(const uint8_t* data, size_t size) {
    return [data, size](const ItchMessageCallback& cb) { parse_buffer(data, size, cb); };
}

// Runs sender -> channel -> receiver over data[0, size) and the direct baseline,
// returns the outcome. Never throws for GapError (reported in the result).
inline RunResult run_feed(const uint8_t* data, size_t size, FaultyChannel::Config fault, RunOptions opt = {}) {
    RunResult res;
    if (opt.sender.session[0] == ' ' && opt.sender.session[1] == ' ') {
        make_session(opt.sender.session, "TESTSESS");
    }
    if (opt.threaded) {
        fault.capacity = opt.queue_capacity;
    } else {
        fault.capacity = 0;
    }

    size_t ring_cap = opt.ring_capacity;
    if (ring_cap == 0) {
        if (opt.threaded) {
            ring_cap = 16384;
        } else {
            CountingTransport counter;
            PacketRing dry_ring(1);
            MoldSender dry(counter, dry_ring, opt.sender);
            dry.send_all(data, size);
            ring_cap = static_cast<size_t>(counter.sends) + 16;
        }
    }
    PacketRing ring(ring_cap);
    FaultyChannel channel(fault);
    FaultyChannel::InjectPort inject_port(channel);
    std::unique_ptr<LossyInjector> lossy;
    DatagramTransport* response = &inject_port;
    if (opt.retransmit_drop > 0.0) {
        lossy = std::make_unique<LossyInjector>(channel, opt.retransmit_seed, opt.retransmit_drop);
        response = lossy.get();
    }
    InMemoryRetransmitServer server(ring, *response, opt.sender.session);
    MoldSender sender(channel, ring, opt.sender);

    Watchdog dog(opt.timeout);
    dog.add_closer([&channel] { channel.close(); });

    auto send_everything = [&] {
        sender.send_all(data, size);
        sender.send_end_of_session();
        channel.close();
    };
    std::thread sender_thread;
    if (opt.threaded) {
        sender_thread = std::thread(send_everything);
    } else {
        send_everything();
    }

    MoldReceiverStats rx;
    MessageSource src = make_mold_source(channel, opt.retransmit ? static_cast<RetransmitClient*>(&server) : nullptr,
                                         opt.receiver, &rx);
    const MessageSource baseline_src = buffer_source(data, size);
    PipelineResult baseline = run_single_threaded(baseline_src);
    res.baseline_messages = baseline.stats.messages;

    const auto t0 = std::chrono::steady_clock::now();
    try {
        PipelineResult got = opt.use_spsc ? run_spsc_pipeline<1024>(src) : run_single_threaded(src);
        res.messages = got.stats.messages;
        res.books_diff = compare_books(baseline.books, got.books);
        if (res.messages != baseline.stats.messages) {
            res.books_diff += " [message count " + std::to_string(res.messages) + " != baseline " +
                              std::to_string(baseline.stats.messages) + "]";
        }
    } catch (const GapError& e) {
        res.halted = true;
        res.reason = e.reason();
        res.halt_what = e.what();
    }
    res.receiver_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    channel.close(); // receiver is done (or halted): release a blocked sender
    if (sender_thread.joinable()) {
        sender_thread.join();
    }
    res.rx = rx;
    res.channel = channel.stats();
    res.packets_sent = sender.packets_sent();
    res.retransmit_requests_served = server.requests();
    res.retransmit_packets_resent = server.packets_resent();
    res.ring_evicted = ring.evicted_count();
    res.watchdog_fired = dog.fired();
    return res;
}

} // namespace mde::feed::testing

// Stage 10 benchmark: MoldUDP64-format receiver throughput and recovery cost,
// over the in-memory FaultyChannel (no sockets, no kernel).
//
// Two streams, both from the real sample:
//   A. "compact": every Stock Directory frame plus every frame of the 5 target
//      tickers (~2.4 MB, 55,748 retained messages -- the same retained set as the
//      full sample). The channel is PRE-FILLED on one thread (untimed), then only
//      the receiver is timed: pure receive -> validate -> reorder -> parse cost.
//   B. "full": the whole 274 MB sample (~9M frames, ~190k datagrams of mostly
//      filtered traffic). Sender on its own thread into a bounded queue; the timed
//      window is sender+receiver wall clock (the receiver is the bottleneck).
// The callback is a cheap order-sensitive hash (no order book), so this isolates
// the feed handler. Every run is verified: the hash and count of delivered
// messages must equal the direct parse_buffer() baseline, else the run is
// reported as FAILED (a run that halted with GapError is reported as HALTED and
// excluded from timing means).
//
// Loopback / in-memory only: no kernel socket cost, no multicast, no real RTT.
// Retransmit "latency" is an in-memory queue insert.

#include "bench_util.h"
#include "feed/faulty_channel.h"
#include "feed/mold_receiver.h"
#include "feed/mold_sender.h"
#include "feed/retransmit.h"
#include "parser/itch_parser.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#ifndef MDE_PROJECT_ROOT
#error "MDE_PROJECT_ROOT must be defined by the build -- see CMakeLists.txt"
#endif

using namespace mde;
using namespace mde::feed;

namespace {

std::vector<uint8_t> load_sample() {
    const std::string path = std::string(MDE_PROJECT_ROOT) + "/data/itch_sample_12302019_100mb.bin";
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        std::cerr << "sample not found: " << path << "\n";
        std::exit(2);
    }
    const std::streamsize size = f.tellg();
    f.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    if (!f.read(reinterpret_cast<char*>(buf.data()), size)) {
        std::cerr << "read failed\n";
        std::exit(2);
    }
    return buf;
}

std::vector<uint8_t> make_compact(const std::vector<uint8_t>& buf) {
    std::vector<uint8_t> out;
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
}

struct Digest {
    uint64_t count = 0;
    uint64_t hash = 1469598103934665603ull;
    void add(const ItchMessage& m) {
        ++count;
        const uint64_t locate = std::visit([](const auto& x) { return static_cast<uint64_t>(x.header.stock_locate); }, m);
        const uint64_t ts = std::visit([](const auto& x) { return x.header.timestamp_ns; }, m);
        hash = (hash ^ (locate * 0x100000001B3ull + m.index())) * 1099511628211ull;
        hash = (hash ^ ts) * 1099511628211ull;
    }
};

Digest baseline_digest(const uint8_t* data, size_t size) {
    Digest d;
    try {
        parse_buffer(data, size, [&](const ItchMessage& m) { d.add(m); });
    } catch (const BufferUnderrunError&) {
    }
    return d;
}

struct Run {
    bool ok = false;     // completed and digest matched
    bool halted = false;
    double seconds = 0.0;
    MoldReceiverStats rx;
    uint64_t sender_messages = 0; // all frames (retained or not) the sender packetized
    uint64_t datagrams_sent = 0;
    uint64_t resent = 0;
    Digest digest;
};

enum class Mode { PrefilledSequential, ThreadedBounded };

struct Options {
    int runs_a = 7;
    int runs_b = 3;
    // Interleaved: each round runs every loss level once (0%, 1%, ... 20%, then
    // the next round), so slow drift over the sweep (thermal, background load)
    // spreads across all levels instead of landing on the last ones.
    bool interleaved = true;
    // Attach the retransmit server at 0% loss too (by default it is attached
    // only when loss > 0, so the 0% row has no retransmit client).
    bool client_at_zero = false;
};

Run run_once(const std::vector<uint8_t>& stream, size_t bytes, double loss, uint64_t seed, Mode mode, const Digest& want,
             bool client_at_zero) {
    Run r;
    FaultyChannel::Config fc;
    fc.seed = seed;
    fc.drop_rate = loss;
    fc.capacity = mode == Mode::ThreadedBounded ? 4096 : 0;
    FaultyChannel channel(fc);
    FaultyChannel::InjectPort port(channel);

    MoldSender::Config sc;
    make_session(sc.session, "BENCHFEED");

    size_t ring_cap = 16384;
    if (mode == Mode::PrefilledSequential) {
        // ring must hold every datagram: the receiver starts after the sender finished
        ring_cap = bytes / 1000 + 64;
    }
    PacketRing ring(ring_cap);
    InMemoryRetransmitServer server(ring, port, sc.session);
    MoldSender sender(channel, ring, sc);

    MoldReceiverConfig rc;
    rc.recv_timeout_ms = 200;
    rc.idle_timeout_ticks = 100;

    if (mode == Mode::PrefilledSequential) {
        sender.send_all(stream.data(), bytes);
        sender.send_end_of_session();
        channel.close();
    }

    MoldReceiverStats st;
    const bool attach = loss > 0.0 || client_at_zero;
    auto source = make_mold_source(channel, attach ? static_cast<RetransmitClient*>(&server) : nullptr, rc, &st);

    std::thread sender_thread;
    const auto t0 = std::chrono::steady_clock::now();
    if (mode == Mode::ThreadedBounded) {
        sender_thread = std::thread([&] {
            sender.send_all(stream.data(), bytes);
            sender.send_end_of_session();
            channel.close();
        });
    }
    Digest d;
    try {
        source([&](const ItchMessage& m) { d.add(m); });
    } catch (const GapError& e) {
        r.halted = true;
        std::cerr << "  halted: " << e.what() << "\n";
    }
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    channel.close();
    if (sender_thread.joinable()) sender_thread.join();

    r.rx = st;
    r.digest = d;
    r.sender_messages = sender.messages_sent();
    r.datagrams_sent = sender.packets_sent();
    r.resent = server.packets_resent();
    r.ok = !r.halted && d.count == want.count && d.hash == want.hash;
    return r;
}

struct LevelResult {
    std::vector<double> secs;
    bool all_ok = true;
    bool any_halt = false;
    double requests = 0, resent = 0, dgrams = 0, peak = 0;
    uint64_t sender_messages = 0;
};

void sweep(const char* name, const std::vector<uint8_t>& stream, size_t bytes, Mode mode, int runs, const Options& opt) {
    const double levels[] = {0.0, 0.01, 0.05, 0.10, 0.20};
    constexpr size_t kLevels = sizeof(levels) / sizeof(levels[0]);
    const Digest want = baseline_digest(stream.data(), bytes);
    std::cout << "\n=== " << name << ": " << bytes << " bytes, " << want.count << " retained messages (baseline), " << runs
              << " runs/config, " << (opt.interleaved ? "interleaved" : "sequential") << " order"
              << (opt.client_at_zero ? ", retransmit client attached at 0%" : "") << " ===\n";

    LevelResult res[kLevels];
    auto one = [&](size_t li, int i) {
        Run r = run_once(stream, bytes, levels[li], 100 + static_cast<uint64_t>(i), mode, want, opt.client_at_zero);
        LevelResult& lr = res[li];
        lr.all_ok &= r.ok;
        lr.any_halt |= r.halted;
        if (r.ok) {
            lr.secs.push_back(r.seconds);
            lr.requests += static_cast<double>(r.rx.retransmit_requests);
            lr.resent += static_cast<double>(r.resent);
            lr.dgrams += static_cast<double>(r.rx.datagrams);
            lr.peak = std::max(lr.peak, static_cast<double>(r.rx.buffered_peak));
            lr.sender_messages = r.sender_messages;
        }
    };
    if (opt.interleaved) {
        for (int i = 0; i < runs; ++i) {
            for (size_t li = 0; li < kLevels; ++li) one(li, i);
        }
    } else {
        for (size_t li = 0; li < kLevels; ++li) {
            for (int i = 0; i < runs; ++i) one(li, i);
        }
    }

    std::printf("%-6s %9s %9s %12s %12s %10s %9s %9s %9s %s\n", "loss", "mean_s", "sd_s", "retained/s", "frames/s",
                "dgrams_rx", "requests", "resent", "buf_peak", "status");
    for (size_t li = 0; li < kLevels; ++li) {
        const LevelResult& lr = res[li];
        const double loss = levels[li];
        if (lr.secs.empty()) {
            std::printf("%-5.0f%% %9s %9s %12s %12s %10s %9s %9s %9s %s\n", loss * 100, "-", "-", "-", "-", "-", "-", "-",
                        "-", lr.any_halt ? "HALTED/FAILED (no timing)" : "FAILED");
            continue;
        }
        const double m = bench::mean(lr.secs);
        const double sd = bench::sample_stddev(lr.secs, m);
        const double n = static_cast<double>(lr.secs.size());
        std::printf("%-5.0f%% %9.4f %9.4f %12.0f %12.0f %10.0f %9.1f %9.1f %9.0f %s\n", loss * 100, m, sd,
                    static_cast<double>(want.count) / m, static_cast<double>(lr.sender_messages) / m, lr.dgrams / n,
                    lr.requests / n, lr.resent / n, lr.peak, lr.all_ok ? "ok" : "SOME RUNS FAILED/HALTED");
    }
}

int parse_positive(const char* flag, const char* value) {
    const int n = std::atoi(value);
    if (n <= 0) {
        std::cerr << flag << " needs a positive integer\n";
        std::exit(2);
    }
    return n;
}

} // namespace

// Usage: bench_feed [--compact-only] [--sequential] [--client-at-zero] [--runs-a N] [--runs-b N]
int main(int argc, char** argv) {
    bool only_compact = false;
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--compact-only") {
            only_compact = true;
        } else if (a == "--sequential") {
            opt.interleaved = false;
        } else if (a == "--client-at-zero") {
            opt.client_at_zero = true;
        } else if ((a == "--runs-a" || a == "--runs-b") && i + 1 < argc) {
            (a == "--runs-a" ? opt.runs_a : opt.runs_b) = parse_positive(argv[i], argv[i + 1]);
            ++i;
        } else {
            std::cerr << "unknown argument: " << a << "\n";
            return 2;
        }
    }
    const std::vector<uint8_t> full = load_sample();
    const std::vector<uint8_t> compact = make_compact(full);

    sweep("A. compact stream, channel pre-filled, receiver-only timing", compact, compact.size(), Mode::PrefilledSequential,
          opt.runs_a, opt);
    if (!only_compact) {
        sweep("B. full 274 MB sample, sender thread + receiver, sender included in timing", full, full.size(),
              Mode::ThreadedBounded, opt.runs_b, opt);
    }
    return 0;
}

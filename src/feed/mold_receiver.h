#pragma once

#include "feed/datagram_transport.h"
#include "feed/mold_wire.h"
#include "feed/retransmit.h"
#include "parser/itch_parser.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace mde::feed {

// Why the receiver halted. The receiver never skips a missing message it can
// detect: a skipped Add Order would leave later Executes/Deletes unresolved and
// silently corrupt the order book, so every unrecoverable condition throws.
// Header fields (session, sequence, count) are trusted; a corrupted sequence
// with valid framing is not detected.
enum class GapReason {
    OutOfWindow,            // datagram further ahead than max_reorder_messages
    BufferFull,             // reorder buffer has no free slot for an out-of-order datagram
    RetransmitRefused,      // client refused / range already evicted from the sender ring
    RetransmitTimeout,      // a request was issued but the gap did not close in time (logical ticks)
    GapTimeoutNoRetransmit, // no retransmit client and the gap did not close in time
    EndOfSessionWithGap,    // end-of-session with undelivered / missing messages and no way to recover them
    ParseFailureRepeated,   // the same datagram failed framing validation again after a retransmit
    ParseFailure,           // parser threw on a datagram that had passed validation (cannot be undone)
    TransportClosed,        // transport closed/errored before end-of-session
    IdleTimeout,            // nothing received for idle_timeout_ticks consecutive recv timeouts
    SessionChanged,         // a datagram carried a different session than the one being received
};

const char* to_string(GapReason r);

class GapError : public std::runtime_error {
public:
    GapError(GapReason reason, uint64_t first_missing, uint64_t end_missing, const std::string& detail);
    GapReason reason() const { return reason_; }
    uint64_t first_missing() const { return first_missing_; } // first undelivered sequence
    uint64_t end_missing() const { return end_missing_; }     // one past the last known-missing; 0 if unknown

private:
    GapReason reason_;
    uint64_t first_missing_;
    uint64_t end_missing_;
};

struct MoldReceiverConfig {
    // Reorder buffer: at most this many out-of-order datagrams are held
    // (DATAGRAM count, not message count). Slots are allocated once.
    uint32_t max_buffered_datagrams = 256;
    // A datagram whose first sequence is more than this many MESSAGE sequences
    // ahead of the next expected one is unrecoverable-out-of-window.
    uint32_t max_reorder_messages = 2048;
    int recv_timeout_ms = 100;
    // Logical timeouts, in recv() iterations (a tick is one recv() return of any
    // kind). No wall clock is read anywhere. A gap that does not close within
    // gap_timeout_ticks of the last progress halts the receiver.
    uint32_t gap_timeout_ticks = 2048;
    // Consecutive recv() timeouts (returned 0) tolerated while the session is
    // still open. 100 ms * 50 = 5 s with the default recv_timeout_ms.
    uint32_t idle_timeout_ticks = 50;
};

struct MoldReceiverStats {
    uint64_t datagrams = 0;
    uint64_t short_dropped = 0;       // < 20 bytes
    uint64_t malformed_dropped = 0;   // oversize / sequence 0 / sequence overflow
    uint64_t heartbeats = 0;
    uint64_t end_of_session_packets = 0;
    uint64_t bad_end_of_session = 0;  // end-of-session sequence behind what was already delivered
    uint64_t duplicates_dropped = 0;  // fully-delivered or already-buffered datagrams
    uint64_t partial_overlaps = 0;
    uint64_t buffered = 0;            // datagrams placed in the reorder buffer
    uint64_t buffered_peak = 0;
    uint64_t parse_failures = 0;      // framing validation failures
    uint64_t retransmit_requests = 0;
    uint64_t messages_delivered = 0;  // message blocks (frames) handed to the parser
    uint64_t ticks = 0;
    uint64_t idle_ticks = 0;
    uint64_t max_stall_ticks = 0;
};

// MoldUDP64-format receiver state machine. Single-threaded: run it on the
// thread that owns the transport's recv side. Everything on the
// receive -> decode path uses storage allocated in the constructor (receive
// buffer, reorder slots, index arrays); the only heap use afterwards is the
// parser's allowlist insert while Stock Directory messages arrive (warmup)
// and exception construction on a halt.
class MoldReceiver {
public:
    enum class Status { Continue, Done };

    MoldReceiver(DatagramTransport& transport, RetransmitClient* retransmit, MoldReceiverConfig config = {});

    // Receives until end-of-session (returns) or an unrecoverable condition
    // (throws GapError). Consumer abort (an exception thrown by `callback`)
    // is only noticed when a message is delivered, and a blocked recv() is
    // only abandoned after recv_timeout_ms: coarser than the file source.
    void run(const ItchMessageCallback& callback);

    // The state machine, exposed for hand-crafted-packet tests. on_tick()
    // advances the logical clock once (call once per recv() return).
    Status on_datagram(const uint8_t* data, size_t len, const ItchMessageCallback& callback);
    void on_tick();

    const MoldReceiverStats& stats() const { return stats_; }
    uint64_t expected_next_sequence() const { return expected_next_; }
    size_t buffered_datagrams() const { return buffered_count_; }
    bool retransmit_pending() const { return pending_; }
    const char* session() const { return session_; }
    // Address of the reorder slot array (stable for the receiver's lifetime;
    // used by the structural no-reallocation test).
    const void* slot_storage() const { return slots_.get(); }

private:
    struct Slot {
        uint64_t first_seq;
        uint32_t count;
        uint32_t len;
        uint8_t data[kMaxPacketSize];
    };

    // One past the highest sequence known to exist when nothing is buffered: the
    // heartbeat / end-of-session hint, or the first sequence of a datagram that
    // failed validation (its count is not trusted; a request starting there
    // returns the whole stored datagram).
    uint64_t known_end() const { return std::max(tail_hint_, fail_valid_ ? fail_seq_ + 1 : 0); }
    bool gap_exists() const { return buffered_count_ > 0 || known_end() > expected_next_; }
    bool eos_complete() const { return eos_seen_ && buffered_count_ == 0 && expected_next_ == eos_seq_; }

    Status handle_data(const MoldHeader& h, const uint8_t* d, size_t n, const ItchMessageCallback& cb);
    void handle_end_of_session(uint64_t seq);
    Status finish();
    void start_session(const char session[kSessionSize]);
    bool validate_framing(const uint8_t* payload, size_t len, uint16_t count) const;
    bool deliver(const uint8_t* payload, size_t len, uint16_t count, uint64_t skip, const ItchMessageCallback& cb);
    void advance_to(uint64_t next);
    void drain(const ItchMessageCallback& cb);
    void buffer(const MoldHeader& h, const uint8_t* d, size_t n);
    void on_parse_failure(uint64_t seq, uint16_t count);
    bool request_in_flight();
    void maybe_request();
    void request_range(uint64_t from, uint64_t to);

    DatagramTransport& transport_;
    RetransmitClient* client_;
    MoldReceiverConfig cfg_;
    MessageParser parser_;

    char session_[kSessionSize] = {};
    bool session_set_ = false;
    uint64_t expected_next_ = 1;
    uint64_t tail_hint_ = 0; // highest "next sequence" advertised by a heartbeat / end-of-session
    bool eos_seen_ = false;
    uint64_t eos_seq_ = 0;

    // Reorder buffer: fixed slots + a sorted index (by first_seq) + a free list.
    std::unique_ptr<Slot[]> slots_;
    std::unique_ptr<uint16_t[]> order_; // slot indices sorted by Slot::first_seq, [0, buffered_count_)
    std::unique_ptr<uint16_t[]> free_;  // stack of free slot indices, [0, free_count_)
    size_t buffered_count_ = 0;
    size_t free_count_ = 0;

    bool pending_ = false;
    uint64_t pending_from_ = 0; // first sequence of the request in flight
    uint64_t stall_ = 0;
    uint64_t idle_ = 0;

    bool fail_valid_ = false;
    uint64_t fail_seq_ = 0;  // first sequence of the last datagram that failed validation
    uint64_t fail_end_ = 0;  // one past its last sequence
    bool fail_requested_ = false;

    std::vector<uint8_t> recv_buf_;
    MoldReceiverStats stats_;
};

// A MessageSource (see pipeline/pipeline.h: std::function<void(const
// ItchMessageCallback&)>) that receives MoldUDP64-format datagrams from
// `transport` and calls the callback for each retained ITCH message, in
// sequence order. `retransmit` may be null (then any gap that does not close
// by itself halts). Returns at end-of-session; throws GapError on an
// unrecoverable gap. `stats_out` (optional, must outlive the call) receives
// the final stats, also when the source throws.
std::function<void(const ItchMessageCallback&)> make_mold_source(DatagramTransport& transport,
                                                                 RetransmitClient* retransmit,
                                                                 MoldReceiverConfig config = {},
                                                                 MoldReceiverStats* stats_out = nullptr);

} // namespace mde::feed

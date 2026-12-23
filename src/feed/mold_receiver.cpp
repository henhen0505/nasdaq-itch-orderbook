#include "feed/mold_receiver.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace mde::feed {

namespace {

// Exact ITCH 5.0 message lengths by type byte, 0 = not an ITCH 5.0 type.
// Framing validation is deliberately STRICTER than parse_buffer(): a frame
// whose length does not match its type is treated as corruption (a flipped bit
// in a length field almost never yields a consistent chain of valid type/length
// pairs), so a damaged datagram is dropped whole instead of being half-parsed.
// Frozen to ITCH 5.0 per-type lengths. A newer revision that changes a known
// type's length would be rejected as a corrupt frame by validate_framing.
size_t itch_frame_length(uint8_t type) {
    switch (type) {
        case 'S': return 12;
        case 'R': return 39;
        case 'H': return 25;
        case 'Y': return 20;
        case 'L': return 26;
        case 'V': return 35;
        case 'W': return 12;
        case 'K': return 28;
        case 'J': return 35;
        case 'h': return 21;
        case 'A': return 36;
        case 'F': return 40;
        case 'E': return 31;
        case 'C': return 36;
        case 'X': return 23;
        case 'D': return 19;
        case 'U': return 35;
        case 'P': return 44;
        case 'Q': return 40;
        case 'B': return 19;
        case 'I': return 50;
        case 'N': return 20;
        default: return 0;
    }
}

constexpr uint64_t kMaxRequestCount = 0xFFFF;

} // namespace

const char* to_string(GapReason r) {
    switch (r) {
        case GapReason::OutOfWindow: return "out-of-window";
        case GapReason::BufferFull: return "reorder-buffer-full";
        case GapReason::RetransmitRefused: return "retransmit-refused";
        case GapReason::RetransmitTimeout: return "retransmit-timeout";
        case GapReason::GapTimeoutNoRetransmit: return "gap-timeout-no-retransmit";
        case GapReason::EndOfSessionWithGap: return "end-of-session-with-gap";
        case GapReason::ParseFailureRepeated: return "parse-failure-repeated";
        case GapReason::ParseFailure: return "parse-failure";
        case GapReason::TransportClosed: return "transport-closed";
        case GapReason::IdleTimeout: return "idle-timeout";
        case GapReason::SessionChanged: return "session-changed";
    }
    return "unknown";
}

GapError::GapError(GapReason reason, uint64_t first_missing, uint64_t end_missing, const std::string& detail)
    : std::runtime_error(std::string("GapError(") + to_string(reason) + "): first missing sequence " +
                         std::to_string(first_missing) + (end_missing != 0 ? ", missing up to " + std::to_string(end_missing) : "") +
                         (detail.empty() ? "" : "; " + detail)),
      reason_(reason),
      first_missing_(first_missing),
      end_missing_(end_missing) {}

MoldReceiver::MoldReceiver(DatagramTransport& transport, RetransmitClient* retransmit, MoldReceiverConfig config)
    : transport_(transport), client_(retransmit), cfg_(config) {
    if (cfg_.max_buffered_datagrams == 0 || cfg_.max_buffered_datagrams > 65535) {
        throw std::invalid_argument("MoldReceiver: max_buffered_datagrams must be in [1, 65535]");
    }
    slots_ = std::make_unique<Slot[]>(cfg_.max_buffered_datagrams);
    order_ = std::make_unique<uint16_t[]>(cfg_.max_buffered_datagrams);
    free_ = std::make_unique<uint16_t[]>(cfg_.max_buffered_datagrams);
    for (uint32_t i = 0; i < cfg_.max_buffered_datagrams; ++i) {
        free_[i] = static_cast<uint16_t>(cfg_.max_buffered_datagrams - 1 - i);
    }
    free_count_ = cfg_.max_buffered_datagrams;
    recv_buf_.assign(kMaxPacketSize, 0);
}

void MoldReceiver::run(const ItchMessageCallback& callback) {
    for (;;) {
        const int n = transport_.recv(recv_buf_.data(), recv_buf_.size(), cfg_.recv_timeout_ms);
        if (n < 0) {
            throw GapError(GapReason::TransportClosed, expected_next_, 0,
                           "transport closed before end-of-session");
        }
        on_tick();
        if (n == 0) {
            ++stats_.idle_ticks;
            if (++idle_ > cfg_.idle_timeout_ticks) {
                throw GapError(GapReason::IdleTimeout, expected_next_, 0,
                               std::to_string(idle_) + " consecutive recv timeouts");
            }
            continue;
        }
        idle_ = 0;
        if (on_datagram(recv_buf_.data(), static_cast<size_t>(n), callback) == Status::Done) {
            return;
        }
    }
}

void MoldReceiver::on_tick() {
    ++stats_.ticks;
    if (!gap_exists()) {
        return;
    }
    ++stall_;
    if (stall_ > stats_.max_stall_ticks) {
        stats_.max_stall_ticks = stall_;
    }
    if (stall_ > cfg_.gap_timeout_ticks) {
        const uint64_t end = buffered_count_ > 0 ? slots_[order_[0]].first_seq : known_end();
        throw GapError(client_ != nullptr ? GapReason::RetransmitTimeout : GapReason::GapTimeoutNoRetransmit,
                       expected_next_, end, "no progress for " + std::to_string(stall_) + " ticks");
    }
}

MoldReceiver::Status MoldReceiver::on_datagram(const uint8_t* d, size_t n, const ItchMessageCallback& cb) {
    ++stats_.datagrams;
    if (n < kMoldHeaderSize) {
        ++stats_.short_dropped; // checked before any header field is read
        return Status::Continue;
    }
    if (n > kMaxPacketSize) {
        ++stats_.malformed_dropped;
        return Status::Continue;
    }
    const MoldHeader h = decode_mold_header(d);
    if (!session_set_) {
        start_session(h.session);
    } else if (std::memcmp(h.session, session_, kSessionSize) != 0) {
        // The consumer's books belong to the current session and cannot be reset
        // from here, so any other session (a new one or a stray datagram) halts.
        throw GapError(GapReason::SessionChanged, expected_next_, 0,
                       "datagram for session '" + std::string(h.session, kSessionSize) + "' while receiving '" +
                           std::string(session_, kSessionSize) + "'");
    }

    if (h.count == kHeartbeatCount) {
        ++stats_.heartbeats;
        tail_hint_ = std::max(tail_hint_, h.sequence);
        return finish();
    }
    if (h.count == kEndOfSessionCount) {
        ++stats_.end_of_session_packets;
        handle_end_of_session(h.sequence);
        return finish();
    }
    return handle_data(h, d, n, cb);
}

void MoldReceiver::start_session(const char session[kSessionSize]) {
    std::memcpy(session_, session, kSessionSize);
    session_set_ = true;
    expected_next_ = 1;
}

void MoldReceiver::handle_end_of_session(uint64_t seq) {
    if (seq < expected_next_) {
        ++stats_.bad_end_of_session; // claims fewer messages than were already delivered: ignore
        return;
    }
    eos_seen_ = true;
    eos_seq_ = seq;
    tail_hint_ = std::max(tail_hint_, seq);
    if ((buffered_count_ > 0 || seq > expected_next_) && client_ == nullptr) {
        throw GapError(GapReason::EndOfSessionWithGap, expected_next_, seq > expected_next_ ? seq : 0,
                       "session ended with undelivered messages and no retransmit client");
    }
}

MoldReceiver::Status MoldReceiver::finish() {
    maybe_request();
    return eos_complete() ? Status::Done : Status::Continue;
}

bool MoldReceiver::validate_framing(const uint8_t* payload, size_t len, uint16_t count) const {
    size_t pos = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 2 > len) {
            return false;
        }
        const size_t flen = decode_be_u16(payload + pos);
        pos += 2;
        if (flen > len - pos) {
            return false;
        }
        if (flen != 0 && itch_frame_length(payload[pos]) != flen) {
            return false;
        }
        pos += flen;
    }
    return pos == len;
}

MoldReceiver::Status MoldReceiver::handle_data(const MoldHeader& h, const uint8_t* d, size_t n,
                                               const ItchMessageCallback& cb) {
    if (h.sequence == 0 || h.sequence > std::numeric_limits<uint64_t>::max() - h.count) {
        ++stats_.malformed_dropped;
        return finish();
    }
    const uint64_t end = h.sequence + h.count;
    if (end <= expected_next_) {
        ++stats_.duplicates_dropped;
        return finish();
    }
    const uint8_t* payload = d + kMoldHeaderSize;
    const size_t plen = n - kMoldHeaderSize;
    if (!validate_framing(payload, plen, h.count)) {
        on_parse_failure(h.sequence, h.count);
        return finish();
    }
    if (h.sequence <= expected_next_) {
        const uint64_t skip = expected_next_ - h.sequence;
        if (skip > 0) {
            ++stats_.partial_overlaps;
        }
        if (!deliver(payload, plen, h.count, skip, cb)) {
            on_parse_failure(h.sequence, h.count);
            return finish();
        }
        if (fail_valid_ && fail_seq_ == h.sequence) {
            fail_valid_ = false;
        }
        advance_to(end);
        drain(cb);
    } else {
        buffer(h, d, n);
    }
    return finish();
}

bool MoldReceiver::deliver(const uint8_t* payload, size_t len, uint16_t count, uint64_t skip,
                           const ItchMessageCallback& cb) {
    // Skip the already-delivered leading blocks. Every cumulative step is
    // bounds-checked against the payload length (the datagram was framing-
    // validated before we got here; this is defense in depth).
    size_t pos = 0;
    for (uint64_t i = 0; i < skip; ++i) {
        if (len - pos < 2) {
            return false;
        }
        const size_t flen = decode_be_u16(payload + pos);
        if (flen > len - pos - 2) {
            return false;
        }
        pos += 2 + flen;
    }
    try {
        parser_.parse(payload + pos, len - pos, cb);
    } catch (const BufferUnderrunError& e) {
        // Unreachable for a validated datagram. Messages from this datagram may
        // already have been delivered, so it cannot be retried: halt.
        throw GapError(GapReason::ParseFailure, expected_next_, 0, e.what());
    }
    stats_.messages_delivered += count - skip;
    return true;
}

void MoldReceiver::advance_to(uint64_t next) {
    expected_next_ = next;
    stall_ = 0;
}

void MoldReceiver::drain(const ItchMessageCallback& cb) {
    while (buffered_count_ > 0) {
        const uint16_t idx = order_[0];
        Slot& s = slots_[idx];
        const uint64_t end = s.first_seq + s.count;
        bool consumed = false;
        if (end <= expected_next_) {
            ++stats_.duplicates_dropped;
            consumed = true;
        } else if (s.first_seq <= expected_next_) {
            const uint64_t skip = expected_next_ - s.first_seq;
            if (skip > 0) {
                ++stats_.partial_overlaps;
            }
            if (!deliver(s.data + kMoldHeaderSize, s.len - kMoldHeaderSize, static_cast<uint16_t>(s.count), skip, cb)) {
                throw GapError(GapReason::ParseFailure, expected_next_, end, "buffered datagram failed skip bounds check");
            }
            advance_to(end);
            consumed = true;
        }
        if (!consumed) {
            break;
        }
        std::memmove(order_.get(), order_.get() + 1, (buffered_count_ - 1) * sizeof(uint16_t));
        --buffered_count_;
        free_[free_count_++] = idx;
    }
}

void MoldReceiver::buffer(const MoldHeader& h, const uint8_t* d, size_t n) {
    if (h.sequence - expected_next_ > cfg_.max_reorder_messages) {
        throw GapError(GapReason::OutOfWindow, expected_next_, h.sequence,
                       "datagram is " + std::to_string(h.sequence - expected_next_) + " message sequences ahead (limit " +
                           std::to_string(cfg_.max_reorder_messages) + ")");
    }
    // Binary search: first position whose first_seq >= h.sequence.
    size_t lo = 0;
    size_t hi = buffered_count_;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (slots_[order_[mid]].first_seq < h.sequence) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < buffered_count_ && slots_[order_[lo]].first_seq == h.sequence) {
        ++stats_.duplicates_dropped;
        return;
    }
    if (free_count_ == 0) {
        throw GapError(GapReason::BufferFull, expected_next_, h.sequence,
                       "all " + std::to_string(cfg_.max_buffered_datagrams) + " reorder slots hold out-of-order datagrams");
    }
    const uint16_t idx = free_[--free_count_];
    Slot& s = slots_[idx];
    s.first_seq = h.sequence;
    s.count = h.count;
    s.len = static_cast<uint32_t>(n);
    std::memcpy(s.data, d, n);
    std::memmove(order_.get() + lo + 1, order_.get() + lo, (buffered_count_ - lo) * sizeof(uint16_t));
    order_[lo] = idx;
    ++buffered_count_;
    ++stats_.buffered;
    stats_.buffered_peak = std::max<uint64_t>(stats_.buffered_peak, buffered_count_);
}

void MoldReceiver::on_parse_failure(uint64_t seq, uint16_t count) {
    ++stats_.parse_failures;
    if (fail_valid_ && fail_seq_ == seq) {
        if (fail_requested_) {
            throw GapError(GapReason::ParseFailureRepeated, seq, seq + count,
                           "datagram failed framing validation again after a retransmit");
        }
        return; // a duplicate copy of the already-failed datagram
    }
    fail_valid_ = true;
    fail_seq_ = seq;
    fail_end_ = seq + count;
    fail_requested_ = false;
    if (client_ != nullptr && !request_in_flight()) {
        // Request from the first undelivered message through the end of the bad
        // datagram, so the request starts at expected_next_ (a request that
        // starts later could never complete while a gap precedes it).
        // request_range() marks the bad datagram as requested only if this
        // request starts inside it.
        request_range(expected_next_, std::max<uint64_t>(fail_end_, expected_next_ + 1));
    }
}

// A request is settled as soon as any of it has arrived. A MoldUDP64 server
// answers a request with one packet, holding only the requested messages that
// fit, so partial progress means the rest has to be requested again. Each
// sequence advance settles at most one request, so this cannot storm.
bool MoldReceiver::request_in_flight() {
    if (pending_ && expected_next_ > pending_from_) {
        pending_ = false;
    }
    return pending_;
}

void MoldReceiver::maybe_request() {
    if (client_ == nullptr) {
        return;
    }
    if (request_in_flight()) {
        return; // one request in flight at a time
    }
    const uint64_t to = buffered_count_ > 0 ? slots_[order_[0]].first_seq : known_end();
    if (to > expected_next_) {
        request_range(expected_next_, to);
    }
}

void MoldReceiver::request_range(uint64_t from, uint64_t to) {
    const uint64_t count = std::min<uint64_t>(to - from, kMaxRequestCount);
    ++stats_.retransmit_requests;
    if (!client_->request(session_, from, static_cast<uint16_t>(count))) {
        throw GapError(GapReason::RetransmitRefused, from, from + count,
                       "retransmit client refused (range evicted or unavailable)");
    }
    pending_ = true;
    pending_from_ = from;
    stall_ = 0;
    // The response is one packet starting at `from`, so it can only carry the
    // datagram that failed validation if `from` lies inside that datagram.
    if (fail_valid_ && from >= fail_seq_ && from < fail_end_) {
        fail_requested_ = true;
    }
}

std::function<void(const ItchMessageCallback&)> make_mold_source(DatagramTransport& transport,
                                                                 RetransmitClient* retransmit,
                                                                 MoldReceiverConfig config,
                                                                 MoldReceiverStats* stats_out) {
    return [&transport, retransmit, config, stats_out](const ItchMessageCallback& callback) {
        MoldReceiver receiver(transport, retransmit, config);
        try {
            receiver.run(callback);
        } catch (...) {
            if (stats_out != nullptr) {
                *stats_out = receiver.stats();
            }
            throw;
        }
        if (stats_out != nullptr) {
            *stats_out = receiver.stats();
        }
    };
}

} // namespace mde::feed

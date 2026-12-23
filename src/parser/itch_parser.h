#pragma once

#include "parser/itch_messages.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>

namespace mde {

// Invoked once per retained message, in file order. A message is retained
// if it is a Stock Directory ('R') message, or if its stock_locate has been
// resolved (via a prior 'R' message) to one of target_tickers().
using ItchMessageCallback = std::function<void(const ItchMessage&)>;

// The 5 target tickers this engine tracks. Symbol
// resolution happens via Stock Directory ('R') messages, which map
// stock_locate -> ticker.
const std::unordered_set<std::string>& target_tickers();

// Parses a decompressed ITCH 5.0 binary buffer already resident in memory.
//
// Frames are read via their 2-byte big-endian length prefix. The 9 required
// message types are dispatched to typed structs and passed to `callback`;
// every other type is skipped by frame length without attempting to parse
// its fields. 'R' messages are always parsed and emitted (they are what
// resolves stock_locate -> ticker in the first place); every other message
// type is additionally filtered by stock_locate membership in the set
// resolved so far.
//
// Throws BufferUnderrunError if a frame claims more bytes than the buffer
// actually contains, or if a frame's declared length is too small to hold
// the fields its message type requires.
void parse_buffer(const uint8_t* data, size_t size, const ItchMessageCallback& callback);

// Stateful form of parse_buffer(): identical frame reading, dispatch and
// ticker-allowlist filtering, but the resolved stock_locate allowlist
// PERSISTS across parse() calls. This is what a packet-at-a-time consumer
// (the MoldUDP64 receiver) needs: Stock Directory ('R') messages in early
// packets resolve locates that later packets' messages are filtered by.
// parse_buffer(d, n, cb) is exactly `MessageParser p; p.parse(d, n, cb);`.
//
// The retained set is chosen at construction: the default is target_tickers();
// the other forms take an explicit ticker set or admit every symbol. Tickers
// are compared after trim_itch_text, i.e. without ITCH's space padding.
class MessageParser {
public:
    MessageParser() : tickers_(target_tickers()) {}
    explicit MessageParser(std::unordered_set<std::string> tickers) : tickers_(std::move(tickers)) {}

    // Retains every known-type frame ('S' included) with no stock_locate
    // lookup, so the result does not depend on where 'R' messages sit.
    static MessageParser all_symbols() {
        MessageParser p(std::unordered_set<std::string>{});
        p.all_symbols_ = true;
        return p;
    }

    // Each call must be handed whole frames (2-byte length + body); a frame
    // split across calls is a BufferUnderrunError, same as in parse_buffer().
    // If a call throws, messages parsed earlier in that same call have
    // already been delivered to `callback`.
    void parse(const uint8_t* data, size_t size, const ItchMessageCallback& callback);

    // Forget the resolved allowlist (new MoldUDP64 session).
    void reset() { allowed_locates_.clear(); }

    size_t allowed_locate_count() const { return allowed_locates_.size(); }

private:
    std::unordered_set<std::string> tickers_;
    bool all_symbols_ = false;
    std::unordered_set<uint16_t> allowed_locates_;
};

// Convenience overload: reads the full contents of `path` (a decompressed
// ITCH 5.0 binary file) into memory, then parses it via parse_buffer().
void parse_file(const std::string& path, const ItchMessageCallback& callback);

} // namespace mde

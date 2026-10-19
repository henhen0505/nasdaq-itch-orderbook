#pragma once

#include "orderbook/book_manager.h"
#include "parser/itch_messages.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mde {

// Stage 8a warmup boundary for the "no allocation after warmup" claim.
//
// `w` = the number of messages that have been applied when, for the first
// time, EVERY book that exists at the end of the stream has at least one bid
// level and at least one ask level. The steady-state window is the messages
// with 0-based index >= w (i.e. the (w+1)th message onward).
//
// Why that definition: each PoolPolicy book takes its storage lazily on first
// touch (the book object, its index table, its arena buffer, and the node
// pool's first chunk, which is taken by the first level inserted on either
// side). After a book has had one level on each side, every further operation
// either reuses recycled storage or fills storage that already exists.
//
// `w_books` = messages applied when every final book first exists (earlier
// than `w`). `w == 0` means the stream never reaches the condition (no books,
// or some book never gets both sides): the caller must not claim a steady
// state then.
struct WarmupBoundary {
    size_t books = 0;
    size_t w_books = 0;
    size_t w = 0;
};

// Oracle pass with StdBookManager (so it is independent of the PoolPolicy
// code under test).
inline WarmupBoundary find_warmup_boundary(const std::vector<ItchMessage>& msgs) {
    StdBookManager full;
    for (const ItchMessage& m : msgs) {
        full.process(m);
    }
    std::vector<uint16_t> locates;
    for (uint32_t l = 0; l <= 0xFFFF; ++l) {
        if (full.get_book(static_cast<uint16_t>(l)) != nullptr) {
            locates.push_back(static_cast<uint16_t>(l));
        }
    }
    WarmupBoundary b;
    b.books = locates.size();
    if (locates.empty()) {
        return b;
    }
    StdBookManager running;
    for (size_t i = 0; i < msgs.size(); ++i) {
        running.process(msgs[i]);
        bool all_exist = true;
        bool all_sided = true;
        for (uint16_t l : locates) {
            const auto* bk = running.get_book(l);
            if (bk == nullptr) {
                all_exist = false;
                all_sided = false;
                break;
            }
            if (!bk->best_bid() || !bk->best_ask()) {
                all_sided = false;
            }
        }
        if (all_exist && b.w_books == 0) {
            b.w_books = i + 1;
        }
        if (all_sided) {
            b.w = i + 1;
            break;
        }
    }
    return b;
}

} // namespace mde

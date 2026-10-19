#pragma once

// Stage 9 writer side: assembles a BookSnapshot on the stack from an order
// book and stores it into the shared seqlock. Intended to run on the
// consumer thread of the SPSC pipeline right after BookManager::process().
//
// Zero allocation: the snapshot and the depth scratch arrays are stack
// locals, depth() uses the span-style overload, and nothing here touches the
// heap (asserted by the AllocationTest in tests/ipc/test_ipc_snapshot.cpp).
//
// Template over the book/manager type so it works for the pool book
// (BookManager) and the StdPolicy baseline alike; it needs only
// best_bid()/best_ask()/bid_qty_at_best()/ask_qty_at_best()/depth(side,n,out)
// on the book and get_book(locate) on the manager.

#include "ipc/book_snapshot_shm.h"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mde::ipc {

class SnapshotPublisher {
public:
    // `layout` must outlive the publisher. `cadence` = publish once every
    // `cadence` book-mutating messages for `stock_locate` (1 = every message).
    SnapshotPublisher(ShmLayout& layout, uint16_t stock_locate, uint32_t cadence = 1)
        : layout_(layout), locate_(stock_locate), cadence_(cadence) {
        if (cadence == 0) {
            throw std::invalid_argument("SnapshotPublisher: cadence must be >= 1");
        }
    }

    // Publish hook: call after each Manager::process(msg) with its return
    // value. Publishes iff the message mutated the tracked symbol and the
    // cadence counter fires. Returns true if a snapshot was published.
    template <typename Manager>
    bool on_processed(const Manager& mgr, std::optional<uint16_t> mutated) {
        if (!mutated || *mutated != locate_) {
            return false;
        }
        if (++since_publish_ < cadence_) {
            return false;
        }
        const auto* book = mgr.get_book(locate_);
        if (book == nullptr) {
            return false;
        }
        publish(*book);
        return true;
    }

    // Unconditional publish of `book`'s current state.
    template <typename Book>
    void publish(const Book& book) {
        since_publish_ = 0;
        BookSnapshot s{}; // value-init: every byte, including pads, is zero
        s.magic = kSnapshotMagic;
        s.schema_version = layout_.header.version.load(std::memory_order_relaxed);
        s.stock_locate = locate_;
        s.sequence_number = ++published_;
        const auto bb = book.best_bid();
        const auto ba = book.best_ask();
        s.best_bid_raw = bb ? *bb : 0;
        s.best_ask_raw = ba ? *ba : 0;
        s.bid_qty_at_best = book.bid_qty_at_best();
        s.ask_qty_at_best = book.ask_qty_at_best();

        std::pair<uint32_t, uint32_t> tmp[kMaxDepthLevels];
        const size_t nb = book.depth('B', kMaxDepthLevels, tmp);
        for (size_t i = 0; i < nb; ++i) {
            s.bid_levels[i] = {tmp[i].first, tmp[i].second};
        }
        s.bid_depth_count = static_cast<uint32_t>(nb);
        const size_t na = book.depth('S', kMaxDepthLevels, tmp);
        for (size_t i = 0; i < na; ++i) {
            s.ask_levels[i] = {tmp[i].first, tmp[i].second};
        }
        s.ask_depth_count = static_cast<uint32_t>(na);

        publish_snapshot(s);
    }

    // Stamps the time, checksum and repeated timestamp, then stores. Public so
    // tests can publish hand-built snapshots through the same final path.
    void publish_snapshot(BookSnapshot& s) {
        const uint64_t now = static_cast<uint64_t>(steady_now_ns());
        s.writer_timestamp_ns = now;
        s.writer_timestamp_ns_copy = now;
        s.checksum = snapshot_checksum(s);
        layout_.snapshot.store(s);
        if (!ready_marked_) {
            layout_.header.ready.store(1, std::memory_order_release);
            ready_marked_ = true;
        }
    }

    // After the last publish: tells readers the stream is complete.
    void finish() { layout_.header.done.store(1, std::memory_order_release); }

    uint64_t published() const noexcept { return published_; }

private:
    ShmLayout& layout_;
    uint16_t locate_;
    uint32_t cadence_;
    uint32_t since_publish_ = 0;
    uint64_t published_ = 0;
    bool ready_marked_ = false;
};

} // namespace mde::ipc

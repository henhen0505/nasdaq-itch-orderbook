#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace mde {

// Open-addressing hash table from a uint64_t order reference to a small
// trivially-copyable value, used as the PoolPolicy order index
// (OrderBookImpl::orders_by_ref_). One contiguous array, allocated at
// construction; insert/find/erase never allocate unless the table has to grow.
//
// Design:
//  - Hash: Fibonacci multiplicative (key * 2^64/phi, top bits). ITCH order
//    references are close to sequential, which a plain `key & mask` would map
//    to consecutive slots; the multiply spreads them across the table.
//  - Probing: linear, and ALWAYS bounded by capacity() steps. A table with no
//    Empty slot is a bug (the load limit below prevents it), and find()/
//    insert() fail loudly instead of looping forever.
//  - Deletion: tombstones (Entry::state == kDeleted). insert() reuses the
//    FIRST Deleted-or-Empty slot on the probe path, but only after probing on
//    to the first Empty slot to confirm the key is not present further along
//    (otherwise a duplicate could be created behind a tombstone).
//  - Load limit: Occupied + Deleted slots may not exceed 70% of capacity.
//    When an insert that claims an Empty slot would cross it, the table is
//    rebuilt (doubled if the live entries are > 35% of capacity, otherwise
//    rebuilt at the same size to drop tombstones). That is a heap allocation
//    on the hot path, so it is never silent: growth_count() increments, and
//    callers/tests treat a non-zero count after warmup as a failure.
//
// Pointers returned by find()/insert() are invalidated by any later insert()
// (growth) -- erase(Entry*) must be given a pointer from a find() with no
// insert in between. Single-threaded by design.
template <typename Value>
class FlatOrderMap {
    static_assert(std::is_trivially_copyable_v<Value> && std::is_trivially_destructible_v<Value>,
                  "FlatOrderMap values live in zero-initialised raw storage");

public:
    enum : uint8_t { kEmpty = 0, kOccupied = 1, kDeleted = 2 };

    struct Entry {
        uint64_t key;
        Value value;
        uint8_t state;
    };

    // `capacity` is rounded up to a power of two, minimum 8.
    explicit FlatOrderMap(size_t capacity) { allocate(round_up(capacity)); }

    FlatOrderMap(const FlatOrderMap&) = delete;
    FlatOrderMap& operator=(const FlatOrderMap&) = delete;
    FlatOrderMap(FlatOrderMap&&) = delete;
    FlatOrderMap& operator=(FlatOrderMap&&) = delete;

    // The Occupied entry for `key`, or nullptr.
    Entry* find(uint64_t key) { return const_cast<Entry*>(std::as_const(*this).find(key)); }
    const Entry* find(uint64_t key) const {
        size_t i = home(key);
        for (size_t probes = 0; probes < capacity_; ++probes) {
            const Entry& e = slots_[i];
            if (e.state == kEmpty) {
                return nullptr;
            }
            if (e.state == kOccupied && e.key == key) {
                return &e;
            }
            i = (i + 1) & mask_;
        }
        // Every slot probed and none Empty: the load limit was violated.
        throw std::logic_error("FlatOrderMap::find: no empty slot (table corrupted)");
    }

    // Insert-or-assign (same effect as unordered_map::operator[] = v, which the
    // StdPolicy index uses): an existing key's value is overwritten. Returns
    // the entry. May grow the table (counted in growth_count()).
    Entry* insert(uint64_t key, const Value& value) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            size_t i = home(key);
            Entry* first_free = nullptr;
            bool found_empty = false;
            for (size_t probes = 0; probes < capacity_; ++probes) {
                Entry& e = slots_[i];
                if (e.state == kEmpty) {
                    found_empty = true;
                    if (first_free == nullptr) {
                        first_free = &e;
                    }
                    break; // key is absent: the chain ends at the first Empty
                }
                if (e.state == kOccupied && e.key == key) {
                    e.value = value;
                    return &e;
                }
                if (e.state == kDeleted && first_free == nullptr) {
                    first_free = &e;
                }
                i = (i + 1) & mask_;
            }
            if (!found_empty) {
                throw std::logic_error("FlatOrderMap::insert: no empty slot (table corrupted)");
            }
            if (first_free->state == kDeleted) {
                // Tombstone reclaim: occupied+deleted does not change.
                --tombstones_;
            } else if (used() + 1 > max_used()) {
                rebuild(); // counted growth; re-probe in the new table
                continue;
            }
            first_free->key = key;
            first_free->value = value;
            first_free->state = kOccupied;
            ++size_;
            return first_free;
        }
        throw std::logic_error("FlatOrderMap::insert: rebuild did not make room");
    }

    // Marks the entry Deleted. `entry` must be a live pointer from find()/insert().
    void erase(Entry* entry) {
        if (entry == nullptr || entry < slots_.get() || entry >= slots_.get() + capacity_ ||
            entry->state != kOccupied) {
            throw std::logic_error("FlatOrderMap::erase: not an occupied entry of this map");
        }
        entry->state = kDeleted;
        --size_;
        ++tombstones_;
    }

    // Grows (counted) if `n` live entries would not fit under the load limit.
    void reserve(size_t n) {
        if (n <= max_used()) {
            return;
        }
        size_t cap = capacity_;
        while (n > cap * 7 / 10) {
            cap <<= 1;
        }
        rebuild_to(cap);
    }

    size_t size() const { return size_; }
    size_t capacity() const { return capacity_; }
    size_t tombstones() const { return tombstones_; }
    // Number of times the table was reallocated after construction.
    uint64_t growth_count() const { return growth_count_; }

private:
    static size_t round_up(size_t n) {
        size_t c = 8;
        while (c < n) {
            c <<= 1;
        }
        return c;
    }

    size_t home(uint64_t key) const {
        return static_cast<size_t>((key * 0x9E3779B97F4A7C15ULL) >> shift_);
    }
    size_t used() const { return size_ + tombstones_; }
    size_t max_used() const { return capacity_ * 7 / 10; }

    void allocate(size_t cap) {
        capacity_ = cap;
        mask_ = cap - 1;
        unsigned bits = 0;
        while ((size_t{1} << bits) < cap) {
            ++bits;
        }
        shift_ = 64 - bits;
        slots_.reset(new Entry[cap]()); // value-initialised: state == kEmpty
        size_ = 0;
        tombstones_ = 0;
    }

    void rebuild() { rebuild_to(size_ > capacity_ * 7 / 20 ? capacity_ * 2 : capacity_); }

    void rebuild_to(size_t new_capacity) {
        std::unique_ptr<Entry[]> old = std::move(slots_);
        const size_t old_cap = capacity_;
        allocate(new_capacity);
        ++growth_count_;
        for (size_t j = 0; j < old_cap; ++j) {
            const Entry& e = old[j];
            if (e.state != kOccupied) {
                continue;
            }
            size_t i = home(e.key);
            while (slots_[i].state != kEmpty) { // table is at most 35% full here: terminates
                i = (i + 1) & mask_;
            }
            slots_[i] = e;
            ++size_;
        }
    }

    std::unique_ptr<Entry[]> slots_;
    size_t capacity_ = 0;
    size_t mask_ = 0;
    unsigned shift_ = 0;
    size_t size_ = 0;       // Occupied
    size_t tombstones_ = 0; // Deleted
    uint64_t growth_count_ = 0;
};

} // namespace mde

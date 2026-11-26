// A flat open-addressing hash map from order id to pointer.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "lobsim/types.hpp"

namespace lobsim {

// IdMap maps OrderId to T*. It replaces std::unordered_map on the hot path:
//
//   * One flat array of {key, pointer} pairs. A lookup is a hash, usually
//     one cache line, and a short linear scan. Node-based maps instead
//     allocate on every insert and chase a pointer on every lookup.
//   * Linear probing with backward-shift deletion. Erasing pulls later
//     entries of the same probe run back into the hole, so there are no
//     tombstones and probe lengths never degrade under churn, which
//     matters for an order book, where most entries are short-lived.
//   * Fibonacci hashing (multiply by 2^64/phi, keep the top bits) spreads
//     sequential ids, which is how exchanges usually assign them.
//   * Load factor stays at or below 1/2. After reserve(n), inserting up to
//     n keys never allocates.
//
// A null pointer marks an empty slot, so stored pointers must not be null.
template <class T>
class IdMap {
 public:
  IdMap() { rehash(16); }

  T* find(OrderId key) const noexcept {
    for (std::size_t i = home(key);; i = (i + 1) & mask_) {
      const Entry& e = slots_[i];
      if (e.value == nullptr) return nullptr;
      if (e.key == key) return e.value;
    }
  }

  bool contains(OrderId key) const noexcept { return find(key) != nullptr; }

  // Precondition: key is not present, value is not null.
  void insert(OrderId key, T* value) {
    if ((size_ + 1) * 2 > slots_.size()) rehash(slots_.size() * 2);
    place(key, value);
    ++size_;
  }

  // Returns false if the key was not present.
  bool erase(OrderId key) noexcept {
    std::size_t i = home(key);
    for (;; i = (i + 1) & mask_) {
      if (slots_[i].value == nullptr) return false;
      if (slots_[i].key == key) break;
    }
    // Backward shift: walk the rest of the probe run. An entry may move
    // into the hole at i unless its home slot lies cyclically in (i, j],
    // since moving it before its home would make it unreachable.
    for (std::size_t j = (i + 1) & mask_; slots_[j].value != nullptr; j = (j + 1) & mask_) {
      const std::size_t h = home(slots_[j].key);
      if (((j - h) & mask_) >= ((j - i) & mask_)) {
        slots_[i] = slots_[j];
        i = j;
      }
    }
    slots_[i].value = nullptr;
    --size_;
    return true;
  }

  // Makes room for n keys without further allocation.
  void reserve(std::size_t n) {
    const std::size_t want = std::bit_ceil(std::max<std::size_t>(16, n * 2));
    if (want > slots_.size()) rehash(want);
  }

  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  std::size_t capacity() const noexcept { return slots_.size() / 2; }

 private:
  struct Entry {
    OrderId key;
    T* value;
  };

  std::size_t home(OrderId key) const noexcept {
    return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  void place(OrderId key, T* value) noexcept {
    std::size_t i = home(key);
    while (slots_[i].value != nullptr) i = (i + 1) & mask_;
    slots_[i] = Entry{key, value};
  }

  void rehash(std::size_t capacity) {
    std::vector<Entry> old(capacity, Entry{0, nullptr});
    old.swap(slots_);
    mask_ = capacity - 1;
    shift_ = 64 - std::countr_zero(capacity);
    for (const Entry& e : old) {
      if (e.value != nullptr) place(e.key, e.value);
    }
  }

  std::vector<Entry> slots_;
  std::size_t size_ = 0;
  std::size_t mask_ = 0;
  int shift_ = 64;
};

}  // namespace lobsim

// Book nodes and interchangeable price-level containers.
#pragma once

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "lobsim/order.hpp"
#include "lobsim/types.hpp"

namespace lobsim {

struct BookOptions {
  // Highest valid price, in ticks. Only ArrayLevels needs a bound; it
  // reserves one slot per possible price.
  Price max_price = (Price{1} << 20) - 1;
};

namespace detail {

struct Level;

// A resting order, sized and aligned to exactly one 64-byte cache line.
// Its price lives in its level, not here, which is what makes it fit.
struct alignas(64) Order {
  OrderId id;
  Qty qty;      // visible remaining
  Qty hidden;   // iceberg reserve not yet shown
  Qty display;  // iceberg peak size, 0 if not an iceberg
  OwnerId owner;
  Side side;
  StpMode stp;
  bool post_only;
  Order* prev;
  Order* next;
  Level* level;
};
static_assert(sizeof(void*) != 8 || sizeof(Order) == 64, "Order should fill one cache line");

// All resting orders at one price, in time priority.
struct Level {
  Price price;
  Qty total;  // visible quantity
  std::uint32_t count;
  Order* head;
  Order* tail;
};

}  // namespace detail

// A LevelStore holds one side's price levels and knows which is best. The
// book owns the Level objects; a store only indexes them by price. Besides
// what the concept checks, a store provides
//   template <class Make> Level* find_or_insert(Price, Make make);
//   template <class Fn> void for_each(Fn fn) const;  // best first; stop when fn returns false
template <class S>
concept LevelStore = requires(S& s, const S& cs, Price p, detail::Level* l, std::size_t n) {
  requires std::constructible_from<S, Side, const BookOptions&>;
  { cs.empty() } -> std::convertible_to<bool>;
  { cs.size() } -> std::convertible_to<std::size_t>;
  { cs.best() } -> std::same_as<detail::Level*>;  // nullptr when empty
  { cs.find(p) } -> std::same_as<detail::Level*>;  // nullptr when absent
  { cs.valid(p) } -> std::convertible_to<bool>;    // can this store hold price p?
  s.erase(l);
  s.reserve(n);
};

// Levels in a vector sorted worst to best, so the best level is at the
// back. Almost all activity is near the top of the book, where inserting
// or erasing shifts only a few pointers, and the hot levels share cache
// lines. Deep inserts cost O(levels) pointer moves.
class SortedVectorLevels {
 public:
  using Level = detail::Level;

  SortedVectorLevels(Side side, const BookOptions&) : side_(side) {}

  bool empty() const noexcept { return v_.empty(); }
  std::size_t size() const noexcept { return v_.size(); }
  Level* best() const noexcept { return v_.empty() ? nullptr : v_.back(); }
  bool valid(Price) const noexcept { return true; }
  void reserve(std::size_t n) { v_.reserve(n); }

  Level* find(Price p) const {
    auto it = locate(p);
    return it != v_.end() && (*it)->price == p ? *it : nullptr;
  }

  template <class Make>
  Level* find_or_insert(Price p, Make&& make) {
    auto it = locate(p);
    if (it != v_.end() && (*it)->price == p) return *it;
    Level* l = make();
    v_.insert(it, l);
    return l;
  }

  void erase(Level* l) {
    if (l == v_.back()) {
      v_.pop_back();  // the common case: the best level emptied
    } else {
      v_.erase(locate(l->price));
    }
  }

  template <class Fn>
  void for_each(Fn&& fn) const {
    for (auto it = v_.rbegin(); it != v_.rend(); ++it) {
      if (!fn(static_cast<const Level*>(*it))) return;
    }
  }

 private:
  std::vector<Level*>::const_iterator locate(Price p) const {
    return std::lower_bound(v_.begin(), v_.end(), p, [this](const Level* l, Price q) {
      return better(side_, q, l->price);  // l is worse than q
    });
  }

  Side side_;
  std::vector<Level*> v_;
};

// Levels in a std::map: O(log n) everywhere and a heap node per level. The
// textbook choice, kept as a baseline for comparison.
class MapLevels {
 public:
  using Level = detail::Level;

  MapLevels(Side side, const BookOptions&) : side_(side) {}

  bool empty() const noexcept { return m_.empty(); }
  std::size_t size() const noexcept { return m_.size(); }
  Level* best() const noexcept { return m_.empty() ? nullptr : m_.begin()->second; }
  bool valid(Price) const noexcept { return true; }
  void reserve(std::size_t) {}

  Level* find(Price p) const {
    auto it = m_.find(key(p));
    return it == m_.end() ? nullptr : it->second;
  }

  template <class Make>
  Level* find_or_insert(Price p, Make&& make) {
    auto [it, inserted] = m_.try_emplace(key(p), nullptr);
    if (inserted) it->second = make();
    return it->second;
  }

  void erase(Level* l) { m_.erase(key(l->price)); }

  template <class Fn>
  void for_each(Fn&& fn) const {
    for (const auto& [k, l] : m_) {
      if (!fn(static_cast<const Level*>(l))) return;
    }
  }

 private:
  // Negating bid prices makes begin() the best level on both sides.
  Price key(Price p) const noexcept { return side_ == Side::Buy ? -p : p; }

  Side side_;
  std::map<Price, Level*> m_;
};

// Levels in a dense array indexed by price, the usual layout in
// production matching engines. Lookup and insert are a single array
// access. When the best level empties, the next best is found through a
// two-level bitmap of occupied prices: a word scan, then one bit per word
// in a summary, so even a gap of thousands of ticks takes a handful of
// instructions. The cost is memory proportional to the price range and a
// hard upper bound on prices.
class ArrayLevels {
 public:
  using Level = detail::Level;

  ArrayLevels(Side side, const BookOptions& opts)
      : side_(side),
        n_(static_cast<std::size_t>(opts.max_price) + 1),
        slots_(n_, nullptr),
        bits_((n_ + 63) / 64, 0),
        summary_((bits_.size() + 63) / 64, 0) {}

  bool empty() const noexcept { return size_ == 0; }
  std::size_t size() const noexcept { return size_; }
  Level* best() const noexcept { return best_ < 0 ? nullptr : slots_[static_cast<std::size_t>(best_)]; }
  bool valid(Price p) const noexcept { return p >= 0 && static_cast<std::size_t>(p) < n_; }
  void reserve(std::size_t) {}

  Level* find(Price p) const noexcept {
    return valid(p) ? slots_[static_cast<std::size_t>(p)] : nullptr;
  }

  template <class Make>
  Level* find_or_insert(Price p, Make&& make) {
    Level*& slot = slots_[static_cast<std::size_t>(p)];
    if (slot == nullptr) {
      slot = make();
      set_bit(static_cast<std::size_t>(p));
      ++size_;
      if (best_ < 0 || better(side_, p, best_)) best_ = p;
    }
    return slot;
  }

  void erase(Level* l) noexcept {
    const auto p = static_cast<std::size_t>(l->price);
    slots_[p] = nullptr;
    clear_bit(p);
    --size_;
    if (l->price == best_) best_ = next_worse(best_);
  }

  template <class Fn>
  void for_each(Fn&& fn) const {
    for (Price p = best_; p >= 0; p = next_worse(p)) {
      if (!fn(static_cast<const Level*>(slots_[static_cast<std::size_t>(p)]))) return;
    }
  }

 private:
  Price next_worse(Price p) const noexcept {
    return side_ == Side::Buy ? prev_set(static_cast<std::size_t>(p))
                              : next_set(static_cast<std::size_t>(p));
  }

  void set_bit(std::size_t p) noexcept {
    bits_[p >> 6] |= std::uint64_t{1} << (p & 63);
    summary_[p >> 12] |= std::uint64_t{1} << ((p >> 6) & 63);
  }

  void clear_bit(std::size_t p) noexcept {
    const std::size_t w = p >> 6;
    bits_[w] &= ~(std::uint64_t{1} << (p & 63));
    if (bits_[w] == 0) summary_[w >> 6] &= ~(std::uint64_t{1} << (w & 63));
  }

  // Lowest occupied price above p, or -1.
  Price next_set(std::size_t p) const noexcept {
    std::size_t i = p + 1;
    if (i >= n_) return -1;
    std::size_t w = i >> 6;
    if (std::uint64_t word = bits_[w] & (~std::uint64_t{0} << (i & 63))) {
      return static_cast<Price>((w << 6) + std::countr_zero(word));
    }
    std::size_t sw = w + 1;  // first word left to search
    for (std::size_t s = sw >> 6; s < summary_.size(); ++s) {
      std::uint64_t sm = summary_[s];
      if (s == (sw >> 6)) sm &= ~std::uint64_t{0} << (sw & 63);
      if (sm != 0) {
        const std::size_t wi = (s << 6) + std::countr_zero(sm);
        return static_cast<Price>((wi << 6) + std::countr_zero(bits_[wi]));
      }
    }
    return -1;
  }

  // Highest occupied price below p, or -1.
  Price prev_set(std::size_t p) const noexcept {
    if (p == 0) return -1;
    const std::size_t i = p - 1;
    const std::size_t w = i >> 6;
    if (std::uint64_t word = bits_[w] & (~std::uint64_t{0} >> (63 - (i & 63)))) {
      return static_cast<Price>((w << 6) + 63 - std::countl_zero(word));
    }
    if (w == 0) return -1;
    const std::size_t sw = w - 1;  // last word left to search
    for (std::size_t s = (sw >> 6) + 1; s-- > 0;) {
      std::uint64_t sm = summary_[s];
      if (s == (sw >> 6)) sm &= ~std::uint64_t{0} >> (63 - (sw & 63));
      if (sm != 0) {
        const std::size_t wi = (s << 6) + 63 - std::countl_zero(sm);
        return static_cast<Price>((wi << 6) + 63 - std::countl_zero(bits_[wi]));
      }
    }
    return -1;
  }

  Side side_;
  std::size_t n_;
  std::vector<Level*> slots_;
  std::vector<std::uint64_t> bits_;     // bit p: a level exists at price p
  std::vector<std::uint64_t> summary_;  // bit w: bits_[w] is non-zero
  std::size_t size_ = 0;
  Price best_ = -1;
};

}  // namespace lobsim

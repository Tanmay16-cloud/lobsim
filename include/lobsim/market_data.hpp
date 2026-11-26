// Market data consumers: rebuild views of the book from its update streams.
//
// These are what a client of the exchange would run. They see only the
// book's market data callbacks, never its internals, and the tests check
// that the views they rebuild always equal the book's own.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "lobsim/order_book.hpp"
#include "lobsim/types.hpp"

namespace lobsim {

// Best bid and offer with their visible sizes (L1).
struct Quote {
  std::optional<Price> bid, ask;
  Qty bid_qty = 0, ask_qty = 0;
  friend bool operator==(const Quote&, const Quote&) = default;
};

// Aggregated depth by price (L2), rebuilt from level updates.
class DepthBook {
 public:
  void on_level(Side side, Price price, Qty qty, std::uint32_t count) {
    auto& m = side == Side::Buy ? bids_ : asks_;
    if (count == 0) {
      m.erase(price);
    } else {
      m[price] = {qty, count};
    }
  }

  // Up to n levels, best first.
  std::vector<LevelView> depth(Side side, std::size_t n) const {
    std::vector<LevelView> out;
    auto emit = [&](auto first, auto last) {
      for (; first != last && out.size() < n; ++first) {
        out.push_back({first->first, first->second.qty, first->second.count});
      }
    };
    if (side == Side::Buy) {
      emit(bids_.rbegin(), bids_.rend());
    } else {
      emit(asks_.begin(), asks_.end());
    }
    return out;
  }

  Quote top() const {
    Quote q;
    if (!bids_.empty()) {
      auto it = std::prev(bids_.end());
      q.bid = it->first;
      q.bid_qty = it->second.qty;
    }
    if (!asks_.empty()) {
      q.ask = asks_.begin()->first;
      q.ask_qty = asks_.begin()->second.qty;
    }
    return q;
  }

 private:
  struct Agg {
    Qty qty;
    std::uint32_t count;
  };
  std::map<Price, Agg> bids_, asks_;
};

// Order-by-order book (L3), rebuilt from order updates. Knows each visible
// order's place in its queue but, like any market participant, nothing
// about hidden iceberg reserves.
class OrderFeedBook {
 public:
  void on_order_added(OrderId id, Side side, Price price, Qty qty) {
    auto& queue = (side == Side::Buy ? bids_ : asks_)[price];
    queue.push_back(id);
    orders_[id] = Entry{side, price, qty, std::prev(queue.end())};
  }

  void on_order_updated(OrderId id, Qty qty) { orders_.at(id).qty = qty; }

  void on_order_removed(OrderId id) {
    auto it = orders_.find(id);
    auto& m = it->second.side == Side::Buy ? bids_ : asks_;
    auto level = m.find(it->second.price);
    level->second.erase(it->second.pos);
    if (level->second.empty()) m.erase(level);
    orders_.erase(it);
  }

  // Every visible order on one side in priority order. `qty` and `visible`
  // both hold the visible quantity.
  std::vector<OrderView> orders(Side side) const {
    std::vector<OrderView> out;
    auto emit = [&](auto first, auto last) {
      for (; first != last; ++first) {
        for (OrderId id : first->second) {
          const Entry& e = orders_.at(id);
          out.push_back({id, side, e.price, e.qty, e.qty});
        }
      }
    };
    if (side == Side::Buy) {
      emit(bids_.rbegin(), bids_.rend());
    } else {
      emit(asks_.begin(), asks_.end());
    }
    return out;
  }

  std::size_t size() const noexcept { return orders_.size(); }

 private:
  struct Entry {
    Side side;
    Price price;
    Qty qty;
    std::list<OrderId>::iterator pos;
  };
  std::map<Price, std::list<OrderId>> bids_, asks_;
  std::unordered_map<OrderId, Entry> orders_;
};

}  // namespace lobsim

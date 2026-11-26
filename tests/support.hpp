// Test helpers: an event recorder and a deliberately simple reference book.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <ostream>
#include <vector>

#include "lobsim/order_book.hpp"

namespace lobsim::test {

// One execution report, flattened so event logs compare with ==.
struct Event {
  enum Kind : std::uint8_t { Accept, Fill, Cancel, Replace, Reject, Trigger } kind;
  OrderId id = 0;     // taker for fills
  OrderId other = 0;  // maker for fills
  Price price = 0;
  Qty qty = 0;
  int code = 0;       // side for fills, reason for cancels and rejects

  friend bool operator==(const Event&, const Event&) = default;
  friend std::ostream& operator<<(std::ostream& os, const Event& e) {
    static const char* names[] = {"accept", "fill", "cancel", "replace", "reject", "trigger"};
    return os << names[e.kind] << "{id=" << e.id << " other=" << e.other << " px=" << e.price
              << " qty=" << e.qty << " code=" << e.code << "}";
  }
};

// Records execution reports; ignores market data.
struct Recorder : NullListener {
  std::vector<Event> events;

  void on_accept(OrderId id) { events.push_back({Event::Accept, id}); }
  void on_trade(const Trade& t) {
    events.push_back(
        {Event::Fill, t.taker, t.maker, t.price, t.qty, static_cast<int>(t.taker_side)});
  }
  void on_cancel(OrderId id, Qty q, CancelReason r) {
    events.push_back({Event::Cancel, id, 0, 0, q, static_cast<int>(r)});
  }
  void on_replace(OrderId id, Price p, Qty q) {
    events.push_back({Event::Replace, id, 0, p, q});
  }
  void on_reject(OrderId id, RejectReason r) {
    events.push_back({Event::Reject, id, 0, 0, 0, static_cast<int>(r)});
  }
  void on_trigger(OrderId id) { events.push_back({Event::Trigger, id}); }
};

// NaiveBook implements the same contract as OrderBook in the most obvious
// way possible: flat lists of orders and stops, scanned linearly, and
// sorted when an order matters. Rather than predicting whether a FOK order
// can fill, it tries it on a copy of the book. It is far too slow for real
// use but easy to convince yourself is correct, which makes it the oracle
// for differential tests.
template <BookListener Listener>
class NaiveBook {
 public:
  explicit NaiveBook(Listener& l) : l_(l) {}

  void submit(const NewOrder& r) {
    if (auto why = check(r)) return l_.on_reject(r.id, *why);
    l_.on_accept(r.id);
    if (r.type == OrderType::Stop || r.type == OrderType::StopLimit) {
      bool hit = s_.last && (r.side == Side::Buy ? *s_.last >= r.stop_price
                                                 : *s_.last <= r.stop_price);
      if (hit) {
        pending_.push_back(r);
      } else {
        stops_.push_back({r, stop_seq_++});
      }
    } else {
      exec(r);
    }
    cascade();
  }

  void add_limit(OrderId id, Side side, Price price, Qty qty) {
    submit({.id = id, .side = side, .qty = qty, .price = price});
  }
  void add_market(OrderId id, Side side, Qty qty) {
    submit({.id = id, .side = side, .qty = qty, .type = OrderType::Market});
  }

  void cancel(OrderId id) {
    if (Ref* o = lookup(id)) {
      Qty q = o->vis + o->hid;
      erase(id);
      return l_.on_cancel(id, q, CancelReason::Requested);
    }
    for (std::size_t i = 0; i < stops_.size(); ++i) {
      if (stops_[i].order.id == id) {
        Qty q = stops_[i].order.qty;
        stops_.erase(stops_.begin() + static_cast<std::ptrdiff_t>(i));
        return l_.on_cancel(id, q, CancelReason::Requested);
      }
    }
    l_.on_reject(id, RejectReason::UnknownOrder);
  }

  void modify(OrderId id, Price price, Qty qty) {
    Ref* o = lookup(id);
    if (!o) return l_.on_reject(id, is_stop_id(id) ? RejectReason::NotModifiable
                                                   : RejectReason::UnknownOrder);
    if (qty <= 0) return l_.on_reject(id, RejectReason::InvalidQty);
    if (price <= 0) return l_.on_reject(id, RejectReason::InvalidPrice);
    bool in_place = price == o->price && qty <= o->vis + o->hid;
    if (!in_place && o->post_only && crosses_book(o->side, price)) {
      return l_.on_reject(id, RejectReason::WouldCross);
    }
    l_.on_replace(id, price, qty);
    if (in_place) {
      if (qty < o->vis) {
        o->vis = qty;
        o->hid = 0;
      } else {
        o->hid = qty - o->vis;
      }
      return;
    }
    NewOrder again{.id = id, .side = o->side, .qty = qty, .price = price,
                   .display = o->display, .post_only = o->post_only,
                   .owner = o->owner, .stp = o->stp};
    erase(id);
    exec(again);
    cascade();
  }

  // All resting orders on one side in priority order.
  std::vector<OrderView> snapshot(Side side) const {
    std::vector<Ref> v;
    for (const auto& o : s_.orders) {
      if (o.side == side) v.push_back(o);
    }
    std::sort(v.begin(), v.end(), [](const Ref& a, const Ref& b) { return ahead(a, b); });
    std::vector<OrderView> out;
    for (const auto& o : v) out.push_back({o.id, o.side, o.price, o.vis + o.hid, o.vis});
    return out;
  }

  // Ids of all live orders: resting and waiting stops.
  std::vector<OrderId> live_ids() const {
    std::vector<OrderId> ids;
    for (const auto& o : s_.orders) ids.push_back(o.id);
    for (const auto& s : stops_) ids.push_back(s.order.id);
    return ids;
  }

  std::size_t stop_count() const { return stops_.size(); }
  std::optional<Price> last_trade_price() const { return s_.last; }

 private:
  struct Ref {
    OrderId id;
    Side side;
    Price price;
    Qty vis, hid, display;
    OwnerId owner;
    StpMode stp;
    bool post_only;
    std::uint64_t seq;
  };

  struct Stop {
    NewOrder order;
    std::uint64_t seq;
  };

  // Everything matching can change, so a FOK trial run can be undone by
  // restoring a copy.
  struct State {
    std::vector<Ref> orders;
    std::uint64_t seq = 0;
    std::optional<Price> last;
    bool traded = false;
    Price lo = 0, hi = 0;
  };

  // Priority among orders on the same side.
  static bool ahead(const Ref& a, const Ref& b) {
    if (a.price != b.price) return better(a.side, a.price, b.price);
    return a.seq < b.seq;
  }

  std::optional<RejectReason> check(const NewOrder& r) {
    const bool limit_px = r.type == OrderType::Limit || r.type == OrderType::StopLimit;
    const bool stop = r.type == OrderType::Stop || r.type == OrderType::StopLimit;
    if (r.qty <= 0 || r.display < 0) return RejectReason::InvalidQty;
    if ((limit_px && r.price <= 0) || (stop && r.stop_price <= 0)) {
      return RejectReason::InvalidPrice;
    }
    if (r.display > 0 && !(limit_px && r.tif == TimeInForce::GTC)) {
      return RejectReason::InvalidCombination;
    }
    if (r.post_only && !(r.type == OrderType::Limit && r.tif == TimeInForce::GTC)) {
      return RejectReason::InvalidCombination;
    }
    if (lookup(r.id) || is_stop_id(r.id)) return RejectReason::DuplicateId;
    if (r.post_only && crosses_book(r.side, r.price)) return RejectReason::WouldCross;
    return std::nullopt;
  }

  Ref* best_of(Side side) {
    Ref* best = nullptr;
    for (auto& o : s_.orders) {
      if (o.side == side && (!best || ahead(o, *best))) best = &o;
    }
    return best;
  }

  bool crosses_book(Side side, Price price) {
    Ref* b = best_of(opposite(side));
    return b && crosses(side, price, b->price);
  }

  Ref* lookup(OrderId id) {
    for (auto& o : s_.orders) {
      if (o.id == id) return &o;
    }
    return nullptr;
  }

  bool is_stop_id(OrderId id) const {
    for (const auto& s : stops_) {
      if (s.order.id == id) return true;
    }
    return false;
  }

  void erase(OrderId id) {
    s_.orders.erase(std::find_if(s_.orders.begin(), s_.orders.end(),
                                 [id](const Ref& o) { return o.id == id; }));
  }

  void exec(const NewOrder& r) {
    if (r.tif == TimeInForce::FOK) {
      State saved = s_;
      bool blocked = false;
      Qty left = match(r, blocked, /*emit=*/false);
      s_ = std::move(saved);
      if (left > 0) return l_.on_cancel(r.id, r.qty, CancelReason::FillOrKill);
    }
    bool blocked = false;
    Qty left = match(r, blocked, /*emit=*/true);
    if (left == 0) return;
    if (blocked) {
      l_.on_cancel(r.id, left, CancelReason::SelfTrade);
    } else if (r.type == OrderType::Market || r.tif != TimeInForce::GTC) {
      l_.on_cancel(r.id, left, CancelReason::Unfilled);
    } else {
      Qty vis = r.display > 0 ? std::min(r.display, left) : left;
      s_.orders.push_back({r.id, r.side, r.price, vis, left - vis, r.display, r.owner, r.stp,
                           r.post_only, s_.seq++});
    }
  }

  Qty match(const NewOrder& r, bool& blocked, bool emit) {
    Qty qty = r.qty;
    while (qty > 0) {
      Ref* best = best_of(opposite(r.side));
      if (!best) break;
      if (r.type != OrderType::Market && !crosses(r.side, r.price, best->price)) break;
      if (r.stp != StpMode::None && r.owner != 0 && best->owner == r.owner) {
        if (r.stp == StpMode::CancelResting || r.stp == StpMode::CancelBoth) {
          OrderId id = best->id;
          Qty q = best->vis + best->hid;
          erase(id);
          if (emit) l_.on_cancel(id, q, CancelReason::SelfTrade);
        }
        if (r.stp != StpMode::CancelResting) {
          blocked = true;
          break;
        }
        continue;
      }
      Qty fill = std::min(qty, best->vis);
      best->vis -= fill;
      qty -= fill;
      if (!s_.traded) {
        s_.lo = s_.hi = best->price;
        s_.traded = true;
      }
      s_.lo = std::min(s_.lo, best->price);
      s_.hi = std::max(s_.hi, best->price);
      s_.last = best->price;
      if (emit) l_.on_trade(Trade{best->id, r.id, r.side, best->price, fill});
      if (best->vis == 0) {
        if (best->hid > 0) {
          best->vis = std::min(best->display, best->hid);
          best->hid -= best->vis;
          best->seq = s_.seq++;  // a refilled peak goes to the back
        } else {
          erase(best->id);
        }
      }
    }
    return qty;
  }

  // Triggers stops for the trades since the last call, then executes
  // triggered stops one at a time until nothing more triggers.
  void cascade() {
    collect();
    while (!pending_.empty()) {
      NewOrder r = pending_.front();
      pending_.pop_front();
      l_.on_trigger(r.id);
      r.type = r.type == OrderType::Stop ? OrderType::Market : OrderType::Limit;
      exec(r);
      collect();
    }
  }

  void collect() {
    if (!s_.traded) return;
    s_.traded = false;
    std::vector<Stop> buys, sells, keep;
    for (const auto& s : stops_) {
      if (s.order.side == Side::Buy && s.order.stop_price <= s_.hi) {
        buys.push_back(s);
      } else if (s.order.side == Side::Sell && s.order.stop_price >= s_.lo) {
        sells.push_back(s);
      } else {
        keep.push_back(s);
      }
    }
    stops_ = keep;
    std::sort(buys.begin(), buys.end(), [](const Stop& a, const Stop& b) {
      if (a.order.stop_price != b.order.stop_price) return a.order.stop_price < b.order.stop_price;
      return a.seq < b.seq;
    });
    std::sort(sells.begin(), sells.end(), [](const Stop& a, const Stop& b) {
      if (a.order.stop_price != b.order.stop_price) return a.order.stop_price > b.order.stop_price;
      return a.seq < b.seq;
    });
    for (const auto& s : buys) pending_.push_back(s.order);
    for (const auto& s : sells) pending_.push_back(s.order);
  }

  Listener& l_;
  State s_;
  std::vector<Stop> stops_;
  std::uint64_t stop_seq_ = 0;
  std::deque<NewOrder> pending_;
};

}  // namespace lobsim::test

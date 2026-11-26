// A single-instrument limit order book with price-time priority.
#pragma once

#include <algorithm>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lobsim/id_map.hpp"
#include "lobsim/levels.hpp"
#include "lobsim/order.hpp"
#include "lobsim/pool.hpp"
#include "lobsim/types.hpp"

namespace lobsim {

// The book reports everything it does through a listener. It is a template
// parameter rather than a virtual interface, so the calls inline into the
// matching loop and a listener whose methods are empty costs nothing.
//
// There are two groups of callbacks:
//   * Execution reports, addressed to the owners of orders.
//   * Market data: every change to the visible book, at two levels of
//     detail. Level updates (L2) give the new total visible quantity and
//     order count at a price, where a count of zero means the level is gone.
//     Order updates (L3) follow each visible order: added at the back of
//     its price's queue, its visible quantity changed in place, or removed.
//     Either stream on its own is enough to rebuild that view of the book.
//
// For one request, an execution report comes before the market data it
// causes. Listeners must not call back into the book.
template <class L>
concept BookListener = requires(L& l, OrderId id, Side s, Price px, Qty q, std::uint32_t n,
                                const Trade& t, RejectReason rr, CancelReason cr) {
  l.on_accept(id);                 // request passed validation
  l.on_trade(t);                   // one fill
  l.on_cancel(id, q, cr);          // q = quantity that left without trading
  l.on_replace(id, px, q);         // modify accepted: new price, new total quantity
  l.on_reject(id, rr);             // request refused; nothing changed
  l.on_trigger(id);                // a stop order triggered and now executes
  l.on_level(s, px, q, n);         // L2: new visible total and count at a price
  l.on_order_added(id, s, px, q);  // L3: visible order joined the back of a queue
  l.on_order_updated(id, q);       // L3: visible quantity changed in place
  l.on_order_removed(id);          // L3: order left the visible book
};

// Ignores everything. Derive from it and redeclare only the callbacks you
// need: the book calls them statically, so the derived ones are used.
struct NullListener {
  void on_accept(OrderId) {}
  void on_trade(const Trade&) {}
  void on_cancel(OrderId, Qty, CancelReason) {}
  void on_replace(OrderId, Price, Qty) {}
  void on_reject(OrderId, RejectReason) {}
  void on_trigger(OrderId) {}
  void on_level(Side, Price, Qty, std::uint32_t) {}
  void on_order_added(OrderId, Side, Price, Qty) {}
  void on_order_updated(OrderId, Qty) {}
  void on_order_removed(OrderId) {}
};

// Read-only views returned by queries.
struct OrderView {
  OrderId id;
  Side side;
  Price price;
  Qty qty;      // total remaining, including any hidden iceberg reserve
  Qty visible;  // the part shown in market data
  friend bool operator==(const OrderView&, const OrderView&) = default;
};

struct LevelView {
  Price price;
  Qty qty;              // total visible quantity at this price
  std::uint32_t count;  // number of orders at this price
  friend bool operator==(const LevelView&, const LevelView&) = default;
};

// OrderBook matches orders for one instrument.
//
// Layout:
//   * Each resting order is one 64-byte cache line in a pool slot that never
//     moves, so the id index and the per-level queues link to it with raw
//     pointers.
//   * Orders at one price form an intrusive doubly linked FIFO queue, giving
//     O(1) append, O(1) cancel from anywhere, and O(1) fill from the front.
//   * The order index is a flat open-addressing table (IdMap).
//   * How each side finds its price levels is the Levels parameter: a sorted
//     vector (the default), a dense price-indexed array, or a std::map.
//   * Untriggered stop orders wait in ordered maps outside the book. They
//     are rare and off the hot path.
//
// After reserve(n), limit, market, cancel and modify requests never
// allocate as long as the book holds at most n orders (and, for the sorted
// vector, at most n levels per side). Stop orders allocate a map node when
// they are parked.
//
// Order semantics:
//   * Icebergs show at most `display` at a time. When the visible part is
//     filled, it is refilled from the hidden reserve and the order goes to
//     the back of its price's queue. A taker can keep trading with the
//     refilled peak once it has worked through the orders ahead of it.
//   * A stop triggers when any trade prints at or through its stop price:
//     at or above for buy stops, at or below for sell stops. That includes
//     the last trade before the stop arrived. Stops triggered by one order
//     execute after it, buy stops before sell stops, each side in trigger
//     price order (nearest first) and then arrival order. Their trades can
//     trigger further stops, which queue behind them.
//   * Modifying a resting order to a lower quantity at the same price
//     keeps its place in the queue. Any other change sends it to the back,
//     as if it were new, and it trades at once if the new price crosses.
template <BookListener Listener = NullListener, LevelStore Levels = SortedVectorLevels>
class OrderBook {
  using Order = detail::Order;
  using Level = detail::Level;

 public:
  explicit OrderBook(Listener& listener, const BookOptions& opts = {})
      : listener_(listener), bids_(Side::Buy, opts), asks_(Side::Sell, opts) {}

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  // Pre-allocates room for n resting orders, so the hot path never
  // allocates while the book stays within that size.
  void reserve(std::size_t n) {
    const std::size_t max_levels = std::min<std::size_t>(n, 1 << 16);
    order_pool_.reserve(n);
    level_pool_.reserve(max_levels);
    index_.reserve(n);
    bids_.reserve(max_levels);
    asks_.reserve(max_levels);
    pending_.reserve(64);
  }

  // ---- order entry ------------------------------------------------------

  void submit(const NewOrder& req) {
    if (auto why = check(req)) return listener_.on_reject(req.id, *why);
    listener_.on_accept(req.id);
    if (is_stop(req.type)) {
      if (stop_hit(req.side, req.stop_price)) {
        pending_.push_back(req);
      } else {
        park(req);
      }
    } else {
      execute(req);
    }
    run_triggered_stops();
  }

  // Good-till-cancel limit order.
  void add_limit(OrderId id, Side side, Price price, Qty qty) {
    submit({.id = id, .side = side, .qty = qty, .price = price});
  }

  void add_market(OrderId id, Side side, Qty qty) {
    submit({.id = id, .side = side, .qty = qty, .type = OrderType::Market});
  }

  // Cancels a resting order or a stop order that has not triggered yet.
  void cancel(OrderId id) {
    if (Order* o = index_.find(id)) {
      index_.erase(id);
      listener_.on_cancel(id, o->qty + o->hidden, CancelReason::Requested);
      remove(o);
      return;
    }
    if (auto it = stop_index_.find(id); it != stop_index_.end()) {
      auto& stops = it->second.first == Side::Buy ? buy_stops_ : sell_stops_;
      auto node = stops.find(it->second.second);
      const Qty qty = node->second.qty;
      stops.erase(node);
      stop_index_.erase(it);
      listener_.on_cancel(id, qty, CancelReason::Requested);
      return;
    }
    listener_.on_reject(id, RejectReason::UnknownOrder);
  }

  // Changes a resting order's price and total remaining quantity (for an
  // iceberg, visible plus hidden).
  void modify(OrderId id, Price new_price, Qty new_qty) {
    Order* o = index_.find(id);
    if (o == nullptr) {
      return listener_.on_reject(id, stop_index_.contains(id) ? RejectReason::NotModifiable
                                                              : RejectReason::UnknownOrder);
    }
    if (new_qty <= 0) return listener_.on_reject(id, RejectReason::InvalidQty);
    if (new_price <= 0 || !levels(o->side).valid(new_price)) {
      return listener_.on_reject(id, RejectReason::InvalidPrice);
    }
    Level* lvl = o->level;
    const bool in_place = new_price == lvl->price && new_qty <= o->qty + o->hidden;
    if (!in_place && o->post_only && would_cross(o->side, new_price)) {
      return listener_.on_reject(id, RejectReason::WouldCross);
    }
    listener_.on_replace(id, new_price, new_qty);
    if (in_place) {
      // Shrink the hidden reserve first, then the visible part.
      if (new_qty < o->qty) {
        lvl->total -= o->qty - new_qty;
        o->qty = new_qty;
        o->hidden = 0;
        listener_.on_order_updated(id, new_qty);
        listener_.on_level(o->side, lvl->price, lvl->total, lvl->count);
      } else {
        o->hidden = new_qty - o->qty;
      }
      return;
    }
    const NewOrder replacement{.id = id,
                               .side = o->side,
                               .qty = new_qty,
                               .price = new_price,
                               .display = o->display,
                               .post_only = o->post_only,
                               .owner = o->owner,
                               .stp = o->stp};
    index_.erase(id);
    remove(o);
    execute(replacement);
    run_triggered_stops();
  }

  // ---- queries ----------------------------------------------------------

  std::optional<Price> best_bid() const { return best(Side::Buy); }
  std::optional<Price> best_ask() const { return best(Side::Sell); }
  std::optional<Price> last_trade_price() const { return last_; }

  // A resting order. Stop orders that have not triggered are not in the
  // book and are not found here.
  std::optional<OrderView> find(OrderId id) const {
    if (const Order* o = index_.find(id)) return view(o);
    return std::nullopt;
  }

  // Up to `n` levels of one side, best first.
  std::vector<LevelView> depth(Side side, std::size_t n) const {
    std::vector<LevelView> out;
    out.reserve(std::min(n, levels(side).size()));
    levels(side).for_each([&](const Level* l) {
      if (out.size() >= n) return false;
      out.push_back(LevelView{l->price, l->total, l->count});
      return true;
    });
    return out;
  }

  // Calls fn(OrderView) for every resting order on one side in priority
  // order: best price first, earliest arrival first within a price.
  template <class Fn>
  void for_each_order(Side side, Fn&& fn) const {
    levels(side).for_each([&](const Level* l) {
      for (const Order* o = l->head; o != nullptr; o = o->next) fn(view(o));
      return true;
    });
  }

  std::size_t order_count() const noexcept { return index_.size(); }
  std::size_t stop_count() const noexcept { return stop_index_.size(); }
  std::size_t level_count(Side side) const noexcept { return levels(side).size(); }
  bool empty() const noexcept { return index_.empty(); }

  // Walks every internal structure and throws std::logic_error describing
  // the first inconsistency found. For tests; O(book size).
  void check_invariants() const {
    std::size_t seen = 0;
    for (Side side : {Side::Buy, Side::Sell}) {
      const Level* prev_level = nullptr;
      std::size_t nlevels = 0;
      levels(side).for_each([&](const Level* l) {
        ++nlevels;
        if (prev_level && !better(side, prev_level->price, l->price)) {
          fail("levels not strictly ordered best to worst");
        }
        prev_level = l;
        if (levels(side).find(l->price) != l) fail("level not findable by price");
        if (l->head == nullptr || l->count == 0) fail("empty level left in book");
        Qty total = 0;
        std::uint32_t count = 0;
        const Order* prev = nullptr;
        for (const Order* o = l->head; o != nullptr; prev = o, o = o->next) {
          if (o->prev != prev) fail("broken prev link");
          if (o->level != l) fail("order points at wrong level");
          if (o->side != side) fail("order side mismatch");
          if (o->qty <= 0) fail("non-positive visible quantity");
          if (o->hidden < 0) fail("negative hidden quantity");
          if (o->display == 0 && o->hidden != 0) fail("hidden quantity on a non-iceberg");
          if (o->display > 0 && o->qty > o->display) fail("iceberg shows more than its peak");
          if (index_.find(o->id) != o) fail("order missing from index");
          if (stop_index_.contains(o->id)) fail("id both resting and a stop");
          total += o->qty;
          ++count;
        }
        if (prev != l->tail) fail("tail pointer wrong");
        if (total != l->total) fail("level total out of sync");
        if (count != l->count) fail("level count out of sync");
        seen += count;
        return true;
      });
      if (nlevels != levels(side).size()) fail("level count disagrees with iteration");
    }
    if (seen != index_.size()) fail("index holds orders not in any level");
    if (seen != order_pool_.live()) fail("leaked order slots");
    if (level_count(Side::Buy) + level_count(Side::Sell) != level_pool_.live()) {
      fail("leaked level slots");
    }
    if (buy_stops_.size() + sell_stops_.size() != stop_index_.size()) {
      fail("stop index out of sync");
    }
    if (!pending_.empty()) fail("triggered stops left unexecuted");
    auto bid = best_bid();
    auto ask = best_ask();
    if (bid && ask && *bid >= *ask) fail("book is crossed");
  }

 private:
  // Stops wait in maps keyed so that begin() is the next to trigger:
  // buy stops by stop price ascending, sell stops by stop price descending
  // (stored negated), ties broken by arrival.
  struct StopKey {
    Price key;
    std::uint64_t seq;
    auto operator<=>(const StopKey&) const = default;
  };

  static constexpr Price kMaxPrice = INT64_MAX;
  static constexpr Price kMinPrice = INT64_MIN;

  [[noreturn]] static void fail(const char* what) {
    throw std::logic_error(std::string("order book invariant violated: ") + what);
  }

  static OrderView view(const Order* o) {
    return OrderView{o->id, o->side, o->level->price, o->qty + o->hidden, o->qty};
  }

  Levels& levels(Side s) noexcept { return s == Side::Buy ? bids_ : asks_; }
  const Levels& levels(Side s) const noexcept { return s == Side::Buy ? bids_ : asks_; }

  std::optional<Price> best(Side s) const {
    if (const Level* l = levels(s).best()) return l->price;
    return std::nullopt;
  }

  bool would_cross(Side side, Price price) const {
    const Level* l = levels(opposite(side)).best();
    return l != nullptr && crosses(side, price, l->price);
  }

  // Validates a new order. The checks run in a fixed order so the reason
  // reported for a request with several problems is predictable.
  std::optional<RejectReason> check(const NewOrder& r) const {
    if (r.qty <= 0 || r.display < 0) return RejectReason::InvalidQty;
    if (has_limit_price(r.type) && (r.price <= 0 || !levels(r.side).valid(r.price))) {
      return RejectReason::InvalidPrice;
    }
    if (is_stop(r.type) && r.stop_price <= 0) return RejectReason::InvalidPrice;
    const bool can_rest = has_limit_price(r.type) && r.tif == TimeInForce::GTC;
    if ((r.display > 0 && !can_rest) ||
        (r.post_only && (r.type != OrderType::Limit || r.tif != TimeInForce::GTC))) {
      return RejectReason::InvalidCombination;
    }
    if (index_.contains(r.id) || (!stop_index_.empty() && stop_index_.contains(r.id))) {
      return RejectReason::DuplicateId;
    }
    if (r.post_only && would_cross(r.side, r.price)) return RejectReason::WouldCross;
    return std::nullopt;
  }

  // Runs a validated limit or market order: match, then rest or cancel
  // whatever is left.
  void execute(const NewOrder& r) {
    const bool market = r.type == OrderType::Market;
    const Price limit = market ? (r.side == Side::Buy ? kMaxPrice : kMinPrice) : r.price;
    if (r.tif == TimeInForce::FOK && fillable(r, limit) < r.qty) {
      return listener_.on_cancel(r.id, r.qty, CancelReason::FillOrKill);
    }
    bool blocked = false;
    const Qty left = match(r, limit, blocked);
    if (left == 0) return;
    if (blocked) {
      listener_.on_cancel(r.id, left, CancelReason::SelfTrade);
    } else if (market || r.tif != TimeInForce::GTC) {
      listener_.on_cancel(r.id, left, CancelReason::Unfilled);
    } else {
      rest(r, left);
    }
  }

  static bool self_trade(const NewOrder& r, const Order* maker) noexcept {
    return r.stp != StpMode::None && r.owner != 0 && maker->owner == r.owner;
  }

  // How much of r could fill right now, computed without changing anything
  // and following exactly the path match() would take. Stops counting once
  // it reaches r.qty.
  Qty fillable(const NewOrder& r, Price limit) const {
    Qty sum = 0;
    levels(opposite(r.side)).for_each([&](const Level* lvl) {
      if (!crosses(r.side, limit, lvl->price)) return false;
      Qty visible_ahead = 0, everything = 0;
      for (const Order* o = lvl->head; o != nullptr; o = o->next) {
        if (self_trade(r, o)) {
          if (r.stp == StpMode::CancelResting) continue;
          // Matching stops at this order. Icebergs ahead of it refill
          // behind it, so only their visible parts are reachable.
          sum += visible_ahead;
          return false;
        }
        visible_ahead += o->qty;
        everything += o->qty + o->hidden;
      }
      sum += everything;
      return sum < r.qty;
    });
    return sum;
  }

  // Trades an incoming order against the opposite side for as long as it
  // crosses. Returns the quantity left unfilled; `blocked` is set if
  // self-trade prevention ended matching early.
  Qty match(const NewOrder& r, Price limit, bool& blocked) {
    const Side maker_side = opposite(r.side);
    Levels& opp = levels(maker_side);
    Qty qty = r.qty;
    while (qty > 0) {
      Level* lvl = opp.best();
      if (lvl == nullptr || !crosses(r.side, limit, lvl->price)) break;
      bool touched = false;
      while (qty > 0 && lvl->head != nullptr) {
        Order* maker = lvl->head;
        if (self_trade(r, maker)) {
          if (r.stp != StpMode::CancelIncoming) {
            drop_maker(maker, CancelReason::SelfTrade);
            touched = true;
          }
          if (r.stp != StpMode::CancelResting) {
            blocked = true;
            break;
          }
          continue;
        }
        touched = true;
        const Qty fill = std::min(qty, maker->qty);
        maker->qty -= fill;
        lvl->total -= fill;
        qty -= fill;
        record_trade(lvl->price);
        listener_.on_trade(Trade{maker->id, r.id, r.side, lvl->price, fill});
        if (maker->qty > 0) {
          listener_.on_order_updated(maker->id, maker->qty);
        } else if (maker->hidden > 0) {
          // Iceberg refill: a fresh peak joins the back of the queue.
          maker->qty = std::min(maker->display, maker->hidden);
          maker->hidden -= maker->qty;
          lvl->total += maker->qty;
          listener_.on_order_removed(maker->id);
          if (maker != lvl->tail) {
            unlink(maker);
            append(lvl, maker);
          }
          listener_.on_order_added(maker->id, maker_side, lvl->price, maker->qty);
        } else {
          index_.erase(maker->id);
          unlink(maker);
          listener_.on_order_removed(maker->id);
          order_pool_.destroy(maker);
        }
      }
      if (touched) listener_.on_level(maker_side, lvl->price, lvl->total, lvl->count);
      if (lvl->head == nullptr) {
        opp.erase(lvl);
        level_pool_.destroy(lvl);
      }
      if (blocked) break;
    }
    return qty;
  }

  // Cancels a resting order from inside the matching loop. The caller
  // deals with the level if this empties it.
  void drop_maker(Order* o, CancelReason why) {
    index_.erase(o->id);
    o->level->total -= o->qty;
    unlink(o);
    listener_.on_cancel(o->id, o->qty + o->hidden, why);
    listener_.on_order_removed(o->id);
    order_pool_.destroy(o);
  }

  void record_trade(Price px) noexcept {
    last_ = px;
    if (!traded_) {
      lo_ = hi_ = px;
      traded_ = true;
    } else {
      lo_ = std::min(lo_, px);
      hi_ = std::max(hi_, px);
    }
  }

  void rest(const NewOrder& r, Qty qty) {
    Level* lvl = levels(r.side).find_or_insert(
        r.price, [&] { return level_pool_.create(Level{r.price, 0, 0, nullptr, nullptr}); });
    const Qty visible = r.display > 0 ? std::min(r.display, qty) : qty;
    Order* o = order_pool_.create(Order{r.id, visible, qty - visible, r.display, r.owner, r.side,
                                        r.stp, r.post_only, nullptr, nullptr, nullptr});
    append(lvl, o);
    lvl->total += visible;
    index_.insert(r.id, o);
    listener_.on_order_added(r.id, r.side, r.price, visible);
    listener_.on_level(r.side, r.price, lvl->total, lvl->count);
  }

  static void append(Level* lvl, Order* o) noexcept {
    o->level = lvl;
    o->prev = lvl->tail;
    o->next = nullptr;
    if (lvl->tail != nullptr) {
      lvl->tail->next = o;
    } else {
      lvl->head = o;
    }
    lvl->tail = o;
    ++lvl->count;
  }

  // Detaches an order from its level's queue. Does not touch the level's
  // total, which callers adjust themselves, or free anything.
  static void unlink(Order* o) noexcept {
    Level* lvl = o->level;
    if (o->prev != nullptr) o->prev->next = o->next; else lvl->head = o->next;
    if (o->next != nullptr) o->next->prev = o->prev; else lvl->tail = o->prev;
    --lvl->count;
  }

  // Removes a resting order (already erased from the index) from the book,
  // dropping its level if that leaves it empty.
  void remove(Order* o) {
    Level* lvl = o->level;
    const Side side = o->side;
    lvl->total -= o->qty;
    unlink(o);
    listener_.on_order_removed(o->id);
    listener_.on_level(side, lvl->price, lvl->total, lvl->count);
    if (lvl->head == nullptr) {
      levels(side).erase(lvl);
      level_pool_.destroy(lvl);
    }
    order_pool_.destroy(o);
  }

  // ---- stops ------------------------------------------------------------

  bool stop_hit(Side side, Price stop) const noexcept {
    return last_ && (side == Side::Buy ? *last_ >= stop : *last_ <= stop);
  }

  void park(const NewOrder& r) {
    const StopKey key{r.side == Side::Buy ? r.stop_price : -r.stop_price, stop_seq_++};
    (r.side == Side::Buy ? buy_stops_ : sell_stops_).emplace(key, r);
    stop_index_.emplace(r.id, std::pair{r.side, key});
  }

  // Moves stops triggered by the trades since the last call to the back of
  // the pending queue.
  void collect_triggered() {
    if (!traded_) return;
    traded_ = false;
    if (stop_index_.empty()) return;
    while (!buy_stops_.empty() && buy_stops_.begin()->first.key <= hi_) {
      pending_.push_back(buy_stops_.begin()->second);
      stop_index_.erase(buy_stops_.begin()->second.id);
      buy_stops_.erase(buy_stops_.begin());
    }
    while (!sell_stops_.empty() && -sell_stops_.begin()->first.key >= lo_) {
      pending_.push_back(sell_stops_.begin()->second);
      stop_index_.erase(sell_stops_.begin()->second.id);
      sell_stops_.erase(sell_stops_.begin());
    }
  }

  // Executes triggered stops until no more trigger. Iterative, so a long
  // cascade cannot overflow the stack. pending_ is used as a FIFO queue
  // and cleared once drained, so it keeps its capacity.
  void run_triggered_stops() {
    collect_triggered();
    if (pending_.empty()) return;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      NewOrder r = pending_[i];  // copy: pending_ may grow below
      listener_.on_trigger(r.id);
      r.type = r.type == OrderType::Stop ? OrderType::Market : OrderType::Limit;
      execute(r);
      collect_triggered();
    }
    pending_.clear();
  }

  Listener& listener_;
  Levels bids_;
  Levels asks_;
  IdMap<Order> index_;
  ObjectPool<Order> order_pool_;
  ObjectPool<Level> level_pool_{1024};

  std::map<StopKey, NewOrder> buy_stops_, sell_stops_;
  std::unordered_map<OrderId, std::pair<Side, StopKey>> stop_index_;
  std::uint64_t stop_seq_ = 0;
  std::vector<NewOrder> pending_;

  std::optional<Price> last_;  // price of the most recent trade
  bool traded_ = false;        // any trades since the last trigger check
  Price lo_ = 0, hi_ = 0;      // their price range
};

}  // namespace lobsim

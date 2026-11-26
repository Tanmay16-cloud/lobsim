// Trading agents for the simulator.
//
// Each agent is a small, standard model from the market microstructure
// literature, kept simple enough that its behaviour can be read off the
// code. Prices and sizes are in ticks and lots.
#pragma once

#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>

#include "lobsim/sim/simulator.hpp"

namespace lobsim::sim {

namespace detail {

// Keeps an agent's open order ids and forgets those no longer open.
class OpenOrders {
 public:
  void add(OrderId id) { ids_.push_back(id); }
  void prune(const Context& ctx) {
    std::erase_if(ids_, [&](OrderId id) { return !ctx.is_open(id); });
  }
  bool empty() const noexcept { return ids_.empty(); }
  std::size_t size() const noexcept { return ids_.size(); }
  OrderId oldest() const { return ids_.front(); }
  void pop_oldest() { ids_.pop_front(); }
  OrderId take(std::size_t i) {
    const OrderId id = ids_[i];
    ids_.erase(ids_.begin() + static_cast<std::ptrdiff_t>(i));
    return id;
  }

 private:
  std::deque<OrderId> ids_;
};

inline Price round_price(double p) { return std::max<Price>(1, static_cast<Price>(std::llround(p))); }

// Exponential moving average in event time.
class Ema {
 public:
  explicit Ema(double alpha) : alpha_(alpha) {}
  double update(double x) {
    v_ = v_ ? *v_ + alpha_ * (x - *v_) : x;
    return *v_;
  }
  std::optional<double> value() const { return v_; }

 private:
  double alpha_;
  std::optional<double> v_;
};

}  // namespace detail

// Zero-intelligence liquidity trader, after Farmer, Patelli and Zovko (2005)
// and the Gode-Sunder idea that a market's structure alone produces much of
// its behaviour. On each wake it either cancels one of its orders, sends a
// small market order, or places a limit order at a uniformly random
// distance behind the opposite best quote, never crossing it.
struct ZeroIntelligenceParams {
  double rate = 2.0;            // wakes per second
  double p_market = 0.10;       // chance a wake sends a market order
  double p_cancel = 0.30;       // chance a wake cancels a random own order
  Price range = 20;             // limit prices up to this many ticks behind
  Qty min_qty = 1, max_qty = 5;
  std::size_t max_open = 10;    // older orders are cancelled beyond this
  Time latency = 5 * kMillisecond;
};

class ZeroIntelligence final : public Agent {
 public:
  explicit ZeroIntelligence(ZeroIntelligenceParams p = {})
      : Agent("zero-intelligence", p.latency), p_(p) {}
  double rate() const override { return p_.rate; }

  void on_wake(Context& ctx) override {
    Rng& rng = ctx.rng();
    open_.prune(ctx);
    const double u = rng.uniform();
    if (u < p_.p_cancel) {
      if (!open_.empty()) {
        ctx.cancel(open_.take(static_cast<std::size_t>(rng.uniform_int(0, static_cast<std::int64_t>(open_.size()) - 1))));
      }
      return;
    }
    const Side side = rng.bernoulli(0.5) ? Side::Buy : Side::Sell;
    const Qty qty = rng.uniform_int(p_.min_qty, p_.max_qty);
    if (u < p_.p_cancel + p_.p_market) {
      ctx.send({.side = side, .qty = qty, .type = OrderType::Market, .tif = TimeInForce::IOC});
      return;
    }
    // Anchor on the opposite best quote, or the reference price if that
    // side is empty, and step back a random number of ticks.
    const double ref = ctx.reference_price();
    const auto opp = side == Side::Buy ? ctx.best_ask() : ctx.best_bid();
    const double anchor = opp ? static_cast<double>(*opp) : ref;
    const auto offset = static_cast<double>(rng.uniform_int(1, p_.range));
    const double px = side == Side::Buy ? anchor - offset : anchor + offset;
    open_.add(ctx.send({.side = side, .qty = qty, .price = detail::round_price(px)}));
    while (open_.size() > p_.max_open) {
      ctx.cancel(open_.oldest());
      open_.pop_oldest();
    }
  }

 private:
  ZeroIntelligenceParams p_;
  detail::OpenOrders open_;
};

// Noise trader: market orders of random side with heavy-tailed (Pareto)
// sizes. Liquidity demand with no information.
struct NoiseTraderParams {
  double rate = 0.5;
  double size_min = 1, size_alpha = 1.5;  // Pareto size distribution
  Qty max_qty = 100;
  Time latency = 20 * kMillisecond;
};

class NoiseTrader final : public Agent {
 public:
  explicit NoiseTrader(NoiseTraderParams p = {}) : Agent("noise", p.latency), p_(p) {}
  double rate() const override { return p_.rate; }

  void on_wake(Context& ctx) override {
    Rng& rng = ctx.rng();
    const Side side = rng.bernoulli(0.5) ? Side::Buy : Side::Sell;
    const auto qty = std::min<Qty>(p_.max_qty, static_cast<Qty>(rng.pareto(p_.size_min, p_.size_alpha)));
    ctx.send({.side = side, .qty = std::max<Qty>(1, qty), .type = OrderType::Market, .tif = TimeInForce::IOC});
  }

 private:
  NoiseTraderParams p_;
};

// Inventory-aware market maker after Avellaneda and Stoikov (2008).
//
// With risk aversion gamma, price volatility sigma (ticks per sqrt second)
// and a horizon of T seconds, the maker quotes around a reservation price
// shifted against its inventory q,
//     r = s - q * gamma * sigma^2 * T,
// with a total spread of
//     delta = gamma * sigma^2 * T + (2 / gamma) * ln(1 + gamma / k),
// where k is how fast the arrival rate of market orders decays with
// distance from the mid. The horizon is held fixed (a rolling window)
// rather than counting down to a market close. A maker rebate (negative
// maker fee) is income on every fill, so the maker narrows its quotes by
// that much; a maker fee widens them.
struct MarketMakerParams {
  double rate = 10.0;
  double gamma = 0.05;
  double sigma = 0.5;
  double horizon_s = 10.0;
  double k = 0.3;
  double min_half_spread = 1.0;
  Qty quote_qty = 5;
  Qty max_inventory = 100;  // stops quoting the side that would add to it
  Time latency = 1 * kMillisecond;
};

class MarketMaker final : public Agent {
 public:
  explicit MarketMaker(MarketMakerParams p = {}) : Agent("market-maker", p.latency), p_(p) {}
  double rate() const override { return p_.rate; }

  void on_wake(Context& ctx) override {
    const double s = ctx.reference_price();
    const auto q = static_cast<double>(ctx.account().position);
    const double var_t = p_.gamma * p_.sigma * p_.sigma * p_.horizon_s;
    const double r = s - q * var_t;
    const double half =
        std::max(0.5, std::max(p_.min_half_spread, 0.5 * (var_t + (2.0 / p_.gamma) * std::log1p(p_.gamma / p_.k))) +
                          ctx.maker_fee());
    const Price bid = detail::round_price(std::floor(r - half));
    const Price ask = std::max(bid + 1, detail::round_price(std::ceil(r + half)));
    quote(ctx, bid_, Side::Buy, bid, ctx.account().position < p_.max_inventory);
    quote(ctx, ask_, Side::Sell, ask, ctx.account().position > -p_.max_inventory);
  }

 private:
  void quote(Context& ctx, std::optional<OrderId>& slot, Side side, Price px, bool allowed) {
    if (slot && !ctx.is_open(*slot)) slot.reset();
    if (!allowed) {
      if (slot) ctx.cancel(*slot);
      slot.reset();
      return;
    }
    if (slot) {
      // Re-price only when the quote moved, to keep queue priority.
      const auto o = ctx.order(*slot);
      if (o && o->price == px && o->qty == p_.quote_qty) return;
      if (o) {
        ctx.modify(*slot, px, p_.quote_qty);
        return;
      }
      return;  // still in flight; look again next wake
    }
    slot = ctx.send({.side = side, .qty = p_.quote_qty, .price = px, .post_only = true});
  }

  MarketMakerParams p_;
  std::optional<OrderId> bid_, ask_;
};

// Trend follower: buys when a fast moving average of the price is above a
// slow one by more than a threshold, sells when below, within a position
// limit. Its trades push the price further in the direction it moved.
struct MomentumParams {
  double rate = 1.0;
  double fast_alpha = 0.3, slow_alpha = 0.03;  // EMA weights per wake
  double threshold = 2.0;                       // ticks
  Qty qty = 5;
  Qty max_position = 50;
  Time latency = 10 * kMillisecond;
};

class Momentum final : public Agent {
 public:
  explicit Momentum(MomentumParams p = {})
      : Agent("momentum", p.latency), p_(p), fast_(p.fast_alpha), slow_(p.slow_alpha) {}
  double rate() const override { return p_.rate; }

  void on_wake(Context& ctx) override {
    const double px = ctx.reference_price();
    const double f = fast_.update(px), s = slow_.update(px);
    const Qty pos = ctx.account().position;
    if (f - s > p_.threshold && pos < p_.max_position) {
      ctx.send({.side = Side::Buy, .qty = p_.qty, .type = OrderType::Market, .tif = TimeInForce::IOC});
    } else if (s - f > p_.threshold && pos > -p_.max_position) {
      ctx.send({.side = Side::Sell, .qty = p_.qty, .type = OrderType::Market, .tif = TimeInForce::IOC});
    }
  }

 private:
  MomentumParams p_;
  detail::Ema fast_, slow_;
};

// Value trader (contrarian) with a latent demand curve. It remembers where
// the price has been (a slow, time-weighted average) and holds a position
// against any move away from it beyond its own threshold:
//     target = -sign(d) * lots_per_tick * max(0, |d| - threshold),
// where d is the price's distance from that average. Each agent draws its
// threshold uniformly from [0, max_threshold], so the population as a
// whole supplies liquidity that grows with the square of the move: the
// "latent order book" of Toth et al. (2011), whose V shape is what makes
// price impact grow with the square root of size. When the price comes
// back, the target shrinks and the agent unwinds.
struct MeanReversionParams {
  double rate = 1.0;
  double memory_s = 1800;     // time constant of the reference average
  double max_threshold = 100;  // ticks
  double lots_per_tick = 2;
  Qty max_order = 10;
  Qty min_order = 3;  // ignore smaller gaps to the target, so noise does not cause churn
  Qty max_position = 1000;
  Time latency = 10 * kMillisecond;
};

class MeanReversion final : public Agent {
 public:
  explicit MeanReversion(MeanReversionParams p = {}) : Agent("mean-reversion", p.latency), p_(p) {}
  double rate() const override { return p_.rate; }

  void on_wake(Context& ctx) override {
    if (!threshold_) threshold_ = ctx.rng().uniform() * p_.max_threshold;
    const double px = ctx.reference_price();
    if (!avg_) {
      avg_ = px;
    } else {
      const double w = 1.0 - std::exp(-to_seconds(ctx.now() - last_) / p_.memory_s);
      *avg_ += w * (px - *avg_);
    }
    last_ = ctx.now();
    const double d = px - *avg_;
    const double excess = std::max(0.0, std::abs(d) - *threshold_);
    const auto size = std::min<Qty>(p_.max_position, static_cast<Qty>(p_.lots_per_tick * excess));
    const Qty target = d > 0 ? -size : size;
    const Qty diff = target - ctx.account().position;
    if (std::abs(diff) < p_.min_order) return;
    if (diff > 0) {
      if (auto a = ctx.best_ask()) {
        ctx.send({.side = Side::Buy, .qty = std::min(diff, p_.max_order), .tif = TimeInForce::IOC, .price = *a});
      }
    } else if (diff < 0) {
      if (auto b = ctx.best_bid()) {
        ctx.send({.side = Side::Sell, .qty = std::min(-diff, p_.max_order), .tif = TimeInForce::IOC, .price = *b});
      }
    }
  }

  std::optional<double> threshold() const { return threshold_; }

 private:
  MeanReversionParams p_;
  std::optional<double> threshold_, avg_;
  Time last_ = 0;
};

// Informed trader in the spirit of Kyle (1985): it alone sees the
// fundamental value, and it trades towards it in small IOC orders, buying
// whenever the ask is below the value by more than a margin and selling
// whenever the bid is above it. Splitting its demand into small pieces
// hides it among the noise, and its trading is what moves the price to the
// fundamental: the mechanism behind price discovery. A taker fee raises the
// edge it needs before trading.
struct InformedParams {
  double rate = 4.0;
  double margin = 2.0;  // ticks of edge required
  Qty qty = 5;
  Qty max_position = 2000;
  Time latency = 5 * kMillisecond;
};

class Informed final : public Agent {
 public:
  explicit Informed(InformedParams p = {}) : Agent("informed", p.latency), p_(p) {}
  double rate() const override { return p_.rate; }

  void on_wake(Context& ctx) override {
    const double v = ctx.fundamental();
    const double edge = p_.margin + ctx.taker_fee();
    const Qty pos = ctx.account().position;
    if (auto a = ctx.best_ask(); a && static_cast<double>(*a) + edge < v && pos < p_.max_position) {
      ctx.send({.side = Side::Buy, .qty = p_.qty, .tif = TimeInForce::IOC,
                .price = detail::round_price(std::floor(v - edge))});
    } else if (auto b = ctx.best_bid(); b && static_cast<double>(*b) - edge > v && pos > -p_.max_position) {
      ctx.send({.side = Side::Sell, .qty = p_.qty, .tif = TimeInForce::IOC,
                .price = detail::round_price(std::ceil(v + edge))});
    }
  }

 private:
  InformedParams p_;
};

// Executes one metaorder: `total` lots on one side, in child market orders
// of `child_qty` spread evenly from `start` over `duration` (TWAP). Used to
// measure price impact as a function of metaorder size.
struct MetaorderParams {
  Side side = Side::Buy;
  Qty total = 100;
  Qty child_qty = 2;
  Time start = 60 * kSecond;
  Time duration = 60 * kSecond;
  Time latency = 5 * kMillisecond;
};

class MetaorderTrader final : public Agent {
 public:
  explicit MetaorderTrader(MetaorderParams p) : Agent("metaorder", p.latency), p_(p) {
    const Qty children = std::max<Qty>(1, (p.total + p.child_qty - 1) / p.child_qty);
    interval_ = std::max<Time>(1, p.duration / children);
  }
  double rate() const override { return 1.0; }
  double next_wake_s(Rng&) override {
    if (sent_ >= p_.total) return 1e9;  // done: sleep past any run's end
    return to_seconds(started_ ? interval_ : p_.start);
  }

  void on_wake(Context& ctx) override {
    started_ = true;
    if (!start_mid_) start_mid_ = ctx.reference_price();
    if (sent_ >= p_.total) return;
    const Qty q = std::min(p_.child_qty, p_.total - sent_);
    sent_ += q;
    ctx.send({.side = p_.side, .qty = q, .type = OrderType::Market, .tif = TimeInForce::IOC});
  }

  std::optional<double> start_mid() const { return start_mid_; }

 private:
  MetaorderParams p_;
  Time interval_;
  bool started_ = false;
  Qty sent_ = 0;
  std::optional<double> start_mid_;
};

}  // namespace lobsim::sim

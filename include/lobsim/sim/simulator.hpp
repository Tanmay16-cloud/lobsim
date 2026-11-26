// A deterministic discrete-event market simulator built on the order book.
//
// Simulated time is an integer count of nanoseconds. Everything that happens
// is an event in one queue ordered by (time, sequence number):
//
//   Wake(agent)     the agent looks at the market and decides what to do
//   Arrive(request) an order, cancel or modify reaches the exchange
//   Sample          the recorder snapshots the top of the book
//
// An agent decides using the book as it is when it wakes, but its requests
// reach the exchange only `latency` later, by which time the book may have
// moved. Fills are booked to agents the moment they happen.
//
// Determinism: the same configuration and seed give the same run. Each
// agent draws from its own random stream (seed, agent index), and the
// fundamental value moves on a fixed time grid with a stream of its own, so
// its path does not depend on which agents are present. That keeps
// comparisons between market designs fair: two runs with the same seed see
// the same news.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include "lobsim/engine.hpp"
#include "lobsim/journal.hpp"
#include "lobsim/order_book.hpp"
#include "lobsim/protocol.hpp"
#include "lobsim/sim/rng.hpp"

namespace lobsim::sim {

using Time = std::int64_t;  // nanoseconds
constexpr Time kMicrosecond = 1'000;
constexpr Time kMillisecond = 1'000'000;
constexpr Time kSecond = 1'000'000'000;

inline double to_seconds(Time t) { return static_cast<double>(t) / static_cast<double>(kSecond); }
inline Time from_seconds(double s) { return static_cast<Time>(std::llround(s * static_cast<double>(kSecond))); }

struct SimConfig {
  std::uint64_t seed = 1;
  Time duration = 3600 * kSecond;
  Price initial_price = 10'000;  // in ticks of 1
  // Prices must be multiples of this many ticks. Agents' limit prices are
  // rounded to the grid (buys down, sells up), the way a coarser tick size
  // constrains real order placement.
  Price tick = 1;

  // Fundamental value: a random walk on a fixed time grid, with jumps.
  // News arrives in two regimes that switch at random: calm, and stressed
  // with `stress_factor` times the volatility and jump rate. Regimes are
  // what make volatility cluster in this model; set stress_factor to 1 for
  // a single regime.
  double fundamental_vol = 0.5;     // ticks per sqrt(second), calm regime
  double jump_rate = 1.0 / 600.0;   // jumps per second, calm regime
  double jump_size = 20.0;          // jump standard deviation, ticks
  double stress_factor = 4.0;
  double calm_duration_s = 1200;    // mean time in each regime
  double stress_duration_s = 300;
  Time fundamental_step = 100 * kMillisecond;

  // Fees, in ticks per unit traded. A negative maker fee is a rebate.
  double maker_fee = 0.0;
  double taker_fee = 0.0;

  // Circuit breaker: if a trade prints more than `breaker_band` (as a
  // fraction) away from the reference price, trading halts for
  // `breaker_halt`; arriving orders are rejected meanwhile. The reference
  // resets to the last trade price every `breaker_window`. A band of 0
  // disables it.
  double breaker_band = 0.0;
  Time breaker_window = 300 * kSecond;
  Time breaker_halt = 60 * kSecond;

  Time sample_interval = 1 * kSecond;  // top-of-book snapshots
  std::string journal_path;            // journal every arriving request if set
};

// The simulator's record of one agent's trading. Cash and fees are tracked
// in ticks (cash exactly, as an integer); fees are kept apart so their
// effect is visible.
struct Account {
  Qty position = 0;
  std::int64_t cash = 0;  // ticks: minus what was paid, plus what was received
  double fees = 0;        // ticks paid (negative: rebates received)
  Qty volume = 0;
  std::uint64_t orders = 0;
  std::uint64_t fills = 0;
  std::uint64_t rejects = 0;

  double pnl(double mark) const {
    return static_cast<double>(cash) + static_cast<double>(position) * mark - fees;
  }
};

struct Fill {
  OrderId order;
  Side side;    // the agent's side
  Price price;
  Qty qty;
  bool maker;   // the agent's order was resting
};

struct TradeRecord {
  Time t;
  Price price;
  Qty qty;
  Side aggressor;  // the taker's side
  std::uint32_t maker_agent, taker_agent;
};

struct QuoteRecord {
  Time t;
  std::optional<Price> bid, ask;
  Qty bid_qty = 0, ask_qty = 0;
  double fundamental = 0;
  bool halted = false;
  bool stressed = false;  // news regime
};

class Context;

// An autonomous trader. Agents act only when woken, through the Context.
class Agent {
 public:
  explicit Agent(std::string kind, Time latency) : kind_(std::move(kind)), latency_(latency) {}
  virtual ~Agent() = default;

  // Look at the market and send, cancel or modify orders.
  virtual void on_wake(Context& ctx) = 0;
  // One of this agent's orders traded. Called synchronously; agents only
  // update their own state here, and act at their next wake.
  virtual void on_fill(const Fill&) {}
  // Seconds until the next wake. Default: Poisson wakes at the agent's rate.
  virtual double next_wake_s(Rng& rng) { return rng.exponential(1.0 / rate()); }
  virtual double rate() const = 0;  // wakes per second

  const std::string& kind() const noexcept { return kind_; }
  Time latency() const noexcept { return latency_; }

 private:
  std::string kind_;
  Time latency_;
};

class Simulator;

// What an agent sees and can do while awake.
class Context {
 public:
  Context(Simulator& sim, std::uint32_t agent) : sim_(sim), agent_(agent) {}

  Time now() const;
  std::optional<Price> best_bid() const;
  std::optional<Price> best_ask() const;
  std::optional<Price> last_trade() const;
  // Mid price if both sides exist, else the last trade, else the initial price.
  double reference_price() const;
  std::vector<LevelView> depth(Side side, std::size_t n) const;
  // The true value. Only informed agents are meant to look.
  double fundamental() const;
  Price tick() const;
  // Exchange fees per lot, in ticks (negative: a rebate).
  double maker_fee() const;
  double taker_fee() const;
  const Account& account() const;
  Rng& rng();

  // Requests reach the exchange after the agent's latency. Order ids and
  // owner fields are filled in by the simulator; the returned id lets the
  // agent cancel or modify the order later.
  OrderId send(NewOrder order);
  void cancel(OrderId id);
  void modify(OrderId id, Price price, Qty qty);

  // True while the order is on its way or resting on the book.
  bool is_open(OrderId id) const;
  std::optional<OrderView> order(OrderId id) const;

 private:
  Simulator& sim_;
  std::uint32_t agent_;
};

class Simulator {
 public:
  explicit Simulator(const SimConfig& cfg)
      : cfg_(cfg), listener_(*this), book_(listener_), fund_rng_(cfg.seed, ~0ull),
        fundamental_(static_cast<double>(cfg.initial_price)) {
    if (cfg.tick < 1) throw std::invalid_argument("tick must be at least 1");
    book_.reserve(1 << 16);
    if (!cfg.journal_path.empty()) journal_ = std::make_unique<JournalWriter>(cfg.journal_path);
  }

  Simulator(const Simulator&) = delete;
  Simulator& operator=(const Simulator&) = delete;

  // Adds an agent and returns its index. Agents must all be added before run().
  std::uint32_t add(std::unique_ptr<Agent> agent) {
    const auto idx = static_cast<std::uint32_t>(agents_.size());
    agents_.push_back(std::move(agent));
    accounts_.emplace_back();
    rngs_.emplace_back(cfg_.seed, idx + 1);
    next_local_id_.push_back(0);
    return idx;
  }

  void run() {
    for (std::uint32_t i = 0; i < agents_.size(); ++i) schedule_wake(i);
    push({0, 0, Event::Sample, 0, {}});
    while (!events_.empty()) {
      const Event ev = events_.top();
      if (ev.t > cfg_.duration) break;
      events_.pop();
      now_ = ev.t;
      advance_fundamental(now_);
      ++events_processed_;
      switch (ev.kind) {
        case Event::Wake: {
          Context ctx(*this, ev.agent);
          agents_[ev.agent]->on_wake(ctx);
          schedule_wake(ev.agent);
          break;
        }
        case Event::Arrive:
          arrive(ev.agent, ev.req);
          break;
        case Event::Sample:
          sample();
          push({now_ + cfg_.sample_interval, 0, Event::Sample, 0, {}});
          break;
      }
    }
    now_ = cfg_.duration;
    if (journal_) journal_->flush();
    book_.check_invariants();
  }

  // ---- results ----------------------------------------------------------

  const SimConfig& config() const noexcept { return cfg_; }
  const std::vector<TradeRecord>& trades() const noexcept { return trades_; }
  const std::vector<QuoteRecord>& quotes() const noexcept { return quotes_; }
  const std::vector<Account>& accounts() const noexcept { return accounts_; }
  const Agent& agent(std::size_t i) const { return *agents_[i]; }
  std::size_t agent_count() const noexcept { return agents_.size(); }
  std::uint64_t events_processed() const noexcept { return events_processed_; }
  std::uint64_t requests() const noexcept { return requests_; }
  std::uint64_t halts() const noexcept { return halts_; }
  Time halted_time() const noexcept { return halted_time_; }
  std::optional<Price> best_bid() const { return book_.best_bid(); }
  std::optional<Price> best_ask() const { return book_.best_ask(); }
  std::optional<Price> last_trade() const { return book_.last_trade_price(); }
  double fundamental() const noexcept { return fundamental_; }

  // Mark price for valuing positions: the last trade, or the initial price.
  double mark() const {
    if (auto p = book_.last_trade_price()) return static_cast<double>(*p);
    return static_cast<double>(cfg_.initial_price);
  }

  static std::uint32_t agent_of(OrderId id) noexcept {
    return static_cast<std::uint32_t>((id >> 40) - 1);
  }

 private:
  friend class Context;

  struct Event {
    Time t;
    std::uint64_t seq;
    enum Kind : std::uint8_t { Wake, Arrive, Sample } kind;
    std::uint32_t agent;
    wire::Request req;
  };
  struct Later {
    bool operator()(const Event& a, const Event& b) const noexcept {
      return a.t != b.t ? a.t > b.t : a.seq > b.seq;
    }
  };

  // Receives book callbacks: books fills to accounts and notifies agents.
  struct SimListener_ : NullListener {
    explicit SimListener_(Simulator& s) : sim(s) {}
    Simulator& sim;
    void on_trade(const Trade& t) { sim.on_trade(t); }
    void on_reject(OrderId id, RejectReason) { ++sim.accounts_[agent_of(id)].rejects; }
  };

  void push(Event ev) {
    ev.seq = ++seq_;
    events_.push(std::move(ev));
  }

  void schedule_wake(std::uint32_t agent) {
    const double dt = agents_[agent]->next_wake_s(rngs_[agent]);
    push({now_ + std::max<Time>(1, from_seconds(dt)), 0, Event::Wake, agent, {}});
  }

  // Moves the fundamental forward over every grid step up to t.
  void advance_fundamental(Time t) {
    const double step_s = to_seconds(cfg_.fundamental_step);
    while (fund_time_ + cfg_.fundamental_step <= t) {
      fund_time_ += cfg_.fundamental_step;
      if (fund_rng_.bernoulli(step_s / (stressed_ ? cfg_.stress_duration_s : cfg_.calm_duration_s))) {
        stressed_ = !stressed_;
      }
      const double f = stressed_ ? cfg_.stress_factor : 1.0;
      fundamental_ += f * cfg_.fundamental_vol * std::sqrt(step_s) * fund_rng_.normal();
      if (fund_rng_.bernoulli(f * cfg_.jump_rate * step_s)) fundamental_ += cfg_.jump_size * fund_rng_.normal();
      fundamental_ = std::max(fundamental_, static_cast<double>(cfg_.tick));
    }
  }

  void send(std::uint32_t agent, const wire::Request& req) {
    in_flight_.insert(req.order.id);
    push({now_ + agents_[agent]->latency(), 0, Event::Arrive, agent, req});
  }

  void arrive(std::uint32_t agent, const wire::Request& req) {
    in_flight_.erase(req.order.id);
    ++requests_;
    if (halted_until_ > now_ && req.kind != wire::Request::Kind::Cancel) {
      ++accounts_[agent].rejects;  // exchange halted: only cancels go through
      return;
    }
    if (journal_) journal_->append(req);
    apply(book_, req);
  }

  void on_trade(const Trade& t) {
    const std::uint32_t taker = agent_of(t.taker), maker = agent_of(t.maker);
    const Side maker_side = opposite(t.taker_side);
    book_fill(taker, t.taker, t.taker_side, t.price, t.qty, false);
    book_fill(maker, t.maker, maker_side, t.price, t.qty, true);
    trades_.push_back({now_, t.price, t.qty, t.taker_side, maker, taker});
    check_breaker(t.price);
  }

  void book_fill(std::uint32_t agent, OrderId id, Side side, Price px, Qty qty, bool maker) {
    Account& a = accounts_[agent];
    const std::int64_t notional = px * qty;
    if (side == Side::Buy) {
      a.position += qty;
      a.cash -= notional;
    } else {
      a.position -= qty;
      a.cash += notional;
    }
    a.fees += (maker ? cfg_.maker_fee : cfg_.taker_fee) * static_cast<double>(qty);
    a.volume += qty;
    ++a.fills;
    agents_[agent]->on_fill(Fill{id, side, px, qty, maker});
  }

  void check_breaker(Price px) {
    if (cfg_.breaker_band <= 0) return;
    if (!breaker_ref_ || now_ >= breaker_window_end_) {
      breaker_ref_ = static_cast<double>(px);
      breaker_window_end_ = now_ + cfg_.breaker_window;
    }
    if (halted_until_ <= now_ &&
        std::abs(static_cast<double>(px) - *breaker_ref_) > cfg_.breaker_band * *breaker_ref_) {
      halted_until_ = now_ + cfg_.breaker_halt;
      halted_time_ += cfg_.breaker_halt;
      ++halts_;
      breaker_ref_.reset();  // re-anchor at the first trade after the halt
    }
  }

  void sample() {
    QuoteRecord q;
    q.t = now_;
    if (auto b = book_.depth(Side::Buy, 1); !b.empty()) {
      q.bid = b[0].price;
      q.bid_qty = b[0].qty;
    }
    if (auto a = book_.depth(Side::Sell, 1); !a.empty()) {
      q.ask = a[0].price;
      q.ask_qty = a[0].qty;
    }
    q.fundamental = fundamental_;
    q.halted = halted_until_ > now_;
    q.stressed = stressed_;
    quotes_.push_back(q);
  }

  OrderId next_id(std::uint32_t agent) {
    return (static_cast<OrderId>(agent + 1) << 40) | ++next_local_id_[agent];
  }

  SimConfig cfg_;
  SimListener_ listener_;
  OrderBook<SimListener_> book_;
  std::vector<std::unique_ptr<Agent>> agents_;
  std::vector<Account> accounts_;
  std::vector<Rng> rngs_;
  std::vector<std::uint64_t> next_local_id_;
  std::priority_queue<Event, std::vector<Event>, Later> events_;
  std::uint64_t seq_ = 0;
  Time now_ = 0;
  std::unordered_set<OrderId> in_flight_;
  std::unique_ptr<JournalWriter> journal_;

  Rng fund_rng_;
  bool stressed_ = false;
  double fundamental_;
  Time fund_time_ = 0;

  std::optional<double> breaker_ref_;
  Time breaker_window_end_ = 0;
  Time halted_until_ = 0;
  Time halted_time_ = 0;
  std::uint64_t halts_ = 0;

  std::vector<TradeRecord> trades_;
  std::vector<QuoteRecord> quotes_;
  std::uint64_t events_processed_ = 0;
  std::uint64_t requests_ = 0;
};

// ---- Context --------------------------------------------------------------

inline Time Context::now() const { return sim_.now_; }
inline std::optional<Price> Context::best_bid() const { return sim_.book_.best_bid(); }
inline std::optional<Price> Context::best_ask() const { return sim_.book_.best_ask(); }
inline std::optional<Price> Context::last_trade() const { return sim_.book_.last_trade_price(); }
inline double Context::fundamental() const { return sim_.fundamental_; }
inline Price Context::tick() const { return sim_.cfg_.tick; }
inline double Context::maker_fee() const { return sim_.cfg_.maker_fee; }
inline double Context::taker_fee() const { return sim_.cfg_.taker_fee; }
inline const Account& Context::account() const { return sim_.accounts_[agent_]; }
inline Rng& Context::rng() { return sim_.rngs_[agent_]; }

inline double Context::reference_price() const {
  auto b = best_bid(), a = best_ask();
  if (b && a) return 0.5 * static_cast<double>(*b + *a);
  if (auto l = last_trade()) return static_cast<double>(*l);
  return static_cast<double>(sim_.cfg_.initial_price);
}

inline std::vector<LevelView> Context::depth(Side side, std::size_t n) const {
  return sim_.book_.depth(side, n);
}

inline OrderId Context::send(NewOrder o) {
  o.id = sim_.next_id(agent_);
  o.owner = agent_ + 1;
  if (o.stp == StpMode::None) o.stp = StpMode::CancelResting;
  // Round limit prices onto the tick grid: never more aggressive than asked.
  const Price tick = sim_.cfg_.tick;
  if (has_limit_price(o.type) && tick > 1) {
    if (o.side == Side::Buy) {
      o.price = o.price / tick * tick;
    } else {
      o.price = (o.price + tick - 1) / tick * tick;
    }
  }
  if (has_limit_price(o.type) && o.price < tick) o.price = tick;
  wire::Request r;
  r.kind = wire::Request::Kind::New;
  r.order = o;
  ++sim_.accounts_[agent_].orders;
  sim_.send(agent_, r);
  return o.id;
}

inline void Context::cancel(OrderId id) {
  wire::Request r;
  r.kind = wire::Request::Kind::Cancel;
  r.order.id = id;
  sim_.send(agent_, r);
}

inline void Context::modify(OrderId id, Price price, Qty qty) {
  const Price tick = sim_.cfg_.tick;
  wire::Request r;
  r.kind = wire::Request::Kind::Modify;
  r.order.id = id;
  r.order.price = std::max(tick, price / tick * tick);
  r.order.qty = qty;
  sim_.send(agent_, r);
}

inline bool Context::is_open(OrderId id) const {
  return sim_.in_flight_.contains(id) || sim_.book_.find(id).has_value();
}

inline std::optional<OrderView> Context::order(OrderId id) const { return sim_.book_.find(id); }

}  // namespace lobsim::sim

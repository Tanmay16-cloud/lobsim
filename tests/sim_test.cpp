// Tests for the simulator (milestone 5) and the analytics (milestone 6).
#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <numeric>
#include <set>

#include "lobsim/sim/analytics.hpp"
#include "lobsim/sim/scenario.hpp"

namespace lobsim::sim {
namespace {

// ---- random numbers ---------------------------------------------------------

TEST(Rng, SameSeedAndStreamRepeat) {
  Rng a(42, 7), b(42, 7), c(42, 8), d(43, 7);
  int same_c = 0, same_d = 0;
  for (int i = 0; i < 1000; ++i) {
    const auto x = a.next();
    EXPECT_EQ(x, b.next());
    same_c += x == c.next();
    same_d += x == d.next();
  }
  EXPECT_EQ(same_c, 0);
  EXPECT_EQ(same_d, 0);
}

TEST(Rng, DistributionMoments) {
  Rng r(1);
  constexpr int n = 400'000;
  std::vector<double> u(n), z(n), e(n);
  for (int i = 0; i < n; ++i) {
    u[i] = r.uniform();
    z[i] = r.normal();
    e[i] = r.exponential(3.0);
    ASSERT_GE(u[i], 0.0);
    ASSERT_LT(u[i], 1.0);
  }
  EXPECT_NEAR(stats::mean(u), 0.5, 0.003);
  EXPECT_NEAR(stats::variance(u), 1.0 / 12, 0.001);
  EXPECT_NEAR(stats::mean(z), 0.0, 0.01);
  EXPECT_NEAR(stats::variance(z), 1.0, 0.01);
  EXPECT_NEAR(stats::excess_kurtosis(z), 0.0, 0.05);
  EXPECT_NEAR(stats::skewness(z), 0.0, 0.02);
  EXPECT_NEAR(stats::mean(e), 3.0, 0.03);
}

TEST(Rng, UniformIntCoversRangeInclusive) {
  Rng r(5);
  std::map<std::int64_t, int> seen;
  for (int i = 0; i < 70'000; ++i) {
    const auto v = r.uniform_int(-3, 3);
    ASSERT_GE(v, -3);
    ASSERT_LE(v, 3);
    ++seen[v];
  }
  EXPECT_EQ(seen.size(), 7u);
  for (const auto& [v, c] : seen) EXPECT_NEAR(c, 10'000, 500) << v;
}

TEST(Rng, PoissonMean) {
  Rng r(9);
  double s = 0;
  for (int i = 0; i < 100'000; ++i) s += r.poisson(2.5);
  EXPECT_NEAR(s / 100'000, 2.5, 0.03);
}

// ---- statistics -------------------------------------------------------------

TEST(Stats, HillEstimatorRecoversParetoTail) {
  Rng r(3);
  for (double alpha : {1.5, 3.0}) {
    std::vector<double> x(200'000);
    for (auto& v : x) v = r.pareto(1.0, alpha);
    EXPECT_NEAR(stats::hill_tail_index(x, 2000), alpha, 0.1 * alpha) << alpha;
  }
}

TEST(Stats, AutocorrelationOfAr1) {
  Rng r(11);
  std::vector<double> x(200'000);
  double v = 0;
  for (auto& o : x) o = v = 0.6 * v + r.normal();
  const auto acf = stats::autocorrelation(x, 3);
  EXPECT_NEAR(acf[0], 0.6, 0.01);
  EXPECT_NEAR(acf[1], 0.36, 0.01);
  EXPECT_NEAR(acf[2], 0.216, 0.015);
}

TEST(Stats, KurtosisOfLaplaceIsThree) {
  Rng r(4);
  std::vector<double> x(400'000);
  for (auto& v : x) v = (r.bernoulli(0.5) ? 1 : -1) * r.exponential(1.0);
  EXPECT_NEAR(stats::excess_kurtosis(x), 3.0, 0.15);
}

TEST(Stats, OlsAndPowerLaw) {
  std::vector<double> x, y, y2;
  for (int i = 1; i <= 50; ++i) {
    x.push_back(i);
    y.push_back(2.0 - 0.75 * i);
    y2.push_back(3.0 * std::sqrt(static_cast<double>(i)));
  }
  const auto f = stats::ols(x, y);
  EXPECT_NEAR(f.slope, -0.75, 1e-12);
  EXPECT_NEAR(f.intercept, 2.0, 1e-10);
  EXPECT_NEAR(f.r2, 1.0, 1e-12);
  EXPECT_NEAR(f.slope_se, 0.0, 1e-6);
  const auto p = stats::power_law_fit(x, y2);
  EXPECT_NEAR(p.slope, 0.5, 1e-12);
  EXPECT_NEAR(std::exp(p.intercept), 3.0, 1e-10);
}

TEST(Stats, Median) {
  EXPECT_EQ(stats::median({5, 1, 3}), 3);
  EXPECT_EQ(stats::median({4, 1, 3, 2}), 2.5);
}

QuoteRecord quote(Time t, Price bid, Price ask, double fundamental = 0) {
  QuoteRecord q;
  q.t = t;
  q.bid = bid;
  q.ask = ask;
  q.bid_qty = 3;
  q.ask_qty = 5;
  q.fundamental = fundamental;
  return q;
}

TEST(Stats, MidsCarryForwardOverOneSidedBooks) {
  std::vector<QuoteRecord> q{quote(0, 99, 101, 50)};
  QuoteRecord one_sided;
  one_sided.t = 1;
  one_sided.bid = 98;
  q.push_back(one_sided);
  q.push_back(quote(2, 100, 104));
  EXPECT_EQ(stats::mids(q), (std::vector<double>{100, 100, 102}));
  const auto l = stats::liquidity(q);
  EXPECT_DOUBLE_EQ(l.mean_spread, 3.0);
  EXPECT_DOUBLE_EQ(l.mean_top_depth, 8.0);
  EXPECT_NEAR(l.two_sided, 2.0 / 3, 1e-12);
}

TEST(Stats, KyleLambdaRecoversImpactSlope) {
  // Each interval's mid change is exactly 0.1 tick per lot of net flow.
  Rng r(8);
  std::vector<QuoteRecord> q{quote(0, 1000, 1002)};
  std::vector<TradeRecord> trades;
  double mid = 1001;
  for (int i = 1; i <= 200; ++i) {
    int net = 0;
    for (int k = 0; k < 3; ++k) {
      const Qty qty = r.uniform_int(1, 10);
      const Side s = r.bernoulli(0.5) ? Side::Buy : Side::Sell;
      net += s == Side::Buy ? static_cast<int>(qty) : -static_cast<int>(qty);
      trades.push_back({(i - 1) * kSecond + (k + 1) * kMillisecond, 1000, qty, s, 0, 1});
    }
    mid += 0.1 * net;
    // Express the mid with a 2-tick spread around a doubled-precision mid.
    const auto twice = static_cast<Price>(std::llround(2 * mid));
    QuoteRecord rec;
    rec.t = i * kSecond;
    rec.bid = (twice - 2) / 2;
    rec.ask = rec.bid.value() + 2 + (twice % 2);
    q.push_back(rec);
    mid = 0.5 * static_cast<double>(*rec.bid + *rec.ask);
  }
  const auto f = stats::kyle_lambda(q, trades);
  EXPECT_NEAR(f.slope, 0.1, 0.01);
  EXPECT_GT(f.r2, 0.95);
}

TEST(Stats, PricingErrorIsRms) {
  std::vector<QuoteRecord> q{quote(0, 99, 101, 103), quote(1, 99, 101, 96)};  // errors -3 and +4
  EXPECT_NEAR(stats::pricing_error(q), std::sqrt((9.0 + 16.0) / 2), 1e-12);
}

// ---- simulator --------------------------------------------------------------

// Runs a callback at fixed times; for scripting exact scenarios.
class Scripted final : public Agent {
 public:
  using Step = std::function<void(Context&)>;
  Scripted(Time latency, std::vector<std::pair<Time, Step>> steps)
      : Agent("scripted", latency), steps_(std::move(steps)) {}
  double rate() const override { return 1; }
  double next_wake_s(Rng&) override {
    if (next_ >= steps_.size()) return 1e9;
    return to_seconds(steps_[next_].first - last_);
  }
  void on_wake(Context& ctx) override {
    last_ = ctx.now();
    if (next_ < steps_.size()) steps_[next_++].second(ctx);
  }
  void on_fill(const Fill& f) override { fills.push_back(f); }
  std::vector<Fill> fills;

 private:
  std::vector<std::pair<Time, Step>> steps_;
  std::size_t next_ = 0;
  Time last_ = 0;
};

SimConfig quiet_config(Time duration = 10 * kSecond) {
  SimConfig c;
  c.duration = duration;
  return c;
}

TEST(Simulator, OrdersArriveAfterTheAgentsLatency) {
  Simulator sim(quiet_config());
  auto* maker = new Scripted(0, {{1 * kSecond, [](Context& c) {
                                    c.send({.side = Side::Sell, .qty = 5, .price = 10'000});
                                  }}});
  auto* taker = new Scripted(7 * kMillisecond, {{2 * kSecond, [](Context& c) {
                                                   EXPECT_EQ(c.now(), 2 * kSecond);
                                                   c.send({.side = Side::Buy, .qty = 2, .type = OrderType::Market,
                                                           .tif = TimeInForce::IOC});
                                                 }}});
  sim.add(std::unique_ptr<Agent>(maker));
  sim.add(std::unique_ptr<Agent>(taker));
  sim.run();
  ASSERT_EQ(sim.trades().size(), 1u);
  const auto& t = sim.trades()[0];
  EXPECT_EQ(t.t, 2 * kSecond + 7 * kMillisecond);
  EXPECT_EQ(t.price, 10'000);
  EXPECT_EQ(t.qty, 2);
  EXPECT_EQ(t.aggressor, Side::Buy);
  EXPECT_EQ(t.maker_agent, 0u);
  EXPECT_EQ(t.taker_agent, 1u);
  ASSERT_EQ(maker->fills.size(), 1u);
  EXPECT_TRUE(maker->fills[0].maker);
  EXPECT_EQ(maker->fills[0].side, Side::Sell);
  ASSERT_EQ(taker->fills.size(), 1u);
  EXPECT_FALSE(taker->fills[0].maker);
  EXPECT_EQ(sim.accounts()[0].position, -2);
  EXPECT_EQ(sim.accounts()[0].cash, 20'000);
  EXPECT_EQ(sim.accounts()[1].position, 2);
  EXPECT_EQ(sim.accounts()[1].cash, -20'000);
}

TEST(Simulator, AgentsSeeTheBookAsItWasWhenTheyWoke) {
  // The taker decides at t=2s from what it sees, but the resting order it
  // saw is cancelled before the taker's slow order arrives.
  Simulator sim(quiet_config());
  OrderId resting = 0;
  sim.add(std::make_unique<Scripted>(
      0, std::vector<std::pair<Time, Scripted::Step>>{
             {1 * kSecond, [&](Context& c) { resting = c.send({.side = Side::Sell, .qty = 5, .price = 10'000}); }},
             {2 * kSecond + 1, [&](Context& c) { c.cancel(resting); }}}));
  sim.add(std::make_unique<Scripted>(
      50 * kMillisecond, std::vector<std::pair<Time, Scripted::Step>>{{2 * kSecond, [](Context& c) {
        ASSERT_EQ(c.best_ask(), Price{10'000});
        c.send({.side = Side::Buy, .qty = 5, .type = OrderType::Market, .tif = TimeInForce::IOC});
      }}}));
  sim.run();
  EXPECT_TRUE(sim.trades().empty());
}

TEST(Simulator, ContextTracksOpenOrdersInFlightAndResting) {
  Simulator sim(quiet_config());
  OrderId id = 0;
  sim.add(std::make_unique<Scripted>(
      100 * kMillisecond,
      std::vector<std::pair<Time, Scripted::Step>>{
          {1 * kSecond, [&](Context& c) {
             id = c.send({.side = Side::Buy, .qty = 5, .price = 9'990});
             EXPECT_TRUE(c.is_open(id));            // in flight
             EXPECT_FALSE(c.order(id).has_value());  // not on the book yet
           }},
          {2 * kSecond, [&](Context& c) {
             EXPECT_TRUE(c.is_open(id));
             ASSERT_TRUE(c.order(id).has_value());
             EXPECT_EQ(c.order(id)->price, 9'990);
             c.cancel(id);
           }},
          {3 * kSecond, [&](Context& c) { EXPECT_FALSE(c.is_open(id)); }}}));
  sim.run();
  EXPECT_EQ(Simulator::agent_of(id), 0u);
}

TEST(Simulator, PricesSnapToTheTickGrid) {
  SimConfig c = quiet_config();
  c.tick = 5;
  Simulator sim(c);
  OrderId buy = 0, sell = 0;
  sim.add(std::make_unique<Scripted>(0, std::vector<std::pair<Time, Scripted::Step>>{{1 * kSecond, [&](Context& ctx) {
                                         buy = ctx.send({.side = Side::Buy, .qty = 1, .price = 9'994});
                                         sell = ctx.send({.side = Side::Sell, .qty = 1, .price = 10'006});
                                       }}}));
  sim.run();
  EXPECT_EQ(sim.best_bid(), Price{9'990});   // rounded down: never more aggressive
  EXPECT_EQ(sim.best_ask(), Price{10'010});  // rounded up
}

TEST(Simulator, FeesAreChargedToMakersAndTakers) {
  SimConfig c = quiet_config();
  c.maker_fee = -0.2;  // rebate
  c.taker_fee = 0.3;
  Simulator sim(c);
  sim.add(std::make_unique<Scripted>(0, std::vector<std::pair<Time, Scripted::Step>>{{1 * kSecond, [](Context& ctx) {
                                         ctx.send({.side = Side::Sell, .qty = 10, .price = 10'000});
                                       }}}));
  sim.add(std::make_unique<Scripted>(0, std::vector<std::pair<Time, Scripted::Step>>{{2 * kSecond, [](Context& ctx) {
                                         ctx.send({.side = Side::Buy, .qty = 10, .type = OrderType::Market,
                                                   .tif = TimeInForce::IOC});
                                       }}}));
  sim.run();
  EXPECT_NEAR(sim.accounts()[0].fees, -2.0, 1e-12);
  EXPECT_NEAR(sim.accounts()[1].fees, 3.0, 1e-12);
  EXPECT_NEAR(sim.accounts()[0].pnl(10'000), 2.0, 1e-9);   // sold at the mark, plus rebate
  EXPECT_NEAR(sim.accounts()[1].pnl(10'000), -3.0, 1e-9);  // bought at the mark, minus fee
}

TEST(Simulator, CircuitBreakerHaltsTradingAndOnlyCancelsGetThrough) {
  SimConfig c = quiet_config(400 * kSecond);
  c.breaker_band = 0.05;
  c.breaker_halt = 60 * kSecond;
  Simulator sim(c);
  OrderId resting = 0;
  sim.add(std::make_unique<Scripted>(
      0, std::vector<std::pair<Time, Scripted::Step>>{
             {1 * kSecond,
              [&](Context& ctx) {
                ctx.send({.side = Side::Sell, .qty = 1, .price = 10'000});
                ctx.send({.side = Side::Sell, .qty = 1, .price = 11'000});  // 10% away
                resting = ctx.send({.side = Side::Sell, .qty = 1, .price = 12'000});
              }},
             {10 * kSecond, [&](Context& ctx) { ctx.cancel(resting); }}}));  // during the halt
  sim.add(std::make_unique<Scripted>(
      0, std::vector<std::pair<Time, Scripted::Step>>{
             {2 * kSecond, [](Context& ctx) {
                ctx.send({.side = Side::Buy, .qty = 1, .type = OrderType::Market, .tif = TimeInForce::IOC});
              }},
             {3 * kSecond, [](Context& ctx) {  // trades at 11'000: breaches the band
                ctx.send({.side = Side::Buy, .qty = 1, .type = OrderType::Market, .tif = TimeInForce::IOC});
              }},
             {4 * kSecond, [](Context& ctx) {  // halted: rejected
                ctx.send({.side = Side::Buy, .qty = 1, .price = 9'000});
              }},
             {100 * kSecond, [](Context& ctx) {  // halt over: accepted
                ctx.send({.side = Side::Buy, .qty = 1, .price = 9'000});
              }}}));
  sim.run();
  ASSERT_EQ(sim.trades().size(), 2u);
  EXPECT_EQ(sim.trades()[1].price, 11'000);
  EXPECT_EQ(sim.halts(), 1u);
  EXPECT_EQ(sim.halted_time(), 60 * kSecond);
  EXPECT_EQ(sim.accounts()[1].rejects, 1u);
  EXPECT_EQ(sim.best_bid(), Price{9'000});
  EXPECT_FALSE(sim.best_ask().has_value());  // the cancel went through during the halt
  bool saw_halt = false;
  for (const auto& q : sim.quotes()) saw_halt |= q.halted;
  EXPECT_TRUE(saw_halt);
}

Scenario short_scenario(std::uint64_t seed, Time duration = 20 * 60 * kSecond) {
  Scenario s;
  s.config.seed = seed;
  s.config.duration = duration;
  return s;
}

std::unique_ptr<Simulator> run(const Scenario& s) {
  auto sim = std::make_unique<Simulator>(s.config);
  populate(*sim, s);
  sim->run();
  return sim;
}

TEST(Simulator, CashPositionsAndVolumeAreConserved) {
  const auto sim = run(short_scenario(3));
  ASSERT_GT(sim->trades().size(), 1000u);
  Qty positions = 0, volume = 0, traded = 0;
  std::int64_t cash = 0;
  for (const auto& a : sim->accounts()) {
    positions += a.position;
    cash += a.cash;
    volume += a.volume;
  }
  for (const auto& t : sim->trades()) traded += t.qty;
  EXPECT_EQ(positions, 0);
  EXPECT_EQ(cash, 0);
  EXPECT_EQ(volume, 2 * traded);

  // Every account can be rebuilt from the trade tape alone.
  std::vector<Qty> pos(sim->agent_count());
  std::vector<std::int64_t> c(sim->agent_count());
  for (const auto& t : sim->trades()) {
    const auto buyer = t.aggressor == Side::Buy ? t.taker_agent : t.maker_agent;
    const auto seller = t.aggressor == Side::Buy ? t.maker_agent : t.taker_agent;
    EXPECT_NE(buyer, seller);  // self-trade prevention is always on
    pos[buyer] += t.qty;
    pos[seller] -= t.qty;
    c[buyer] -= t.price * t.qty;
    c[seller] += t.price * t.qty;
  }
  for (std::size_t i = 0; i < sim->agent_count(); ++i) {
    EXPECT_EQ(sim->accounts()[i].position, pos[i]) << i;
    EXPECT_EQ(sim->accounts()[i].cash, c[i]) << i;
  }
}

TEST(Simulator, SameSeedSameMarketDifferentSeedDifferentMarket) {
  const auto a = run(short_scenario(7, 5 * 60 * kSecond));
  const auto b = run(short_scenario(7, 5 * 60 * kSecond));
  const auto c = run(short_scenario(8, 5 * 60 * kSecond));
  ASSERT_EQ(a->trades().size(), b->trades().size());
  for (std::size_t i = 0; i < a->trades().size(); ++i) {
    const auto &x = a->trades()[i], &y = b->trades()[i];
    ASSERT_TRUE(x.t == y.t && x.price == y.price && x.qty == y.qty && x.maker_agent == y.maker_agent &&
                x.taker_agent == y.taker_agent)
        << i;
  }
  ASSERT_EQ(a->quotes().size(), b->quotes().size());
  for (std::size_t i = 0; i < a->quotes().size(); ++i) {
    EXPECT_EQ(a->quotes()[i].bid, b->quotes()[i].bid);
    EXPECT_EQ(a->quotes()[i].fundamental, b->quotes()[i].fundamental);
  }
  EXPECT_NE(a->trades().size(), c->trades().size());
}

TEST(Simulator, FundamentalPathDoesNotDependOnTheAgents) {
  Scenario empty = short_scenario(5, 5 * 60 * kSecond);
  empty.zero_intelligence = empty.noise = empty.market_makers = 0;
  empty.momentum = empty.mean_reversion = empty.informed = 0;
  const auto a = run(short_scenario(5, 5 * 60 * kSecond));
  const auto b = run(empty);
  ASSERT_EQ(a->quotes().size(), b->quotes().size());
  for (std::size_t i = 0; i < a->quotes().size(); ++i) {
    ASSERT_EQ(a->quotes()[i].fundamental, b->quotes()[i].fundamental) << i;
  }
}

TEST(Simulator, AddingAnAgentLeavesTheOthersStreamsAlone) {
  // Same seed, plus one metaorder trader that starts late: the two markets
  // are identical until its first order arrives.
  const Time start = 120 * kSecond;
  Scenario s = short_scenario(6, 4 * 60 * kSecond);
  const auto base = run(s);
  Simulator with(s.config);
  populate(with, s);
  with.add(std::make_unique<MetaorderTrader>(MetaorderParams{.start = start}));
  with.run();
  std::size_t i = 0;
  for (; i < base->trades().size() && base->trades()[i].t < start; ++i) {
    ASSERT_EQ(base->trades()[i].price, with.trades()[i].price);
    ASSERT_EQ(base->trades()[i].t, with.trades()[i].t);
  }
  EXPECT_GT(i, 100u);
}

TEST(Simulator, JournalReplaysToTheSameTrades) {
  const auto path = (std::filesystem::temp_directory_path() / "lobsim_sim_test.journal").string();
  Scenario s = short_scenario(4, 5 * 60 * kSecond);
  s.config.journal_path = path;
  s.config.breaker_band = 0.001;  // halts happen, and rejected requests must not be journaled
  s.config.breaker_window = 30 * kSecond;
  s.config.breaker_halt = 5 * kSecond;
  auto sim = run(s);
  EXPECT_GT(sim->halts(), 0u);
  EXPECT_GT(sim->trades().size(), 1000u);
  const auto journal = read_journal(path);
  EXPECT_LT(journal.requests.size(), sim->requests());  // the halted ones are missing
  EXPECT_FALSE(journal.torn_tail);
  const auto reports = replay(journal.requests);
  std::vector<std::pair<Price, Qty>> replayed;
  for (const auto& r : reports) {
    if (r.kind == wire::Report::Kind::Trade) replayed.emplace_back(r.price, r.qty);
  }
  ASSERT_EQ(replayed.size(), sim->trades().size());
  for (std::size_t i = 0; i < replayed.size(); ++i) {
    ASSERT_EQ(replayed[i].first, sim->trades()[i].price) << i;
    ASSERT_EQ(replayed[i].second, sim->trades()[i].qty) << i;
  }
  sim.reset();  // closes the journal
  std::filesystem::remove(path);
}

TEST(Simulator, MarketMakersKeepInventoryWithinTheirLimit) {
  // With almost no risk aversion the Avellaneda-Stoikov skew does nothing,
  // so inventory would wander freely: only the hard limit holds it.
  Scenario s = short_scenario(2, 3600 * kSecond);
  s.mm.gamma = 1e-4;
  s.mm.max_inventory = 10;
  const auto sim = run(s);
  for (std::size_t i = 0; i < sim->agent_count(); ++i) {
    if (sim->agent(i).kind() != "market-maker") continue;
    EXPECT_GT(sim->accounts()[i].volume, 0);
    // One quote can fill after the limit is reached but before the
    // cancel lands, so allow a quote's worth of overshoot.
    EXPECT_LE(std::abs(sim->accounts()[i].position), s.mm.max_inventory + s.mm.quote_qty);
  }
}

// The milestone-6 claim: the default market reproduces the stylized facts.
TEST(Simulator, DefaultMarketShowsTheStylizedFacts) {
  const auto sim = run(short_scenario(1, 4 * 3600 * kSecond));
  const auto f = stats::stylized_facts(sim->quotes(), 10);
  ASSERT_GT(f.n, 1000u);
  EXPECT_GT(f.kurtosis, 1.0);  // fat tails
  EXPECT_LT(f.kurtosis_coarse, f.kurtosis);  // which thin out with aggregation
  for (std::size_t lag = 0; lag < 5; ++lag) EXPECT_LT(std::abs(f.acf_returns[lag]), 0.1) << lag + 1;
  double abs_acf = 0;
  for (std::size_t lag = 0; lag < 10; ++lag) abs_acf += f.acf_abs[lag];
  EXPECT_GT(abs_acf / 10, 0.03);  // volatility clusters
  EXPECT_LT(stats::pricing_error(sim->quotes()), 10.0);  // prices track value
  EXPECT_GT(stats::kyle_lambda(sim->quotes(), sim->trades()).slope, 0.0);  // buying pushes prices up
}

}  // namespace
}  // namespace lobsim::sim

// Runs the market-design experiments and writes a report.
//
// Usage: lobsim_experiments [--seeds N] [--out DIR] [--quick]
//
// Every arm of an experiment runs on the same seeds (common random
// numbers): the agents and the news are identical across arms, and only
// the market design changes. Results are means over seeds with 95%
// confidence intervals. Runs are independent, so they go to a pool of
// threads; each run is deterministic, so the report is too.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "lobsim/sim/analytics.hpp"
#include "lobsim/sim/scenario.hpp"
#include "svg_chart.hpp"

using namespace lobsim;
using namespace lobsim::sim;
namespace fs = std::filesystem;

namespace {

void parallel_for(std::size_t n, const std::function<void(std::size_t)>& fn) {
  const unsigned workers = std::max(1u, std::thread::hardware_concurrency());
  std::atomic<std::size_t> next{0};
  std::vector<std::thread> pool;
  for (unsigned w = 0; w < workers; ++w) {
    pool.emplace_back([&] {
      for (std::size_t i; (i = next.fetch_add(1)) < n;) fn(i);
    });
  }
  for (auto& t : pool) t.join();
}

// ---- metrics ------------------------------------------------------------------

struct Metrics {
  std::map<std::string, double> v;
};

double max_move(const std::vector<double>& mids, std::size_t window) {
  double m = 0;
  for (std::size_t i = window; i < mids.size(); ++i) m = std::max(m, std::abs(mids[i] - mids[i - window]));
  return m;
}

Metrics measure(const Simulator& sim) {
  Metrics m;
  const auto liq = stats::liquidity(sim.quotes());
  const auto mids = stats::mids(sim.quotes());
  const auto r = stats::log_returns(mids, 10);
  Qty volume = 0;
  for (const auto& t : sim.trades()) volume += t.qty;
  const double hours = to_seconds(sim.config().duration) / 3600;
  m.v["spread"] = liq.mean_spread;
  m.v["depth"] = liq.mean_top_depth;
  m.v["volume"] = static_cast<double>(volume) / hours;
  m.v["pricing_error"] = stats::pricing_error(sim.quotes());
  m.v["volatility_bp"] = 1e4 * stats::stddev(r);
  m.v["max_move_60s"] = max_move(mids, 60);
  m.v["kyle_lambda"] = stats::kyle_lambda(sim.quotes(), sim.trades()).slope;
  m.v["halts"] = static_cast<double>(sim.halts()) / hours;
  m.v["halted_pct"] = 100 * to_seconds(sim.halted_time()) / to_seconds(sim.config().duration);
  for (const char* k : {"market-maker", "informed", "zero-intelligence", "noise"}) m.v[std::string("pnl_") + k] = 0;
  for (const auto& [kind, s] : by_kind(sim)) m.v["pnl_" + kind] = s.pnl / hours;
  // What liquidity takers paid per lot, relative to the true value: the
  // price they got versus the fundamental at that time, plus the fee.
  double cost = 0, lots = 0;
  std::size_t qi = 0;
  for (const auto& t : sim.trades()) {
    while (qi + 1 < sim.quotes().size() && sim.quotes()[qi + 1].t <= t.t) ++qi;
    const double v = sim.quotes()[qi].fundamental;
    const auto taker = t.taker_agent;
    if (sim.agent(taker).kind() != "noise" && sim.agent(taker).kind() != "zero-intelligence") continue;
    const double px = static_cast<double>(t.price);
    cost += static_cast<double>(t.qty) * ((t.aggressor == Side::Buy ? px - v : v - px) + sim.config().taker_fee);
    lots += static_cast<double>(t.qty);
  }
  m.v["taker_cost"] = lots > 0 ? cost / lots : 0;
  return m;
}

struct Arm {
  std::string name;
  std::function<void(Scenario&)> setup;
};

struct Summary {
  double mean, ci;  // 95% half-width
};

Summary summarize(const std::vector<Metrics>& runs, const std::string& key) {
  std::vector<double> x;
  for (const auto& r : runs) x.push_back(r.v.at(key));
  return {stats::mean(x), 1.96 * stats::std_error(x)};
}

std::vector<std::vector<Metrics>> run_experiment(const std::vector<Arm>& arms, int seeds, Time duration) {
  std::vector<std::vector<Metrics>> out(arms.size(), std::vector<Metrics>(static_cast<std::size_t>(seeds)));
  parallel_for(arms.size() * static_cast<std::size_t>(seeds), [&](std::size_t i) {
    const std::size_t a = i / static_cast<std::size_t>(seeds), s = i % static_cast<std::size_t>(seeds);
    Scenario sc;
    sc.config.seed = 1000 + s;
    sc.config.duration = duration;
    arms[a].setup(sc);
    Simulator sim(sc.config);
    populate(sim, sc);
    sim.run();
    out[a][s] = measure(sim);
  });
  return out;
}

struct Column {
  std::string key, label;
  int decimals;
};

std::string table(const std::vector<Arm>& arms, const std::vector<std::vector<Metrics>>& res,
                  const std::vector<Column>& cols) {
  std::ostringstream o;
  o << "| |";
  for (const auto& c : cols) o << ' ' << c.label << " |";
  o << "\n|---|";
  for (std::size_t i = 0; i < cols.size(); ++i) o << "---:|";
  o << '\n';
  for (std::size_t a = 0; a < arms.size(); ++a) {
    o << "| " << arms[a].name << " |";
    for (const auto& c : cols) {
      const auto s = summarize(res[a], c.key);
      char buf[96];
      std::snprintf(buf, sizeof buf, " %.*f ± %.*f |", c.decimals, s.mean, c.decimals, s.ci);
      o << buf;
    }
    o << '\n';
  }
  return o.str();
}

// ---- stylized facts figures --------------------------------------------------

std::string stylized_facts_section(const fs::path& img, std::uint64_t seed) {
  Scenario sc;
  sc.config.seed = seed;
  sc.config.duration = 8 * 3600 * kSecond;
  Simulator sim(sc.config);
  populate(sim, sc);
  sim.run();
  const auto& q = sim.quotes();
  const auto mids = stats::mids(q);

  chart::Chart path{.title = "Mid price and the hidden fundamental value (first 2 hours)",
                    .xlabel = "time (minutes)", .ylabel = "price (ticks)"};
  chart::Series mid{.name = "mid price", .color = "#2a6fdb"}, fund{.name = "fundamental", .color = "#e8590c", .dashed = true};
  for (std::size_t i = 0; i < q.size() && q[i].t <= 2 * 3600 * kSecond; i += 5) {
    mid.x.push_back(to_seconds(q[i].t) / 60);
    mid.y.push_back(mids[i]);
    fund.x.push_back(to_seconds(q[i].t) / 60);
    fund.y.push_back(q[i].fundamental);
  }
  path.series = {mid, fund};
  chart::write_svg(path, (img / "price_path.svg").string());

  const auto f = stats::stylized_facts(q, 10, 30);
  chart::Chart acf{.title = "Autocorrelation of 10 s returns: raw returns vs absolute returns",
                   .xlabel = "lag (x 10 s)", .ylabel = "autocorrelation", .zero_line = true};
  chart::Series ar{.name = "returns", .style = chart::Series::Points, .color = "#2a6fdb"};
  chart::Series aa{.name = "|returns| (volatility)", .style = chart::Series::Points, .color = "#e8590c"};
  for (std::size_t i = 0; i < f.acf_returns.size(); ++i) {
    ar.x.push_back(static_cast<double>(i + 1));
    ar.y.push_back(f.acf_returns[i]);
    aa.x.push_back(static_cast<double>(i + 1));
    aa.y.push_back(f.acf_abs[i]);
  }
  const double band = 1.96 / std::sqrt(static_cast<double>(f.n));
  chart::Series hi{.name = "95% noise band", .x = {1, 30}, .y = {band, band}, .color = "#aaaaaa", .dashed = true};
  chart::Series lo{.x = {1, 30}, .y = {-band, -band}, .color = "#aaaaaa", .dashed = true};
  acf.series = {ar, aa, hi, lo};
  chart::write_svg(acf, (img / "autocorrelation.svg").string());

  // Distribution of standardized returns against the normal, log density.
  const auto r = stats::log_returns(mids, 10);
  const double sd = stats::stddev(r), mu = stats::mean(r);
  constexpr int bins = 41;
  const double lim = 8.0, w = 2 * lim / bins;
  std::vector<double> count(bins);
  for (double v : r) {
    const int b = static_cast<int>(std::floor(((v - mu) / sd + lim) / w));
    if (b >= 0 && b < bins) count[static_cast<std::size_t>(b)] += 1;
  }
  chart::Chart dist{.title = "Distribution of 10 s returns (standardized) vs normal", .xlabel = "return / std dev",
                    .ylabel = "density (log scale)", .logy = true};
  chart::Series emp{.name = "simulated", .style = chart::Series::Points, .color = "#2a6fdb"};
  chart::Series nrm{.name = "normal", .color = "#e8590c", .dashed = true};
  for (int b = 0; b < bins; ++b) {
    const double x = -lim + (b + 0.5) * w;
    if (count[static_cast<std::size_t>(b)] > 0) {
      emp.x.push_back(x);
      emp.y.push_back(count[static_cast<std::size_t>(b)] / (static_cast<double>(r.size()) * w));
    }
  }
  for (double x = -4.5; x <= 4.5; x += 0.1) {
    nrm.x.push_back(x);
    nrm.y.push_back(std::exp(-x * x / 2) / std::sqrt(2 * 3.141592653589793));
  }
  dist.series = {emp, nrm};
  chart::write_svg(dist, (img / "return_distribution.svg").string());

  const auto liq = stats::liquidity(q);
  const auto kyle = stats::kyle_lambda(q, sim.trades());
  std::ostringstream o;
  char buf[2048];
  o << "## 1. The default market and the stylized facts\n\n"
       "One 8-hour session (seed " << seed << ") of the default population: 60 zero-intelligence traders, "
       "10 noise traders, 2 Avellaneda-Stoikov market makers, 5 momentum traders, 5 value (mean-reversion) traders, "
       "and 8 informed traders.\n\n"
       "![price path](img/price_path.svg)\n\n";
  std::snprintf(buf, sizeof buf,
                "| Statistic | Value | Real markets |\n|---|---:|---|\n"
                "| Mean spread | %.2f ticks | |\n"
                "| Pricing error (RMS of mid − fundamental) | %.2f ticks | |\n"
                "| Excess kurtosis, 10 s returns | %.2f | well above 0 (fat tails) |\n"
                "| Excess kurtosis, 100 s returns | %.2f | smaller: aggregational Gaussianity |\n"
                "| Hill tail index, top 5%% of 10 s returns | %.2f | about 3 to 5 at short horizons |\n"
                "| Autocorrelation of returns, lags 1-3 | %+.3f, %+.3f, %+.3f | about 0 |\n"
                "| Autocorrelation of absolute returns, lags 1, 10, 30 | %+.3f, %+.3f, %+.3f | positive, slow decay |\n"
                "| Kyle's lambda | %.4f ± %.4f ticks/lot | positive |\n\n",
                liq.mean_spread, stats::pricing_error(q), f.kurtosis, f.kurtosis_coarse, f.tail_index,
                f.acf_returns[0], f.acf_returns[1], f.acf_returns[2], f.acf_abs[0], f.acf_abs[9], f.acf_abs[29],
                kyle.slope, 1.96 * kyle.slope_se);
  o << buf << "![autocorrelation](img/autocorrelation.svg)\n\n![return distribution](img/return_distribution.svg)\n\n";
  return o.str();
}

// ---- price impact -------------------------------------------------------------

struct ImpactCurve {
  std::vector<double> q, mean, ci;
  double volume = 0;  // lots traded by others during the execution window
  double sigma = 0;   // price standard deviation over the window, ticks
};

// Impact of a metaorder of each size, against a counterfactual run of the
// same seed without it.
ImpactCurve impact_curve(const std::vector<Qty>& sizes, int seeds, const std::function<void(Scenario&)>& variant) {
  const Time start = 600 * kSecond, duration = 300 * kSecond, end = start + duration;
  const auto ns = static_cast<std::size_t>(seeds);
  std::vector<double> volume(ns), sigma(ns);
  std::vector<std::vector<double>> mid_at_end(sizes.size() + 1, std::vector<double>(ns));
  parallel_for((sizes.size() + 1) * ns, [&](std::size_t i) {
    const std::size_t k = i / ns, s = i % ns;
    Scenario sc;
    sc.config.seed = 5000 + s;
    variant(sc);
    sc.config.duration = end + 10 * kSecond;
    Simulator sim(sc.config);
    populate(sim, sc);
    if (k > 0) {
      sim.add(std::make_unique<MetaorderTrader>(MetaorderParams{
          .side = s % 2 ? Side::Sell : Side::Buy, .total = sizes[k - 1], .child_qty = 2, .start = start,
          .duration = duration}));
    }
    sim.run();
    const auto mids = stats::mids(sim.quotes());
    mid_at_end[k][s] = mids[static_cast<std::size_t>(end / kSecond)];
    if (k == 0) {
      Qty v = 0;
      for (const auto& t : sim.trades()) {
        if (t.t > start && t.t <= end) v += t.qty;
      }
      volume[s] = static_cast<double>(v);
      // Price change over 5-minute windows before the metaorder starts.
      double ss = 0;
      int n = 0;
      for (std::size_t j = 300; j <= static_cast<std::size_t>(start / kSecond); j += 30, ++n) {
        ss += (mids[j] - mids[j - 300]) * (mids[j] - mids[j - 300]);
      }
      sigma[s] = std::sqrt(ss / n);
    }
  });
  ImpactCurve c;
  for (std::size_t k = 0; k < sizes.size(); ++k) {
    std::vector<double> imp(ns);
    for (std::size_t s = 0; s < ns; ++s) imp[s] = (s % 2 ? -1.0 : 1.0) * (mid_at_end[k + 1][s] - mid_at_end[0][s]);
    c.q.push_back(static_cast<double>(sizes[k]));
    c.mean.push_back(stats::mean(imp));
    c.ci.push_back(1.96 * stats::std_error(imp));
  }
  c.volume = stats::mean(volume);
  c.sigma = stats::mean(sigma);
  return c;
}

// Power-law fit over the sizes whose impact is clearly above noise.
stats::Fit fit_measurable(const ImpactCurve& c) {
  std::vector<double> x, y;
  for (std::size_t k = 0; k < c.q.size(); ++k) {
    if (c.mean[k] > c.ci[k]) {
      x.push_back(c.q[k]);
      y.push_back(c.mean[k]);
    }
  }
  return stats::power_law_fit(x, y);
}

std::string impact_section(const fs::path& img, int seeds) {
  const std::vector<Qty> sizes{50, 100, 200, 400, 800, 1600, 3200, 6400};
  std::fprintf(stderr, "  default population\n");
  const auto deep = impact_curve(sizes, seeds, [](Scenario&) {});
  std::fprintf(stderr, "  limited informed capital\n");
  const auto limited = impact_curve(sizes, seeds, [](Scenario& s) {
    s.informed_params.max_position = 30;
    s.mean_reversion = 30;
  });
  const auto fit = fit_measurable(limited);

  chart::Chart c{.title = "Price impact of a metaorder executed over 5 minutes (limited informed capital)",
                 .xlabel = "metaorder size (lots)", .ylabel = "impact (ticks)", .logx = true, .logy = true};
  chart::Series pts{.name = "measured", .style = chart::Series::Points, .color = "#2a6fdb"};
  for (std::size_t k = 0; k < limited.q.size(); ++k) {
    if (limited.mean[k] > limited.ci[k]) {
      pts.x.push_back(limited.q[k]);
      pts.y.push_back(limited.mean[k]);
    }
  }
  chart::Series fl{.name = "fit", .color = "#2a6fdb", .dashed = true};
  chart::Series sq{.name = "slope 1/2", .color = "#e8590c", .dashed = true};
  chart::Series lin{.name = "slope 1", .color = "#999999", .dashed = true};
  const double x0 = pts.x.front(), x1 = pts.x.back();
  const double anchor = std::exp(fit.intercept) * std::pow(x0, fit.slope);
  for (double x : {x0, x1}) {
    fl.x.push_back(x);
    fl.y.push_back(std::exp(fit.intercept) * std::pow(x, fit.slope));
    sq.x.push_back(x);
    sq.y.push_back(anchor * std::sqrt(x / x0));
    lin.x.push_back(x);
    lin.y.push_back(anchor * (x / x0));
  }
  c.series = {lin, sq, fl, pts};
  chart::write_svg(c, (img / "impact.svg").string());

  std::ostringstream o;
  char buf[256];
  o << "## 7. Price impact and the square-root law\n\n"
       "A metaorder trader buys (or, on odd seeds, sells) Q lots in market orders of 2 lots spread evenly over "
       "5 minutes. Impact is measured against a counterfactual: the same seed run without the metaorder, which "
       "is identical up to the metaorder's first order, because each agent has its own random stream. The "
       "difference in mid price at the end of execution is the metaorder's impact, free of the market's own "
       "drift. "
    << seeds
    << " seeds per size, in two populations: the default one, and one where informed traders can hold at most "
       "30 lots and 30 value traders supply latent liquidity.\n\n"
       "| Q (lots) | Q / others' volume | impact, default (ticks) | impact, limited informed capital (ticks) |\n"
       "|---:|---:|---:|---:|\n";
  for (std::size_t k = 0; k < sizes.size(); ++k) {
    std::snprintf(buf, sizeof buf, "| %lld | %.3f | %.2f ± %.2f | %.2f ± %.2f |\n", static_cast<long long>(sizes[k]),
                  limited.q[k] / limited.volume, deep.mean[k], deep.ci[k], limited.mean[k], limited.ci[k]);
    o << buf;
  }
  std::snprintf(buf, sizeof buf,
                "\nWith limited informed capital, over the sizes whose impact is clearly above noise: **impact ∝ "
                "Q^%.2f ± %.2f** (R² %.3f). For scale, the price's typical 5-minute move is %.1f ticks.\n\n",
                fit.slope, 1.96 * fit.slope_se, fit.r2, limited.sigma);
  o << buf << "![impact](img/impact.svg)\n\n";
  return o.str();
}

}  // namespace

int main(int argc, char** argv) {
  int seeds = 16;
  fs::path out = "docs";
  bool quick = false;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--seeds") && i + 1 < argc) {
      seeds = std::atoi(argv[++i]);
    } else if (!std::strcmp(argv[i], "--out") && i + 1 < argc) {
      out = argv[++i];
    } else if (!std::strcmp(argv[i], "--quick")) {
      quick = true;
    } else {
      std::fprintf(stderr, "usage: lobsim_experiments [--seeds N] [--out DIR] [--quick]\n");
      return 2;
    }
  }
  if (quick) seeds = 4;
  const Time duration = (quick ? 1 : 2) * 3600 * kSecond;
  const fs::path img = out / "img";
  fs::create_directories(img);
  const auto t0 = std::chrono::steady_clock::now();

  std::ostringstream md;
  md << "# lobsim experiments\n\n"
        "Generated by `lobsim_experiments --seeds "
     << seeds << "`" << (quick ? " --quick" : "")
     << ". Every number comes from the simulator in this repository and can be regenerated exactly.\n\n"
        "Unless stated otherwise each run is "
     << duration / (3600 * kSecond) << " simulated hours, and each arm runs on the same " << seeds
     << " seeds, so arms differ only in the design being tested. Values are means across seeds ± 95% "
        "confidence intervals. Prices are in ticks of the base grid (tick size 1), P&L in ticks per hour.\n\n";

  std::fprintf(stderr, "stylized facts...\n");
  md << stylized_facts_section(img, 1);

  const std::vector<Column> liquidity_cols{{"spread", "spread", 2},
                                           {"depth", "top depth (lots)", 1},
                                           {"volume", "volume (lots/h)", 0},
                                           {"pricing_error", "pricing error", 2},
                                           {"volatility_bp", "volatility (bp/10 s)", 2}};

  {
    std::fprintf(stderr, "tick size...\n");
    std::vector<Arm> arms;
    for (Price t : {1, 2, 5, 10}) {
      arms.push_back({"tick " + std::to_string(t), [t](Scenario& s) { s.config.tick = t; }});
    }
    const auto res = run_experiment(arms, seeds, duration);
    md << "## 2. Tick size\n\nThe minimum price increment rises from 1 to 10 base ticks. All agents keep their "
          "strategies; limit prices are rounded to the grid (buys down, sells up).\n\n"
       << table(arms, res, liquidity_cols) << '\n'
       << table(arms, res,
                {{"pnl_market-maker", "market maker P&L", 0},
                 {"pnl_informed", "informed P&L", 0},
                 {"taker_cost", "uninformed taker cost (ticks/lot)", 3}})
       << '\n';
  }
  {
    std::fprintf(stderr, "fees...\n");
    const std::vector<Arm> arms{
        {"no fees", [](Scenario&) {}},
        {"maker-taker (rebate 0.2, fee 0.3)", [](Scenario& s) { s.config.maker_fee = -0.2; s.config.taker_fee = 0.3; }},
        {"inverted (maker fee 0.3, rebate 0.2)", [](Scenario& s) { s.config.maker_fee = 0.3; s.config.taker_fee = -0.2; }},
        {"taker fee only (0.5)", [](Scenario& s) { s.config.taker_fee = 0.5; }},
    };
    const auto res = run_experiment(arms, seeds, duration);
    md << "## 3. Maker-taker fees\n\nFees in ticks per lot. Market makers narrow their quotes by a rebate and widen "
          "them by a fee; informed traders need extra edge to pay a taker fee. Other agents ignore fees. "
          "*Uninformed taker cost* is what noise and zero-intelligence traders paid per lot against the true value, "
          "fees included: the all-in cost of trading.\n\n"
       << table(arms, res, liquidity_cols) << '\n'
       << table(arms, res,
                {{"pnl_market-maker", "market maker P&L", 0},
                 {"pnl_informed", "informed P&L", 0},
                 {"taker_cost", "uninformed taker cost (ticks/lot)", 3}})
       << '\n';
  }
  {
    std::fprintf(stderr, "market makers...\n");
    const std::vector<Arm> arms{
        {"no market makers", [](Scenario& s) { s.market_makers = 0; }},
        {"slow (50 ms, 2 updates/s)", [](Scenario& s) { s.mm.latency = 50 * kMillisecond; s.mm.rate = 2; }},
        {"default (1 ms, 10/s)", [](Scenario&) {}},
        {"fast (50 µs, 100/s)", [](Scenario& s) { s.mm.latency = 50 * kMicrosecond; s.mm.rate = 100; }},
    };
    const auto res = run_experiment(arms, seeds, duration);
    md << "## 4. Fast market makers\n\nThe two Avellaneda-Stoikov market makers are removed, slowed down, or sped "
          "up. Speed here means both lower latency (time for an order to reach the exchange) and more frequent "
          "quote updates.\n\n"
       << table(arms, res, liquidity_cols) << '\n'
       << table(arms, res,
                {{"pnl_market-maker", "market maker P&L", 0},
                 {"pnl_informed", "informed P&L", 0},
                 {"pnl_zero-intelligence", "zero-intelligence P&L", 0},
                 {"taker_cost", "uninformed taker cost (ticks/lot)", 3}})
       << '\n';
  }
  {
    std::fprintf(stderr, "circuit breakers...\n");
    std::vector<Arm> arms{{"no breaker", [](Scenario&) {}}};
    for (double band : {0.005, 0.003, 0.002}) {
      char name[64];
      std::snprintf(name, sizeof name, "band %.2f%%, 60 s halt", 100 * band);
      arms.push_back({name, [band](Scenario& s) { s.config.breaker_band = band; }});
    }
    const auto res = run_experiment(arms, seeds, duration);
    md << "## 5. Circuit breakers\n\nTrading halts for 60 s when a trade prints more than the band away from a "
          "reference price that resets every 5 minutes. During a halt the exchange accepts only cancels.\n\n"
       << table(arms, res,
                {{"halts", "halts per hour", 2},
                 {"halted_pct", "time halted (%)", 1},
                 {"pricing_error", "pricing error", 2},
                 {"max_move_60s", "largest 60 s move (ticks)", 1},
                 {"volatility_bp", "volatility (bp/10 s)", 2}})
       << '\n';
  }
  {
    std::fprintf(stderr, "Kyle's lambda...\n");
    std::vector<Arm> arms;
    for (int n : {5, 10, 20, 40}) {
      arms.push_back({std::to_string(n) + " noise traders", [n](Scenario& s) { s.noise = n; }});
    }
    const auto res = run_experiment(arms, seeds, duration);
    md << "## 6. Kyle's lambda and noise trading\n\nKyle's model predicts that more uninformed order flow makes "
          "the market deeper: each lot of net demand moves the price less, because it is less likely to be "
          "informed. The number of noise traders varies; lambda is estimated by regressing each second's mid "
          "change on its net signed volume.\n\n"
       << table(arms, res,
                {{"kyle_lambda", "Kyle's lambda (ticks/lot)", 4},
                 {"volume", "volume (lots/h)", 0},
                 {"pricing_error", "pricing error", 2},
                 {"pnl_informed", "informed P&L", 0}})
       << '\n';
    std::vector<Arm> depth_arms;
    for (int n : {30, 60, 120}) {
      depth_arms.push_back({std::to_string(n) + " zero-intelligence traders", [n](Scenario& s) { s.zero_intelligence = n; }});
    }
    const auto depth_res = run_experiment(depth_arms, seeds, duration);
    md << "The same regression as the population of liquidity-supplying zero-intelligence traders varies:\n\n"
       << table(depth_arms, depth_res,
                {{"kyle_lambda", "Kyle's lambda (ticks/lot)", 4},
                 {"depth", "top depth (lots)", 1},
                 {"spread", "spread", 2},
                 {"pricing_error", "pricing error", 2}})
       << '\n';
  }
  std::fprintf(stderr, "impact...\n");
  md << impact_section(img, quick ? 8 : 4 * seeds);

  const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  // Binary mode: the same bytes (LF line endings) on every platform.
  std::ofstream(out / "experiments.md", std::ios::binary) << md.str();
  std::fprintf(stderr, "wrote %s in %.1f s\n", (out / "experiments.md").string().c_str(), wall);
  return 0;
}

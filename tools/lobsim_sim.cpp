// Runs one simulated market and summarizes it.
//
// Usage: lobsim_sim [--seed N] [--minutes M] [--tick T] [--journal PATH] [--csv DIR]
//
// --journal writes every request that reached the exchange, so the session
// can be replayed with lobsim_replay. --csv writes trades.csv and
// quotes.csv for analysis elsewhere.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "lobsim/sim/analytics.hpp"
#include "lobsim/sim/scenario.hpp"

using namespace lobsim;
using namespace lobsim::sim;

namespace {

void write_csv(const Simulator& sim, const std::filesystem::path& dir) {
  std::filesystem::create_directories(dir);
  std::ofstream t(dir / "trades.csv");
  t << "time_s,price,qty,aggressor,maker_agent,taker_agent\n";
  for (const auto& r : sim.trades()) {
    t << to_seconds(r.t) << ',' << r.price << ',' << r.qty << ',' << (r.aggressor == Side::Buy ? "buy" : "sell")
      << ',' << r.maker_agent << ',' << r.taker_agent << '\n';
  }
  std::ofstream q(dir / "quotes.csv");
  q << "time_s,bid,bid_qty,ask,ask_qty,fundamental,halted\n";
  for (const auto& r : sim.quotes()) {
    q << to_seconds(r.t) << ',';
    if (r.bid) q << *r.bid;
    q << ',' << r.bid_qty << ',';
    if (r.ask) q << *r.ask;
    q << ',' << r.ask_qty << ',' << r.fundamental << ',' << (r.halted ? 1 : 0) << '\n';
  }
}

}  // namespace

int main(int argc, char** argv) {
  Scenario sc;
  sc.config.duration = 8 * 60 * 60 * kSecond;
  std::string csv_dir;
  for (int i = 1; i < argc; ++i) {
    const bool more = i + 1 < argc;
    if (!std::strcmp(argv[i], "--seed") && more) {
      sc.config.seed = std::strtoull(argv[++i], nullptr, 10);
    } else if (!std::strcmp(argv[i], "--minutes") && more) {
      sc.config.duration = from_seconds(60.0 * std::atof(argv[++i]));
    } else if (!std::strcmp(argv[i], "--tick") && more) {
      sc.config.tick = std::atoll(argv[++i]);
    } else if (!std::strcmp(argv[i], "--journal") && more) {
      sc.config.journal_path = argv[++i];
    } else if (!std::strcmp(argv[i], "--csv") && more) {
      csv_dir = argv[++i];
    } else {
      std::fprintf(stderr, "usage: lobsim_sim [--seed N] [--minutes M] [--tick T] [--journal PATH] [--csv DIR]\n");
      return 2;
    }
  }

  Simulator sim(sc.config);
  populate(sim, sc);
  const auto t0 = std::chrono::steady_clock::now();
  sim.run();
  const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  Qty volume = 0;
  for (const auto& t : sim.trades()) volume += t.qty;
  std::printf("simulated     %.0f s of trading, seed %llu, %zu agents\n", to_seconds(sc.config.duration),
              static_cast<unsigned long long>(sc.config.seed), sim.agent_count());
  std::printf("wall time     %.2f s  (%.1f M events/s, %llu requests)\n", wall,
              static_cast<double>(sim.events_processed()) / wall / 1e6,
              static_cast<unsigned long long>(sim.requests()));
  std::printf("trades        %zu, volume %lld lots\n", sim.trades().size(), static_cast<long long>(volume));
  std::printf("price         start %lld, end %.0f, fundamental end %.1f\n",
              static_cast<long long>(sc.config.initial_price), sim.mark(), sim.fundamental());

  const auto liq = stats::liquidity(sim.quotes());
  std::printf("spread        mean %.2f, median %.1f ticks; top depth %.1f lots; two-sided %.1f%%\n",
              liq.mean_spread, liq.median_spread, liq.mean_top_depth, 100 * liq.two_sided);
  std::printf("pricing error %.2f ticks RMS (mid vs fundamental)\n", stats::pricing_error(sim.quotes()));
  const auto kyle = stats::kyle_lambda(sim.quotes(), sim.trades());
  std::printf("Kyle lambda   %.4f ticks/lot (se %.4f, R^2 %.2f)\n", kyle.slope, kyle.slope_se, kyle.r2);

  const std::size_t step = 10;
  const auto f = stats::stylized_facts(sim.quotes(), step);
  std::printf("returns (%zus) n=%zu  vol %.2e  excess kurtosis %.2f (%.2f at %zus)  tail index %.2f\n", step,
              f.n, f.volatility, f.kurtosis, f.kurtosis_coarse, 10 * step, f.tail_index);
  std::printf("ACF r         ");
  for (std::size_t i = 0; i < 5 && i < f.acf_returns.size(); ++i) std::printf("%+.3f ", f.acf_returns[i]);
  std::printf("\nACF |r|       ");
  for (std::size_t i = 0; i < f.acf_abs.size(); i += 4) std::printf("lag%zu %+.3f  ", i + 1, f.acf_abs[i]);
  std::printf("\n\n%-18s %6s %14s %10s %8s\n", "agent kind", "count", "pnl (ticks)", "volume", "max|pos|");
  for (const auto& [kind, k] : by_kind(sim)) {
    std::printf("%-18s %6d %14.0f %10lld %8lld\n", kind.c_str(), k.agents, k.pnl, static_cast<long long>(k.volume),
                static_cast<long long>(k.max_abs_position));
  }
  if (!csv_dir.empty()) {
    write_csv(sim, csv_dir);
    std::printf("\nwrote %s/trades.csv and quotes.csv\n", csv_dir.c_str());
  }
  return 0;
}

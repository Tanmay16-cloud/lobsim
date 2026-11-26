// A market scenario: exchange settings plus a population of agents.
#pragma once

#include <map>
#include <memory>
#include <string>

#include "lobsim/sim/agents.hpp"

namespace lobsim::sim {

struct Scenario {
  SimConfig config;
  int zero_intelligence = 60;
  int noise = 10;
  int market_makers = 2;
  int momentum = 5;
  int mean_reversion = 5;
  int informed = 8;
  ZeroIntelligenceParams zi;
  NoiseTraderParams noise_params;
  MarketMakerParams mm;
  MomentumParams momentum_params;
  MeanReversionParams mean_reversion_params;
  InformedParams informed_params;
};

// Adds the scenario's agents in a fixed order, so agent indices (and with
// them the random streams) depend only on the counts.
inline void populate(Simulator& sim, const Scenario& s) {
  for (int i = 0; i < s.zero_intelligence; ++i) sim.add(std::make_unique<ZeroIntelligence>(s.zi));
  for (int i = 0; i < s.noise; ++i) sim.add(std::make_unique<NoiseTrader>(s.noise_params));
  for (int i = 0; i < s.market_makers; ++i) sim.add(std::make_unique<MarketMaker>(s.mm));
  for (int i = 0; i < s.momentum; ++i) sim.add(std::make_unique<Momentum>(s.momentum_params));
  for (int i = 0; i < s.mean_reversion; ++i) sim.add(std::make_unique<MeanReversion>(s.mean_reversion_params));
  for (int i = 0; i < s.informed; ++i) sim.add(std::make_unique<Informed>(s.informed_params));
}

// Profit and loss and volume per agent kind, marked at the final price.
struct KindSummary {
  int agents = 0;
  double pnl = 0;     // total, ticks
  double fees = 0;    // total paid, ticks
  Qty volume = 0;
  Qty max_abs_position = 0;
};

inline std::map<std::string, KindSummary> by_kind(const Simulator& sim) {
  std::map<std::string, KindSummary> out;
  const double mark = sim.mark();
  for (std::size_t i = 0; i < sim.agent_count(); ++i) {
    const auto& a = sim.accounts()[i];
    auto& k = out[sim.agent(i).kind()];
    ++k.agents;
    k.pnl += a.pnl(mark);
    k.fees += a.fees;
    k.volume += a.volume;
    k.max_abs_position = std::max(k.max_abs_position, a.position < 0 ? -a.position : a.position);
  }
  return out;
}

}  // namespace lobsim::sim

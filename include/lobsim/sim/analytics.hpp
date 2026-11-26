// Market microstructure statistics over a simulated (or any) market.
//
// Everything here is a plain function of plain data, so each estimator can
// be tested on series whose answer is known.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "lobsim/sim/simulator.hpp"

namespace lobsim::sim::stats {

// ---- basic moments ----------------------------------------------------------

inline double mean(std::span<const double> x) {
  if (x.empty()) return std::numeric_limits<double>::quiet_NaN();
  double s = 0;
  for (double v : x) s += v;
  return s / static_cast<double>(x.size());
}

// Sample variance (n - 1 denominator).
inline double variance(std::span<const double> x) {
  if (x.size() < 2) return std::numeric_limits<double>::quiet_NaN();
  const double m = mean(x);
  double s = 0;
  for (double v : x) s += (v - m) * (v - m);
  return s / static_cast<double>(x.size() - 1);
}

inline double stddev(std::span<const double> x) { return std::sqrt(variance(x)); }

// Standard error of the mean.
inline double std_error(std::span<const double> x) {
  return stddev(x) / std::sqrt(static_cast<double>(x.size()));
}

inline double skewness(std::span<const double> x) {
  const double m = mean(x);
  double m2 = 0, m3 = 0;
  for (double v : x) {
    const double d = v - m;
    m2 += d * d;
    m3 += d * d * d;
  }
  const auto n = static_cast<double>(x.size());
  m2 /= n;
  m3 /= n;
  return m3 / std::pow(m2, 1.5);
}

// Excess kurtosis: 0 for a normal distribution, positive for fat tails.
inline double excess_kurtosis(std::span<const double> x) {
  const double m = mean(x);
  double m2 = 0, m4 = 0;
  for (double v : x) {
    const double d2 = (v - m) * (v - m);
    m2 += d2;
    m4 += d2 * d2;
  }
  const auto n = static_cast<double>(x.size());
  m2 /= n;
  m4 /= n;
  return m4 / (m2 * m2) - 3.0;
}

inline double median(std::vector<double> x) {
  if (x.empty()) return std::numeric_limits<double>::quiet_NaN();
  const auto mid = x.begin() + static_cast<std::ptrdiff_t>(x.size() / 2);
  std::nth_element(x.begin(), mid, x.end());
  if (x.size() % 2) return *mid;
  return 0.5 * (*mid + *std::max_element(x.begin(), mid));
}

// Sample autocorrelation at lags 1..max_lag (index 0 holds lag 1).
inline std::vector<double> autocorrelation(std::span<const double> x, std::size_t max_lag) {
  std::vector<double> out;
  const double m = mean(x);
  double denom = 0;
  for (double v : x) denom += (v - m) * (v - m);
  for (std::size_t lag = 1; lag <= max_lag && lag < x.size(); ++lag) {
    double s = 0;
    for (std::size_t i = lag; i < x.size(); ++i) s += (x[i] - m) * (x[i - lag] - m);
    out.push_back(denom > 0 ? s / denom : 0.0);
  }
  return out;
}

// Hill estimator of the tail index alpha of |x|, from the k largest
// values: P(|X| > x) ~ x^-alpha. Smaller alpha means fatter tails; a
// normal distribution has no finite alpha, while daily stock returns sit
// around 3 ("the inverse cubic law").
inline double hill_tail_index(std::span<const double> x, std::size_t k) {
  std::vector<double> a;
  a.reserve(x.size());
  for (double v : x) {
    if (v != 0) a.push_back(std::abs(v));
  }
  if (k + 1 > a.size() || k == 0) return std::numeric_limits<double>::quiet_NaN();
  std::sort(a.begin(), a.end(), std::greater<>());
  const double threshold = a[k];
  double s = 0;
  for (std::size_t i = 0; i < k; ++i) s += std::log(a[i] / threshold);
  return static_cast<double>(k) / s;
}

// ---- regression ------------------------------------------------------------

struct Fit {
  double slope = 0, intercept = 0;
  double slope_se = 0;  // standard error of the slope
  double r2 = 0;
  std::size_t n = 0;
};

// Ordinary least squares y = intercept + slope * x.
inline Fit ols(std::span<const double> x, std::span<const double> y) {
  if (x.size() != y.size()) throw std::invalid_argument("ols: size mismatch");
  Fit f;
  f.n = x.size();
  if (f.n < 3) return f;
  const double mx = mean(x), my = mean(y);
  double sxx = 0, sxy = 0, syy = 0;
  for (std::size_t i = 0; i < f.n; ++i) {
    sxx += (x[i] - mx) * (x[i] - mx);
    sxy += (x[i] - mx) * (y[i] - my);
    syy += (y[i] - my) * (y[i] - my);
  }
  if (sxx == 0) return f;
  f.slope = sxy / sxx;
  f.intercept = my - f.slope * mx;
  const double sse = std::max(0.0, syy - f.slope * sxy);
  f.r2 = syy > 0 ? 1.0 - sse / syy : 0.0;
  f.slope_se = std::sqrt(sse / static_cast<double>(f.n - 2) / sxx);
  return f;
}

// Fits y = c * x^slope by least squares on logs (x, y > 0).
inline Fit power_law_fit(std::span<const double> x, std::span<const double> y) {
  std::vector<double> lx, ly;
  for (std::size_t i = 0; i < x.size(); ++i) {
    if (x[i] > 0 && y[i] > 0) {
      lx.push_back(std::log(x[i]));
      ly.push_back(std::log(y[i]));
    }
  }
  return ols(lx, ly);
}

// ---- market series ---------------------------------------------------------

// Mid prices at each sample. A sample with a one-sided or empty book
// repeats the previous mid (or uses the fundamental before the first).
inline std::vector<double> mids(std::span<const QuoteRecord> quotes) {
  std::vector<double> out;
  out.reserve(quotes.size());
  std::optional<double> last;
  for (const auto& q : quotes) {
    if (q.bid && q.ask) last = 0.5 * static_cast<double>(*q.bid + *q.ask);
    out.push_back(last ? *last : q.fundamental);
  }
  return out;
}

// Log returns over `step` samples, non-overlapping.
inline std::vector<double> log_returns(std::span<const double> prices, std::size_t step = 1) {
  std::vector<double> r;
  for (std::size_t i = step; i < prices.size(); i += step) {
    r.push_back(std::log(prices[i] / prices[i - step]));
  }
  return r;
}

inline std::vector<double> abs_values(std::span<const double> x) {
  std::vector<double> a(x.begin(), x.end());
  for (double& v : a) v = std::abs(v);
  return a;
}

struct Liquidity {
  double mean_spread = 0;      // ticks, over two-sided samples
  double median_spread = 0;
  double mean_top_depth = 0;   // lots at best bid + best ask
  double two_sided = 0;        // fraction of samples with both sides quoted
};

inline Liquidity liquidity(std::span<const QuoteRecord> quotes) {
  Liquidity l;
  std::vector<double> spreads;
  double depth = 0;
  for (const auto& q : quotes) {
    if (q.bid && q.ask) {
      spreads.push_back(static_cast<double>(*q.ask - *q.bid));
      depth += static_cast<double>(q.bid_qty + q.ask_qty);
    }
  }
  if (spreads.empty()) return l;
  l.mean_spread = mean(spreads);
  l.median_spread = median(spreads);
  l.mean_top_depth = depth / static_cast<double>(spreads.size());
  l.two_sided = static_cast<double>(spreads.size()) / static_cast<double>(quotes.size());
  return l;
}

// How far the market price sits from the true value: the root mean square
// of (mid - fundamental), in ticks. Lower means better price discovery.
inline double pricing_error(std::span<const QuoteRecord> quotes) {
  const auto m = mids(quotes);
  if (m.empty()) return std::numeric_limits<double>::quiet_NaN();
  double s = 0;
  for (std::size_t i = 0; i < m.size(); ++i) s += (m[i] - quotes[i].fundamental) * (m[i] - quotes[i].fundamental);
  return std::sqrt(s / static_cast<double>(m.size()));
}

// Kyle's lambda: the price impact of order flow. For each interval between
// consecutive samples, regresses the change in mid on the net signed volume
// traded in it (buyer-initiated minus seller-initiated). The slope is
// ticks of price change per lot of net demand; 1/lambda is market depth
// in Kyle's sense.
inline Fit kyle_lambda(std::span<const QuoteRecord> quotes, std::span<const TradeRecord> trades) {
  const auto m = mids(quotes);
  std::vector<double> flow, dp;
  std::size_t t = 0;
  for (std::size_t i = 1; i < quotes.size(); ++i) {
    double net = 0;
    while (t < trades.size() && trades[t].t <= quotes[i].t) {
      if (trades[t].t > quotes[i - 1].t) {
        const auto q = static_cast<double>(trades[t].qty);
        net += trades[t].aggressor == Side::Buy ? q : -q;
      }
      ++t;
    }
    flow.push_back(net);
    dp.push_back(m[i] - m[i - 1]);
  }
  return ols(flow, dp);
}

// The stylized facts of asset returns (Cont, 2001), measured on mid-price
// log returns at sample spacing `step`.
struct StylizedFacts {
  std::size_t n = 0;
  double kurtosis = 0;              // excess; > 0 means fat tails
  double kurtosis_coarse = 0;       // at 10x the horizon; should shrink
  double tail_index = 0;            // Hill, top 5% of |r|
  std::vector<double> acf_returns;  // should be ~0 beyond lag 1
  std::vector<double> acf_abs;      // should be positive and decay slowly
  double volatility = 0;            // stddev of returns
};

inline StylizedFacts stylized_facts(std::span<const QuoteRecord> quotes, std::size_t step = 1,
                                    std::size_t max_lag = 20) {
  StylizedFacts f;
  const auto m = mids(quotes);
  const auto r = log_returns(m, step);
  const auto rc = log_returns(m, step * 10);
  f.n = r.size();
  if (r.size() < 30) return f;
  f.kurtosis = excess_kurtosis(r);
  f.kurtosis_coarse = rc.size() >= 30 ? excess_kurtosis(rc) : std::numeric_limits<double>::quiet_NaN();
  f.tail_index = hill_tail_index(r, std::max<std::size_t>(10, r.size() / 20));
  f.acf_returns = autocorrelation(r, max_lag);
  const auto a = abs_values(r);
  f.acf_abs = autocorrelation(a, max_lag);
  f.volatility = stddev(r);
  return f;
}

}  // namespace lobsim::sim::stats

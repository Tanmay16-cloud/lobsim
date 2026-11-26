// Random numbers for the simulator.
//
// The standard library's engines are fully specified, but its
// distributions are not: std::normal_distribution gives different numbers
// on MSVC and libstdc++. A simulation should mean the same thing on every
// platform, so the generator and every distribution here are implemented
// directly. (Exact bit-for-bit agreement across platforms still relies on
// the platform's log/sqrt/cos, which can differ in the last bit.)
#pragma once

#include <cmath>
#include <cstdint>
#include <numbers>

namespace lobsim::sim {

// SplitMix64: used to expand one seed into well-mixed, independent seeds.
constexpr std::uint64_t splitmix64(std::uint64_t& state) noexcept {
  std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

// xoshiro256**: small, fast, and statistically strong (Blackman & Vigna).
class Rng {
 public:
  // Stream `stream` of seed `seed`. Different streams of one seed are
  // independent, so each agent can own one without affecting the others.
  explicit Rng(std::uint64_t seed, std::uint64_t stream = 0) {
    std::uint64_t sm = seed ^ (stream * 0xD1B54A32D192ED03ull);
    for (auto& w : s_) w = splitmix64(sm);
  }

  std::uint64_t next() noexcept {
    const std::uint64_t result = rotl(s_[1] * 5, 7) * 9;
    const std::uint64_t t = s_[1] << 17;
    s_[2] ^= s_[0];
    s_[3] ^= s_[1];
    s_[1] ^= s_[2];
    s_[0] ^= s_[3];
    s_[2] ^= t;
    s_[3] = rotl(s_[3], 45);
    return result;
  }

  // Uniform in [0, 1), 53 random bits.
  double uniform() noexcept { return static_cast<double>(next() >> 11) * 0x1.0p-53; }

  // Uniform integer in [lo, hi]. Lemire's multiply-shift; the bias is below
  // 2^-32 for any range a simulation uses.
  std::int64_t uniform_int(std::int64_t lo, std::int64_t hi) noexcept {
    const auto range = static_cast<std::uint64_t>(hi - lo) + 1;
    const auto x = next() >> 32;
    return lo + static_cast<std::int64_t>((x * range) >> 32);
  }

  bool bernoulli(double p) noexcept { return uniform() < p; }

  // Exponential with the given mean.
  double exponential(double mean) noexcept { return -mean * std::log1p(-uniform()); }

  // Standard normal by Box-Muller (one value per call; the pair's second
  // half is discarded so the stream position never depends on history).
  double normal() noexcept {
    const double u1 = 1.0 - uniform();  // (0, 1]
    const double u2 = uniform();
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * std::numbers::pi * u2);
  }

  // Pareto with minimum xm and tail index alpha: P(X > x) = (xm / x)^alpha.
  double pareto(double xm, double alpha) noexcept {
    return xm * std::pow(1.0 - uniform(), -1.0 / alpha);
  }

  // Poisson count with mean lambda (Knuth's method; fine for small lambda).
  int poisson(double lambda) noexcept {
    const double limit = std::exp(-lambda);
    int k = 0;
    for (double p = uniform(); p > limit; p *= uniform()) ++k;
    return k;
  }

 private:
  static constexpr std::uint64_t rotl(std::uint64_t x, int k) noexcept {
    return (x << k) | (x >> (64 - k));
  }
  std::uint64_t s_[4];
};

}  // namespace lobsim::sim

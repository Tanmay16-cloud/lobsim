// Cycle-accurate timing and a log-linear latency histogram.
#pragma once

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define LOBSIM_HAVE_TSC 1
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define LOBSIM_HAVE_TSC 1
#endif

namespace lobsim {

// Reads the CPU's timestamp counter: about 20 cycles, versus hundreds for
// an OS clock call, so timing a ~100 ns operation barely disturbs it. The
// fences stop the CPU from moving the read across the code being timed.
// On non-x86 targets it falls back to the steady clock in nanoseconds.
inline std::uint64_t cycles() noexcept {
#ifdef LOBSIM_HAVE_TSC
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
#else
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
#endif
}

// Measures how many cycles() ticks make a nanosecond by timing a busy wait
// against the steady clock. Modern x86 CPUs have an invariant TSC, which
// ticks at a constant rate whatever the current clock speed.
inline double cycles_per_ns(std::chrono::milliseconds window = std::chrono::milliseconds(100)) {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  const std::uint64_t c0 = cycles();
  while (clock::now() - t0 < window) {
  }
  const std::uint64_t c1 = cycles();
  const auto ns = std::chrono::duration<double, std::nano>(clock::now() - t0).count();
  return static_cast<double>(c1 - c0) / ns;
}

// A histogram of non-negative integer samples with constant relative
// precision, in the style of HdrHistogram. Values below 128 get their own
// bucket. Above that, each power-of-two range is split into 64 buckets, so
// a reported value is within 1/64 (about 1.6%) of the true one. Recording
// is a few arithmetic instructions and never allocates; the bucket array
// covers the whole 64-bit range and takes about 30 KB.
class LatencyHistogram {
 public:
  LatencyHistogram() : counts_(kBuckets, 0) {}

  void record(std::uint64_t v) noexcept {
    ++counts_[bucket(v)];
    ++total_;
    sum_ += static_cast<double>(v);
    min_ = std::min(min_, v);
    max_ = std::max(max_, v);
  }

  void merge(const LatencyHistogram& o) {
    for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += o.counts_[i];
    total_ += o.total_;
    sum_ += o.sum_;
    min_ = std::min(min_, o.min_);
    max_ = std::max(max_, o.max_);
  }

  void clear() {
    std::fill(counts_.begin(), counts_.end(), 0);
    total_ = 0;
    sum_ = 0;
    min_ = std::numeric_limits<std::uint64_t>::max();
    max_ = 0;
  }

  // The smallest bucket upper bound at or below which a fraction q of the
  // samples fall, capped at the true maximum. q in [0, 1].
  std::uint64_t percentile(double q) const noexcept {
    if (total_ == 0) return 0;
    const auto rank = std::max<std::uint64_t>(
        1, static_cast<std::uint64_t>(q * static_cast<double>(total_) + 0.5));
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i) {
      seen += counts_[i];
      if (seen >= rank) return std::min(upper_bound(i), max_);
    }
    return max_;
  }

  std::uint64_t count() const noexcept { return total_; }
  std::uint64_t min() const noexcept { return total_ ? min_ : 0; }
  std::uint64_t max() const noexcept { return max_; }
  double mean() const noexcept { return total_ ? sum_ / static_cast<double>(total_) : 0; }

  // Bucket arithmetic, public for tests.
  static constexpr std::size_t kLinear = 128;  // values below this are exact
  static constexpr std::size_t kSub = 64;      // buckets per power of two above
  static constexpr std::size_t kBuckets = kLinear + (64 - 7) * kSub;

  static std::size_t bucket(std::uint64_t v) noexcept {
    if (v < kLinear) return static_cast<std::size_t>(v);
    // Shift v so that it lands in [64, 128): its top 7 bits.
    const int shift = std::bit_width(v) - 7;
    return kLinear + static_cast<std::size_t>(shift - 1) * kSub +
           static_cast<std::size_t>((v >> shift) - kSub);
  }

  // Largest value that maps to bucket i.
  static std::uint64_t upper_bound(std::size_t i) noexcept {
    if (i < kLinear) return i;
    const std::size_t shift = (i - kLinear) / kSub + 1;
    const std::uint64_t top = (i - kLinear) % kSub + kSub;
    return ((top + 1) << shift) - 1;
  }

 private:
  std::vector<std::uint64_t> counts_;
  std::uint64_t total_ = 0;
  double sum_ = 0;
  std::uint64_t min_ = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t max_ = 0;
};

}  // namespace lobsim

// Order book benchmark: throughput and per-request latency percentiles for
// each price-level layout, on two workloads.
//
//   top-of-book  Limit orders within 20 ticks of a random-walking mid
//                price, as on a liquid instrument. Few, hot levels.
//   wide         Limit orders spread over 2,000 ticks either side, so new
//                levels are created and destroyed deep in the book.
//
// Both mix passive limits (8% of them marketable), cancels of live orders,
// modifies, and market orders. Each workload is generated before timing
// starts. Every configuration runs twice on a fresh book: once untimed for
// throughput, then once reading the cycle counter around each request for
// the latency distribution. Latencies include about one timer read of
// overhead, reported separately.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "lobsim/latency.hpp"
#include "lobsim/order_book.hpp"

using namespace lobsim;

namespace {

enum Kind : std::uint8_t { kLimit, kMarket, kCancel, kModify, kKinds };

struct Request {
  Kind kind;
  Side side;
  OrderId id;
  Price price;
  Qty qty;
};

struct CountingListener : NullListener {
  std::uint64_t trades = 0;
  void on_trade(const Trade&) { ++trades; }
};

std::vector<Request> make_workload(std::size_t n, int spread, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> pct(0, 99), offset(0, spread), qty(1, 100);
  std::vector<Request> out;
  out.reserve(n);
  std::vector<OrderId> live;  // approximate: may include ids that already filled
  Price mid = 100'000;
  OrderId next = 1;
  auto passive_price = [&](Side side) {
    const int off = offset(rng);
    const int cross = pct(rng) < 8 ? 25 : 0;
    return side == Side::Buy ? mid - off + cross : mid + off - cross;
  };
  for (std::size_t i = 0; i < n; ++i) {
    if (pct(rng) < 10) mid += pct(rng) < 50 ? -1 : 1;
    const int r = pct(rng);
    const Side side = pct(rng) < 50 ? Side::Buy : Side::Sell;
    if (r < 50 || live.empty()) {
      out.push_back({kLimit, side, next, passive_price(side), qty(rng)});
      live.push_back(next++);
    } else if (r < 85) {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const std::size_t k = pick(rng);
      out.push_back({kCancel, side, live[k], 0, 0});
      live[k] = live.back();
      live.pop_back();
    } else if (r < 95) {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      // The side is a guess; a modify keeps the order's real side anyway.
      out.push_back({kModify, side, live[pick(rng)], passive_price(side), qty(rng)});
    } else {
      out.push_back({kMarket, side, next++, 0, qty(rng)});
    }
  }
  return out;
}

template <class Book>
inline void apply(Book& book, const Request& r) {
  switch (r.kind) {
    case kLimit: book.add_limit(r.id, r.side, r.price, r.qty); break;
    case kMarket: book.add_market(r.id, r.side, r.qty); break;
    case kCancel: book.cancel(r.id); break;
    case kModify: book.modify(r.id, r.price, r.qty); break;
    default: break;
  }
}

struct Result {
  double mreq_per_s = 0;
  LatencyHistogram hist[kKinds];
  LatencyHistogram all;
  std::size_t resting = 0, levels = 0;
};

template <class Levels>
Result run(const std::vector<Request>& work) {
  Result res;
  {
    CountingListener listener;
    OrderBook<CountingListener, Levels> book(listener);
    book.reserve(1 << 20);
    const auto start = std::chrono::steady_clock::now();
    for (const Request& r : work) apply(book, r);
    const auto secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    res.mreq_per_s = static_cast<double>(work.size()) / secs / 1e6;
    res.resting = book.order_count();
    res.levels = book.level_count(Side::Buy) + book.level_count(Side::Sell);
  }
  {
    CountingListener listener;
    OrderBook<CountingListener, Levels> book(listener);
    book.reserve(1 << 20);
    for (const Request& r : work) {
      const std::uint64_t t0 = cycles();
      apply(book, r);
      const std::uint64_t t1 = cycles();
      res.hist[r.kind].record(t1 - t0);
    }
  }
  for (const auto& h : res.hist) res.all.merge(h);
  return res;
}

void print_row(const char* layout, const Result& r, double cpn) {
  auto ns = [cpn](std::uint64_t c) { return static_cast<double>(c) / cpn; };
  std::printf("  %-14s %7.2f   ", layout, r.mreq_per_s);
  for (const auto* h : {&r.all, &r.hist[kLimit], &r.hist[kCancel], &r.hist[kMarket]}) {
    std::printf("%5.0f %5.0f %6.0f    ", ns(h->percentile(0.5)), ns(h->percentile(0.99)),
                ns(h->percentile(0.999)));
  }
  std::printf("%8zu %6zu\n", r.resting, r.levels);
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
  const double cpn = cycles_per_ns();

  // Cost of the timing itself: two back-to-back counter reads.
  LatencyHistogram overhead;
  for (int i = 0; i < 1'000'000; ++i) {
    const std::uint64_t t0 = cycles();
    const std::uint64_t t1 = cycles();
    overhead.record(t1 - t0);
  }
  std::printf("timer: %.2f cycles/ns, read overhead p50 %.0f ns\n\n", cpn,
              static_cast<double>(overhead.percentile(0.5)) / cpn);

  struct Spec {
    const char* name;
    int spread;
  };
  for (const Spec& spec : {Spec{"top-of-book", 20}, Spec{"wide", 2000}}) {
    const auto work = make_workload(n, spec.spread, 42);
    std::printf("workload %s: %zu requests (latencies in ns: p50 p99 p99.9)\n", spec.name, n);
    std::printf("  %-14s %7s   %-21s %-21s %-21s %-21s %8s %6s\n", "layout", "Mreq/s", "all",
                "limit", "cancel", "market", "resting", "levels");
    print_row("sorted-vector", run<SortedVectorLevels>(work), cpn);
    print_row("array", run<ArrayLevels>(work), cpn);
    print_row("std::map", run<MapLevels>(work), cpn);
    std::printf("\n");
  }
  return 0;
}

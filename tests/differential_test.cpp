// Differential testing: drive OrderBook and the obviously-correct NaiveBook
// with the same long random sequence of requests and require, after every
// request:
//   * identical execution reports,
//   * identical resting orders in identical priority order,
//   * identical waiting stops and last trade price, and
//   * that the L1, L2 and L3 views rebuilt from the engine's market data
//     alone match the engine's own book exactly.

#include <gtest/gtest.h>

#include <random>
#include <sstream>
#include <typeinfo>

#include "lobsim/market_data.hpp"
#include "lobsim/order_book.hpp"
#include "support.hpp"

namespace lobsim {
namespace {

using test::NaiveBook;
using test::Recorder;

// Records execution reports and feeds market data into rebuilt books.
struct FeedListener : Recorder {
  DepthBook l2;
  OrderFeedBook l3;
  void on_level(Side s, Price p, Qty q, std::uint32_t n) { l2.on_level(s, p, q, n); }
  void on_order_added(OrderId id, Side s, Price p, Qty q) { l3.on_order_added(id, s, p, q); }
  void on_order_updated(OrderId id, Qty q) { l3.on_order_updated(id, q); }
  void on_order_removed(OrderId id) { l3.on_order_removed(id); }
};

struct Workload {
  Price lo, hi;  // price band; a narrow band forces lots of crossing
  Qty max_qty;
  int steps;
  bool exotic;   // use the full set of order types and options
};

std::ostream& operator<<(std::ostream& os, const NewOrder& r) {
  return os << "submit id=" << r.id << " side=" << int(r.side) << " qty=" << r.qty
            << " type=" << int(r.type) << " tif=" << int(r.tif) << " px=" << r.price
            << " stop=" << r.stop_price << " display=" << r.display
            << " post_only=" << r.post_only << " owner=" << r.owner << " stp=" << int(r.stp);
}

template <class Levels>
void run(std::uint64_t seed, const Workload& w) {
  std::mt19937_64 rng(seed);
  auto uniform = [&]<class T>(T lo, T hi) { return std::uniform_int_distribution<T>(lo, hi)(rng); };
  auto chance = [&](int pct) { return uniform(0, 99) < pct; };

  FeedListener fast_rec;
  Recorder ref_rec;
  OrderBook<FeedListener, Levels> fast(fast_rec, BookOptions{.max_price = 1 << 14});
  NaiveBook<Recorder> ref(ref_rec);
  OrderId next_id = 1;
  std::ostringstream trace;  // recent requests, printed on failure

  for (int step = 0; step < w.steps; ++step) {
    const int op = uniform(0, 99);
    const Side side = chance(50) ? Side::Buy : Side::Sell;
    auto live = ref.live_ids();
    // Most requests target a live order; a few target unknown ids.
    auto pick_id = [&]() -> OrderId {
      if (live.empty() || chance(5)) return uniform(OrderId{1}, next_id + 5);
      return live[uniform(std::size_t{0}, live.size() - 1)];
    };
    auto qty = [&]() -> Qty { return chance(2) ? 0 : uniform(Qty{1}, w.max_qty); };

    if (op < 58) {
      NewOrder r{.id = chance(2) ? pick_id() : next_id++, .side = side, .qty = qty(),
                 .price = uniform(w.lo, w.hi)};
      if (w.exotic) {
        const int kind = uniform(0, 99);
        if (kind < 10) {
          r.type = OrderType::Market;
        } else if (kind < 16) {
          r.type = OrderType::Stop;
        } else if (kind < 22) {
          r.type = OrderType::StopLimit;
        }
        if (is_stop(r.type)) r.stop_price = uniform(w.lo, w.hi);
        const int tif = uniform(0, 99);
        r.tif = tif < 75 ? TimeInForce::GTC : tif < 88 ? TimeInForce::IOC : TimeInForce::FOK;
        if (chance(15)) r.display = uniform(Qty{1}, std::max<Qty>(1, w.max_qty / 3));
        if (chance(10)) r.post_only = true;
        if (chance(1)) r.price = 0;
        if (chance(1)) r.display = -1;
        r.owner = static_cast<OwnerId>(uniform(0, 3));
        r.stp = static_cast<StpMode>(uniform(0, 3));
      } else if (op < 8) {
        r.type = OrderType::Market;
      }
      trace << r << '\n';
      fast.submit(r);
      ref.submit(r);
    } else if (op < 82) {
      OrderId id = pick_id();
      trace << "cancel " << id << '\n';
      fast.cancel(id);
      ref.cancel(id);
    } else {
      OrderId id = pick_id();
      Price px = uniform(w.lo, w.hi);
      Qty q = qty();
      if (auto o = fast.find(id); o && chance(50)) {
        px = o->price;  // exercise in-place changes
        if (chance(50) && o->qty > 1) q = uniform(Qty{1}, o->qty);
      }
      trace << "modify " << id << ' ' << px << ' ' << q << '\n';
      fast.modify(id, px, q);
      ref.modify(id, px, q);
    }

    const auto where = [&] {
      std::ostringstream os;
      os << "seed " << seed << " step " << step << "\nrecent requests:\n" << trace.str();
      return os.str();
    };
    ASSERT_NO_THROW(fast.check_invariants()) << where();
    ASSERT_EQ(fast_rec.events, ref_rec.events) << where();
    ASSERT_EQ(fast.stop_count(), ref.stop_count()) << where();
    ASSERT_EQ(fast.last_trade_price(), ref.last_trade_price()) << where();
    for (Side s : {Side::Buy, Side::Sell}) {
      std::vector<OrderView> got;
      fast.for_each_order(s, [&](const OrderView& o) { got.push_back(o); });
      ASSERT_EQ(got, ref.snapshot(s)) << where();

      // L3: the rebuilt book shows the same visible orders in the same order.
      std::vector<OrderView> visible;
      for (const auto& o : got) visible.push_back({o.id, o.side, o.price, o.visible, o.visible});
      ASSERT_EQ(fast_rec.l3.orders(s), visible) << where();

      // L2: the same aggregated depth.
      ASSERT_EQ(fast_rec.l2.depth(s, SIZE_MAX), fast.depth(s, SIZE_MAX)) << where();
    }
    // L1: the same best prices.
    const Quote q = fast_rec.l2.top();
    ASSERT_EQ(q.bid, fast.best_bid()) << where();
    ASSERT_EQ(q.ask, fast.best_ask()) << where();

    fast_rec.events.clear();
    ref_rec.events.clear();
    if (step % 32 == 0) trace.str("");  // keep the failure trace short
  }
}

// Every level layout must behave identically.
void run_layouts(std::uint64_t seed, const Workload& w) {
  run<SortedVectorLevels>(seed, w);
  if (::testing::Test::HasFatalFailure()) return;
  run<ArrayLevels>(seed, w);
  if (::testing::Test::HasFatalFailure()) return;
  run<MapLevels>(seed, w);
}

TEST(Differential, NarrowBandHeavyCrossing) {
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    run_layouts(seed, {95, 105, 20, 5000, false});
    if (HasFatalFailure()) return;
  }
}

TEST(Differential, WideBandDeepBook) {
  for (std::uint64_t seed = 100; seed <= 105; ++seed) {
    run_layouts(seed, {1, 1000, 100, 5000, false});
    if (HasFatalFailure()) return;
  }
}

TEST(Differential, TinyBandSingleLots) {
  for (std::uint64_t seed = 200; seed <= 220; ++seed) {
    run_layouts(seed, {1, 3, 2, 3000, false});
    if (HasFatalFailure()) return;
  }
}

TEST(Differential, AllOrderTypesNarrowBand) {
  for (std::uint64_t seed = 300; seed <= 340; ++seed) {
    run_layouts(seed, {95, 105, 20, 5000, true});
    if (HasFatalFailure()) return;
  }
}

TEST(Differential, AllOrderTypesTinyBand) {
  for (std::uint64_t seed = 400; seed <= 440; ++seed) {
    run_layouts(seed, {1, 4, 6, 4000, true});
    if (HasFatalFailure()) return;
  }
}

TEST(Differential, AllOrderTypesWideBand) {
  for (std::uint64_t seed = 500; seed <= 510; ++seed) {
    run_layouts(seed, {1, 200, 50, 5000, true});
    if (HasFatalFailure()) return;
  }
}

}  // namespace
}  // namespace lobsim

// Tests for the performance data structures: IdMap, the level stores and
// LatencyHistogram, each checked against a simple standard-library model.

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

#include "lobsim/id_map.hpp"
#include "lobsim/latency.hpp"
#include "lobsim/levels.hpp"
#include "lobsim/order_book.hpp"
#include "support.hpp"

namespace lobsim {
namespace {

// ---- IdMap ----------------------------------------------------------------

TEST(IdMap, BasicOperations) {
  IdMap<int> m;
  int a = 1, b = 2;
  EXPECT_EQ(m.find(5), nullptr);
  m.insert(5, &a);
  m.insert(6, &b);
  EXPECT_EQ(m.find(5), &a);
  EXPECT_EQ(m.find(6), &b);
  EXPECT_TRUE(m.erase(5));
  EXPECT_FALSE(m.erase(5));
  EXPECT_EQ(m.find(5), nullptr);
  EXPECT_EQ(m.find(6), &b);
  EXPECT_EQ(m.size(), 1u);
}

TEST(IdMap, ReserveThenInsertDoesNotRehash) {
  IdMap<int> m;
  m.reserve(1000);
  const auto cap = m.capacity();
  EXPECT_GE(cap, 1000u);
  int x = 0;
  for (OrderId k = 0; k < 1000; ++k) m.insert(k, &x);
  EXPECT_EQ(m.capacity(), cap);
}

// Random inserts and erases against std::unordered_map. Keys come from a
// small range so probe runs are long and wrap around the table, which
// exercises every branch of backward-shift deletion.
TEST(IdMap, MatchesStdUnorderedMapUnderChurn) {
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    std::mt19937_64 rng(seed);
    IdMap<int> m;
    std::unordered_map<OrderId, int*> ref;
    std::vector<int> values(512);
    const OrderId key_range = seed % 2 ? 300 : 1u << 30;
    for (int step = 0; step < 50'000; ++step) {
      OrderId k = rng() % key_range;
      if (seed % 3 == 0) k <<= 20;  // ids that differ only in high bits
      int* v = &values[rng() % values.size()];
      if (rng() % 2 && !ref.contains(k)) {
        m.insert(k, v);
        ref[k] = v;
      } else {
        ASSERT_EQ(m.erase(k), ref.erase(k) == 1) << "seed " << seed << " step " << step;
      }
      if (step % 97 == 0) {
        ASSERT_EQ(m.size(), ref.size());
        for (const auto& [rk, rv] : ref) ASSERT_EQ(m.find(rk), rv) << "seed " << seed;
      }
      OrderId probe = rng() % key_range;
      auto it = ref.find(probe);
      ASSERT_EQ(m.find(probe), it == ref.end() ? nullptr : it->second);
    }
  }
}

// ---- level stores ---------------------------------------------------------

template <class Store>
class LevelStoreTest : public ::testing::Test {};
using Stores = ::testing::Types<SortedVectorLevels, MapLevels, ArrayLevels>;
TYPED_TEST_SUITE(LevelStoreTest, Stores);

// Random inserts and erases against a std::set of prices, comparing best()
// and full best-to-worst iteration. Prices are clustered within one bitmap
// word, spread across many words, and placed on word and summary
// boundaries, so ArrayLevels has to search across empty regions.
TYPED_TEST(LevelStoreTest, MatchesOrderedSet) {
  const Price max_price = (1 << 16) - 1;
  for (Side side : {Side::Buy, Side::Sell}) {
    for (std::uint64_t seed = 1; seed <= 6; ++seed) {
      std::mt19937_64 rng(seed);
      TypeParam store(side, BookOptions{.max_price = max_price});
      std::map<Price, std::unique_ptr<detail::Level>> owned;
      std::set<Price> ref;
      auto random_price = [&]() -> Price {
        switch (rng() % 4) {
          case 0: return static_cast<Price>(1 + rng() % 60);                 // one word
          case 1: return static_cast<Price>(1 + rng() % max_price);          // anywhere
          case 2: return static_cast<Price>(64 * (1 + rng() % 1000) - rng() % 2);  // word edges
          default: return static_cast<Price>(std::min<std::uint64_t>(
              max_price, 4096 * (1 + rng() % 15) + rng() % 3 - 1));          // summary edges
        }
      };
      for (int step = 0; step < 4000; ++step) {
        const Price p = random_price();
        ASSERT_TRUE(store.valid(p));
        if (rng() % 2) {
          detail::Level* l = store.find_or_insert(p, [&] {
            auto lvl = std::make_unique<detail::Level>(detail::Level{p, 0, 0, nullptr, nullptr});
            auto* raw = lvl.get();
            owned[p] = std::move(lvl);
            return raw;
          });
          ASSERT_EQ(l->price, p);
          ref.insert(p);
        } else if (ref.contains(p)) {
          store.erase(owned[p].get());
          ref.erase(p);
        }
        ASSERT_EQ(store.size(), ref.size());
        if (ref.empty()) {
          ASSERT_EQ(store.best(), nullptr);
        } else {
          const Price want = side == Side::Buy ? *ref.rbegin() : *ref.begin();
          ASSERT_EQ(store.best()->price, want) << "seed " << seed << " step " << step;
        }
        if (step % 50 == 0) {
          std::vector<Price> got, expect;
          store.for_each([&](const detail::Level* l) {
            got.push_back(l->price);
            return true;
          });
          if (side == Side::Buy) {
            expect.assign(ref.rbegin(), ref.rend());
          } else {
            expect.assign(ref.begin(), ref.end());
          }
          ASSERT_EQ(got, expect) << "seed " << seed << " step " << step;
        }
      }
    }
  }
}

TEST(ArrayLevels, BookRejectsPricesOutOfRange) {
  test::Recorder rec;
  OrderBook<test::Recorder, ArrayLevels> book(rec, BookOptions{.max_price = 1000});
  book.add_limit(1, Side::Buy, 1000, 5);
  book.add_limit(2, Side::Buy, 1001, 5);
  book.modify(1, 5000, 5);
  using test::Event;
  EXPECT_EQ(rec.events,
            (std::vector<Event>{{Event::Accept, 1},
                                {Event::Reject, 2, 0, 0, 0, int(RejectReason::InvalidPrice)},
                                {Event::Reject, 1, 0, 0, 0, int(RejectReason::InvalidPrice)}}));
  book.check_invariants();
}

TEST(ArrayLevels, BestJumpsAcrossLargeGaps) {
  ArrayLevels asks(Side::Sell, BookOptions{.max_price = (1 << 20) - 1});
  std::vector<std::unique_ptr<detail::Level>> owned;
  for (Price p : {Price{5}, Price{70'000}, Price{1'000'000}}) {
    owned.push_back(std::make_unique<detail::Level>(detail::Level{p, 0, 0, nullptr, nullptr}));
    asks.find_or_insert(p, [&] { return owned.back().get(); });
  }
  EXPECT_EQ(asks.best()->price, 5);
  asks.erase(owned[0].get());
  EXPECT_EQ(asks.best()->price, 70'000);
  asks.erase(owned[1].get());
  EXPECT_EQ(asks.best()->price, 1'000'000);
  asks.erase(owned[2].get());
  EXPECT_EQ(asks.best(), nullptr);
}

// ---- LatencyHistogram -----------------------------------------------------

TEST(LatencyHistogram, BucketsAreMonotoneAndTight) {
  using H = LatencyHistogram;
  std::size_t prev = 0;
  for (std::uint64_t v = 0; v < 200'000; ++v) {
    const std::size_t b = H::bucket(v);
    ASSERT_GE(b, prev);
    ASSERT_LT(b, H::kBuckets);
    ASSERT_GE(H::upper_bound(b), v);
    // Relative error of reporting the bucket's upper bound: at most 1/64.
    ASSERT_LE(static_cast<double>(H::upper_bound(b) - v), static_cast<double>(v) / 64.0 + 1e-9);
    prev = b;
  }
  EXPECT_LT(H::bucket(UINT64_MAX), H::kBuckets);
}

TEST(LatencyHistogram, Percentiles) {
  LatencyHistogram h;
  for (std::uint64_t v = 1; v <= 1000; ++v) h.record(v);
  EXPECT_EQ(h.count(), 1000u);
  EXPECT_EQ(h.min(), 1u);
  EXPECT_EQ(h.max(), 1000u);
  EXPECT_DOUBLE_EQ(h.mean(), 500.5);
  auto near = [](std::uint64_t got, double want) {
    return std::abs(static_cast<double>(got) - want) <= want / 64.0 + 1;
  };
  EXPECT_TRUE(near(h.percentile(0.5), 500));
  EXPECT_TRUE(near(h.percentile(0.99), 990));
  EXPECT_TRUE(near(h.percentile(0.999), 999));
  EXPECT_EQ(h.percentile(1.0), 1000u);
  LatencyHistogram other;
  other.record(1'000'000);
  h.merge(other);
  EXPECT_EQ(h.max(), 1'000'000u);
  EXPECT_EQ(h.percentile(1.0), 1'000'000u);
}

TEST(LatencyHistogram, CyclesAdvance) {
  const auto a = cycles();
  const auto b = cycles();
  EXPECT_GE(b, a);
  EXPECT_GT(cycles_per_ns(std::chrono::milliseconds(10)), 0.0);
}

}  // namespace
}  // namespace lobsim

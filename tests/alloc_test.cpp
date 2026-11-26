// Proves the hot path does not allocate.
//
// This file replaces the global operator new and delete with versions that
// count calls while a flag is set, so it is built into its own test binary.
// After reserve(), a long mixed workload (limit, market, IOC, FOK, iceberg,
// post-only, self-trade prevention, cancel, modify) must run with zero heap
// allocations. As a control, the same workload on the std::map level
// layout, which allocates a tree node per new price level, must be caught
// allocating; otherwise the counter itself would be suspect.

#include <gtest/gtest.h>

#include <cstdlib>
#include <new>
#include <random>
#include <vector>

#include "lobsim/order_book.hpp"

namespace {
bool g_counting = false;
std::size_t g_allocations = 0;

void* counted_alloc(std::size_t n) {
  if (g_counting) ++g_allocations;
  if (void* p = std::malloc(n == 0 ? 1 : n)) return p;
  throw std::bad_alloc();
}

void* counted_aligned_alloc(std::size_t n, std::align_val_t al) {
  if (g_counting) ++g_allocations;
  const auto a = static_cast<std::size_t>(al);
#ifdef _MSC_VER
  if (void* p = _aligned_malloc(n == 0 ? 1 : n, a)) return p;
#else
  if (void* p = std::aligned_alloc(a, (n + a - 1) / a * a)) return p;
#endif
  throw std::bad_alloc();
}

void aligned_free(void* p) noexcept {
#ifdef _MSC_VER
  _aligned_free(p);
#else
  std::free(p);
#endif
}
}  // namespace

void* operator new(std::size_t n) { return counted_alloc(n); }
void* operator new[](std::size_t n) { return counted_alloc(n); }
void* operator new(std::size_t n, std::align_val_t al) { return counted_aligned_alloc(n, al); }
void* operator new[](std::size_t n, std::align_val_t al) { return counted_aligned_alloc(n, al); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { aligned_free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { aligned_free(p); }

namespace lobsim {
namespace {

constexpr std::size_t kCapacity = 1 << 17;

// Generates the workload up front, so generating it is not counted.
std::vector<std::pair<int, NewOrder>> workload(std::uint64_t seed, int n) {
  std::mt19937_64 rng(seed);
  auto pct = [&] { return static_cast<int>(rng() % 100); };
  std::vector<std::pair<int, NewOrder>> out;  // first: 0 submit, 1 cancel, 2 modify
  OrderId next = 1;
  for (int i = 0; i < n; ++i) {
    const Side side = pct() < 50 ? Side::Buy : Side::Sell;
    const int op = pct();
    NewOrder r{.id = next, .side = side, .qty = 1 + static_cast<Qty>(rng() % 50),
               .price = 900 + static_cast<Price>(rng() % 200)};
    if (op < 55) {
      const int kind = pct();
      if (kind < 10) r.type = OrderType::Market;
      if (kind >= 10 && kind < 20) r.tif = TimeInForce::IOC;
      if (kind >= 20 && kind < 25) r.tif = TimeInForce::FOK;
      if (kind >= 30 && kind < 40) r.display = 5;
      if (kind >= 40 && kind < 45) r.post_only = true;
      r.owner = static_cast<OwnerId>(rng() % 4);
      r.stp = static_cast<StpMode>(rng() % 4);
      ++next;
      out.push_back({0, r});
    } else {
      r.id = 1 + rng() % next;  // may already be gone; rejects are fine
      out.push_back({op < 85 ? 1 : 2, r});
    }
  }
  return out;
}

template <class Levels>
std::size_t allocations_during_workload() {
  NullListener listener;
  OrderBook<NullListener, Levels> book(listener, BookOptions{.max_price = 4095});
  book.reserve(kCapacity);
  const auto work = workload(7, 300'000);
  g_allocations = 0;
  g_counting = true;
  for (const auto& [op, r] : work) {
    switch (op) {
      case 0: book.submit(r); break;
      case 1: book.cancel(r.id); break;
      default: book.modify(r.id, r.price, r.qty); break;
    }
  }
  g_counting = false;
  EXPECT_LT(book.order_count(), kCapacity);  // the workload stayed within the reservation
  return g_allocations;
}

TEST(Allocation, CounterSeesAllocations) {
  g_allocations = 0;
  g_counting = true;
  auto* p = new int(5);
  auto* q = new std::vector<int>(10);
  g_counting = false;
  delete p;
  delete q;
  EXPECT_GE(g_allocations, 3u);  // the int, the vector, its buffer (+ debug proxies)
}

TEST(Allocation, SortedVectorLayoutIsAllocationFree) {
  EXPECT_EQ(allocations_during_workload<SortedVectorLevels>(), 0u);
}

TEST(Allocation, ArrayLayoutIsAllocationFree) {
  EXPECT_EQ(allocations_during_workload<ArrayLevels>(), 0u);
}

TEST(Allocation, MapLayoutAllocatesAsExpected) {
  EXPECT_GT(allocations_during_workload<MapLevels>(), 0u);
}

}  // namespace
}  // namespace lobsim

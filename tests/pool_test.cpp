#include "lobsim/pool.hpp"

#include <gtest/gtest.h>

#include <set>
#include <vector>

namespace lobsim {
namespace {

struct Item {
  int a;
  double b;
};

TEST(ObjectPool, CreateDestroyRecyclesSlots) {
  ObjectPool<Item> pool(4);
  Item* x = pool.create(1, 2.0);
  EXPECT_EQ(x->a, 1);
  EXPECT_EQ(pool.live(), 1u);
  pool.destroy(x);
  EXPECT_EQ(pool.live(), 0u);
  Item* y = pool.create(3, 4.0);
  EXPECT_EQ(y, x);  // the freed slot is reused first
  EXPECT_EQ(y->a, 3);
}

TEST(ObjectPool, GrowsAndKeepsAddressesStable) {
  ObjectPool<Item> pool(8);
  std::vector<Item*> items;
  for (int i = 0; i < 100; ++i) items.push_back(pool.create(i, 0.0));
  EXPECT_EQ(pool.capacity(), 104u);
  std::set<Item*> distinct(items.begin(), items.end());
  EXPECT_EQ(distinct.size(), items.size());
  for (int i = 0; i < 100; ++i) EXPECT_EQ(items[i]->a, i);  // nothing moved
}

TEST(ObjectPool, ReserveAvoidsLaterGrowth) {
  ObjectPool<Item> pool(16);
  pool.reserve(100);
  const auto cap = pool.capacity();
  EXPECT_GE(cap, 100u);
  for (int i = 0; i < 100; ++i) pool.create(i, 0.0);
  EXPECT_EQ(pool.capacity(), cap);
}

}  // namespace
}  // namespace lobsim

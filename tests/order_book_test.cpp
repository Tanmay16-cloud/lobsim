#include "lobsim/order_book.hpp"

#include <gtest/gtest.h>

#include "support.hpp"

namespace lobsim {
namespace {

using test::Event;
using test::Recorder;

constexpr int kBuy = static_cast<int>(Side::Buy);
constexpr int kSell = static_cast<int>(Side::Sell);

Event accept(OrderId id) { return {Event::Accept, id}; }
Event fill(OrderId taker, OrderId maker, Price px, Qty q, int side) {
  return {Event::Fill, taker, maker, px, q, side};
}
Event cancelled(OrderId id, Qty q, CancelReason r = CancelReason::Requested) {
  return {Event::Cancel, id, 0, 0, q, static_cast<int>(r)};
}
Event rejected(OrderId id, RejectReason r) {
  return {Event::Reject, id, 0, 0, 0, static_cast<int>(r)};
}

class BookTest : public ::testing::Test {
 protected:
  // Returns and clears the events recorded since the last call.
  std::vector<Event> take() {
    auto out = std::move(rec.events);
    rec.events.clear();
    return out;
  }
  void TearDown() override { book.check_invariants(); }

  Recorder rec;
  OrderBook<Recorder> book{rec};
};

TEST_F(BookTest, EmptyBook) {
  EXPECT_TRUE(book.empty());
  EXPECT_FALSE(book.best_bid());
  EXPECT_FALSE(book.best_ask());
  EXPECT_TRUE(book.depth(Side::Buy, 5).empty());
}

TEST_F(BookTest, NonCrossingOrdersRest) {
  book.add_limit(1, Side::Buy, 99, 10);
  book.add_limit(2, Side::Buy, 100, 5);
  book.add_limit(3, Side::Sell, 102, 7);
  book.add_limit(4, Side::Sell, 101, 3);
  EXPECT_EQ(take(), (std::vector{accept(1), accept(2), accept(3), accept(4)}));
  EXPECT_EQ(book.best_bid(), 100);
  EXPECT_EQ(book.best_ask(), 101);
  EXPECT_EQ(book.depth(Side::Buy, 10),
            (std::vector<LevelView>{{100, 5, 1}, {99, 10, 1}}));
  EXPECT_EQ(book.depth(Side::Sell, 1), (std::vector<LevelView>{{101, 3, 1}}));
  EXPECT_EQ(book.order_count(), 4u);
}

TEST_F(BookTest, OrdersAtSamePriceAggregate) {
  book.add_limit(1, Side::Sell, 100, 10);
  book.add_limit(2, Side::Sell, 100, 20);
  EXPECT_EQ(book.depth(Side::Sell, 10), (std::vector<LevelView>{{100, 30, 2}}));
  EXPECT_EQ(book.level_count(Side::Sell), 1u);
}

TEST_F(BookTest, TimePriorityWithinLevel) {
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_limit(2, Side::Sell, 100, 5);
  book.add_limit(3, Side::Sell, 100, 5);
  take();
  book.add_limit(10, Side::Buy, 100, 7);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 1, 100, 5, kBuy),
                                 fill(10, 2, 100, 2, kBuy)}));
  EXPECT_EQ(book.find(2)->qty, 3);
  EXPECT_FALSE(book.find(1));
  EXPECT_FALSE(book.find(10));  // fully filled, nothing rests
}

TEST_F(BookTest, PricePriorityAndTradeAtMakerPrice) {
  book.add_limit(1, Side::Sell, 103, 5);
  book.add_limit(2, Side::Sell, 101, 5);
  book.add_limit(3, Side::Sell, 102, 5);
  take();
  // A buy limited at 105 sweeps the asks best-first, each at its own price.
  book.add_limit(10, Side::Buy, 105, 12);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 2, 101, 5, kBuy),
                                 fill(10, 3, 102, 5, kBuy), fill(10, 1, 103, 2, kBuy)}));
  EXPECT_EQ(book.best_ask(), 103);
  EXPECT_FALSE(book.best_bid());
}

TEST_F(BookTest, LimitStopsAtItsPriceAndRestsRemainder) {
  book.add_limit(1, Side::Buy, 100, 5);
  book.add_limit(2, Side::Buy, 99, 5);
  take();
  book.add_limit(10, Side::Sell, 100, 8);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 1, 100, 5, kSell)}));
  EXPECT_EQ(book.best_bid(), 99);
  EXPECT_EQ(book.best_ask(), 100);
  EXPECT_EQ(book.find(10), (OrderView{10, Side::Sell, 100, 3, 3}));
}

TEST_F(BookTest, MarketOrderSweepsAndCancelsRemainder) {
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_limit(2, Side::Sell, 150, 5);
  take();
  book.add_market(10, Side::Buy, 20);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 1, 100, 5, kBuy),
                                 fill(10, 2, 150, 5, kBuy),
                                 cancelled(10, 10, CancelReason::Unfilled)}));
  EXPECT_TRUE(book.empty());
}

TEST_F(BookTest, MarketOrderOnEmptySide) {
  book.add_market(1, Side::Sell, 4);
  EXPECT_EQ(take(), (std::vector{accept(1), cancelled(1, 4, CancelReason::Unfilled)}));
}

TEST_F(BookTest, CancelRemovesOrderAndEmptyLevel) {
  book.add_limit(1, Side::Buy, 100, 5);
  book.add_limit(2, Side::Buy, 100, 6);
  book.add_limit(3, Side::Buy, 99, 7);
  take();
  book.cancel(1);
  EXPECT_EQ(book.depth(Side::Buy, 10), (std::vector<LevelView>{{100, 6, 1}, {99, 7, 1}}));
  book.cancel(2);
  EXPECT_EQ(book.best_bid(), 99);
  EXPECT_EQ(take(), (std::vector{cancelled(1, 5), cancelled(2, 6)}));
}

TEST_F(BookTest, CancelFromMiddleOfQueue) {
  for (OrderId id = 1; id <= 3; ++id) book.add_limit(id, Side::Sell, 100, 1);
  book.cancel(2);
  take();
  book.add_market(10, Side::Buy, 2);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 1, 100, 1, kBuy),
                                 fill(10, 3, 100, 1, kBuy)}));
}

TEST_F(BookTest, Rejects) {
  book.add_limit(1, Side::Buy, 100, 5);
  take();
  book.add_limit(2, Side::Buy, 100, 0);
  book.add_limit(3, Side::Buy, 0, 5);
  book.add_limit(1, Side::Sell, 200, 5);
  book.add_market(4, Side::Sell, -1);
  book.cancel(99);
  book.modify(99, 100, 1);
  book.modify(1, 100, 0);
  book.modify(1, -5, 1);
  EXPECT_EQ(take(), (std::vector{rejected(2, RejectReason::InvalidQty),
                                 rejected(3, RejectReason::InvalidPrice),
                                 rejected(1, RejectReason::DuplicateId),
                                 rejected(4, RejectReason::InvalidQty),
                                 rejected(99, RejectReason::UnknownOrder),
                                 rejected(99, RejectReason::UnknownOrder),
                                 rejected(1, RejectReason::InvalidQty),
                                 rejected(1, RejectReason::InvalidPrice)}));
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Buy, 100, 5, 5}));
}

TEST_F(BookTest, IdCanBeReusedAfterOrderLeaves) {
  book.add_limit(1, Side::Buy, 100, 5);
  book.cancel(1);
  book.add_limit(1, Side::Buy, 101, 5);
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Buy, 101, 5, 5}));
}

TEST_F(BookTest, ModifyDownKeepsPriority) {
  book.add_limit(1, Side::Sell, 100, 10);
  book.add_limit(2, Side::Sell, 100, 10);
  book.modify(1, 100, 4);
  EXPECT_EQ(book.depth(Side::Sell, 1), (std::vector<LevelView>{{100, 14, 2}}));
  take();
  book.add_market(10, Side::Buy, 5);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 1, 100, 4, kBuy),
                                 fill(10, 2, 100, 1, kBuy)}));
}

TEST_F(BookTest, ModifyUpLosesPriority) {
  book.add_limit(1, Side::Sell, 100, 10);
  book.add_limit(2, Side::Sell, 100, 10);
  book.modify(1, 100, 11);
  take();
  book.add_market(10, Side::Buy, 5);
  EXPECT_EQ(take(), (std::vector{accept(10), fill(10, 2, 100, 5, kBuy)}));
}

TEST_F(BookTest, ModifyPriceMovesLevel) {
  book.add_limit(1, Side::Buy, 100, 10);
  book.modify(1, 98, 10);
  EXPECT_EQ(book.depth(Side::Buy, 10), (std::vector<LevelView>{{98, 10, 1}}));
}

TEST_F(BookTest, ModifyAcrossSpreadTrades) {
  book.add_limit(1, Side::Sell, 101, 3);
  book.add_limit(2, Side::Buy, 99, 10);
  take();
  book.modify(2, 101, 10);
  EXPECT_EQ(take(), (std::vector{Event{Event::Replace, 2, 0, 101, 10},
                                 fill(2, 1, 101, 3, kBuy)}));
  EXPECT_EQ(book.find(2), (OrderView{2, Side::Buy, 101, 7, 7}));
}

TEST_F(BookTest, ForEachOrderIsPriorityOrder) {
  book.add_limit(1, Side::Buy, 99, 1);
  book.add_limit(2, Side::Buy, 100, 1);
  book.add_limit(3, Side::Buy, 99, 1);
  book.add_limit(4, Side::Buy, 101, 1);
  std::vector<OrderId> ids;
  book.for_each_order(Side::Buy, [&](const OrderView& o) { ids.push_back(o.id); });
  EXPECT_EQ(ids, (std::vector<OrderId>{4, 2, 1, 3}));
}

TEST_F(BookTest, ManyLevelsInsertedInRandomPriceOrder) {
  const Price prices[] = {50, 10, 90, 30, 70, 20, 80, 40, 60, 100};
  OrderId id = 1;
  for (Price p : prices) book.add_limit(id++, Side::Sell, p, 1);
  book.check_invariants();
  auto d = book.depth(Side::Sell, 3);
  ASSERT_EQ(d.size(), 3u);
  EXPECT_EQ(d[0].price, 10);
  EXPECT_EQ(d[1].price, 20);
  EXPECT_EQ(d[2].price, 30);
}

TEST(NullListener, CompilesAndMatches) {
  NullListener l;
  OrderBook<> book(l);
  book.reserve(1000);
  book.add_limit(1, Side::Buy, 100, 5);
  book.add_limit(2, Side::Sell, 100, 5);
  EXPECT_TRUE(book.empty());
  book.check_invariants();
}

}  // namespace
}  // namespace lobsim

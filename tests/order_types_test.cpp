// Scenario tests for time-in-force, post-only, icebergs, stops, self-trade
// prevention and market data.

#include <gtest/gtest.h>

#include "lobsim/market_data.hpp"
#include "lobsim/order_book.hpp"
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
Event cancelled(OrderId id, Qty q, CancelReason r) {
  return {Event::Cancel, id, 0, 0, q, static_cast<int>(r)};
}
Event rejected(OrderId id, RejectReason r) {
  return {Event::Reject, id, 0, 0, 0, static_cast<int>(r)};
}
Event triggered(OrderId id) { return {Event::Trigger, id}; }

class TypesTest : public ::testing::Test {
 protected:
  std::vector<Event> take() {
    auto out = std::move(rec.events);
    rec.events.clear();
    return out;
  }
  std::vector<OrderId> queue(Side s) {
    std::vector<OrderId> ids;
    book.for_each_order(s, [&](const OrderView& o) { ids.push_back(o.id); });
    return ids;
  }
  void TearDown() override { book.check_invariants(); }

  Recorder rec;
  OrderBook<Recorder> book{rec};
};

// ---- time in force --------------------------------------------------------

TEST_F(TypesTest, IocFillsWhatItCanAndCancelsTheRest) {
  book.add_limit(1, Side::Sell, 100, 5);
  take();
  book.submit({.id = 2, .side = Side::Buy, .qty = 8, .tif = TimeInForce::IOC, .price = 100});
  EXPECT_EQ(take(), (std::vector{accept(2), fill(2, 1, 100, 5, kBuy),
                                 cancelled(2, 3, CancelReason::Unfilled)}));
  EXPECT_TRUE(book.empty());
}

TEST_F(TypesTest, IocThatDoesNotCrossNeverRests) {
  book.submit({.id = 1, .side = Side::Buy, .qty = 8, .tif = TimeInForce::IOC, .price = 100});
  EXPECT_EQ(take(), (std::vector{accept(1), cancelled(1, 8, CancelReason::Unfilled)}));
  EXPECT_TRUE(book.empty());
}

TEST_F(TypesTest, FokFillsCompletelyAcrossLevels) {
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_limit(2, Side::Sell, 101, 5);
  take();
  book.submit({.id = 3, .side = Side::Buy, .qty = 10, .tif = TimeInForce::FOK, .price = 101});
  EXPECT_EQ(take(), (std::vector{accept(3), fill(3, 1, 100, 5, kBuy), fill(3, 2, 101, 5, kBuy)}));
}

TEST_F(TypesTest, FokKilledLeavesBookUntouched) {
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_limit(2, Side::Sell, 102, 5);  // beyond the FOK's limit
  take();
  book.submit({.id = 3, .side = Side::Buy, .qty = 6, .tif = TimeInForce::FOK, .price = 101});
  EXPECT_EQ(take(), (std::vector{accept(3), cancelled(3, 6, CancelReason::FillOrKill)}));
  EXPECT_EQ(book.find(1)->qty, 5);
}

TEST_F(TypesTest, FokMarketOrder) {
  book.add_limit(1, Side::Buy, 100, 5);
  take();
  book.submit({.id = 2, .side = Side::Sell, .qty = 6, .type = OrderType::Market,
               .tif = TimeInForce::FOK});
  EXPECT_EQ(take(), (std::vector{accept(2), cancelled(2, 6, CancelReason::FillOrKill)}));
  book.submit({.id = 3, .side = Side::Sell, .qty = 5, .type = OrderType::Market,
               .tif = TimeInForce::FOK});
  EXPECT_EQ(take(), (std::vector{accept(3), fill(3, 1, 100, 5, kSell)}));
}

TEST_F(TypesTest, FokCountsHiddenIcebergQuantity) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 10, .price = 100, .display = 2});
  take();
  book.submit({.id = 2, .side = Side::Buy, .qty = 9, .tif = TimeInForce::FOK, .price = 100});
  auto ev = take();
  ASSERT_EQ(ev.size(), 6u);  // accept + five fills of the refilling peak
  EXPECT_EQ(book.find(1)->qty, 1);
}

// ---- post-only ------------------------------------------------------------

TEST_F(TypesTest, PostOnlyRestsWhenPassive) {
  book.add_limit(1, Side::Sell, 101, 5);
  book.submit({.id = 2, .side = Side::Buy, .qty = 5, .price = 100, .post_only = true});
  EXPECT_EQ(book.best_bid(), 100);
}

TEST_F(TypesTest, PostOnlyRejectedWhenItWouldCross) {
  book.add_limit(1, Side::Sell, 101, 5);
  take();
  book.submit({.id = 2, .side = Side::Buy, .qty = 5, .price = 101, .post_only = true});
  EXPECT_EQ(take(), (std::vector{rejected(2, RejectReason::WouldCross)}));
  EXPECT_EQ(book.find(1)->qty, 5);
}

TEST_F(TypesTest, PostOnlyModifyThatWouldCrossIsRejected) {
  book.add_limit(1, Side::Sell, 101, 5);
  book.submit({.id = 2, .side = Side::Buy, .qty = 5, .price = 100, .post_only = true});
  take();
  book.modify(2, 101, 5);
  EXPECT_EQ(take(), (std::vector{rejected(2, RejectReason::WouldCross)}));
  EXPECT_EQ(book.find(2)->price, 100);
}

TEST_F(TypesTest, InvalidCombinations) {
  const NewOrder bad[] = {
      {.id = 1, .side = Side::Buy, .qty = 5, .type = OrderType::Market, .post_only = true},
      {.id = 2, .side = Side::Buy, .qty = 5, .tif = TimeInForce::IOC, .price = 100,
       .post_only = true},
      {.id = 3, .side = Side::Buy, .qty = 5, .tif = TimeInForce::FOK, .price = 100, .display = 1},
      {.id = 4, .side = Side::Buy, .qty = 5, .type = OrderType::Stop, .stop_price = 100,
       .display = 1},
  };
  for (const auto& r : bad) book.submit(r);
  EXPECT_EQ(take(), (std::vector{rejected(1, RejectReason::InvalidCombination),
                                 rejected(2, RejectReason::InvalidCombination),
                                 rejected(3, RejectReason::InvalidCombination),
                                 rejected(4, RejectReason::InvalidCombination)}));
  book.submit({.id = 5, .side = Side::Buy, .qty = 5, .type = OrderType::Stop});
  book.submit({.id = 6, .side = Side::Buy, .qty = 5, .display = -1});
  EXPECT_EQ(take(), (std::vector{rejected(5, RejectReason::InvalidPrice),
                                 rejected(6, RejectReason::InvalidQty)}));
}

// ---- icebergs -------------------------------------------------------------

TEST_F(TypesTest, IcebergShowsOnlyItsPeak) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 100, .price = 100, .display = 10});
  EXPECT_EQ(book.depth(Side::Sell, 1), (std::vector<LevelView>{{100, 10, 1}}));
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Sell, 100, 100, 10}));
}

TEST_F(TypesTest, IcebergRefillLosesTimePriority) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 30, .price = 100, .display = 10});
  book.add_limit(2, Side::Sell, 100, 10);
  take();
  // Takes the first peak; the refilled peak goes behind order 2.
  book.add_market(3, Side::Buy, 10);
  EXPECT_EQ(queue(Side::Sell), (std::vector<OrderId>{2, 1}));
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Sell, 100, 20, 10}));
  // A large taker works through order 2 and then the refilled peaks.
  book.add_market(4, Side::Buy, 25);
  EXPECT_EQ(take(), (std::vector{accept(3), fill(3, 1, 100, 10, kBuy), accept(4),
                                 fill(4, 2, 100, 10, kBuy), fill(4, 1, 100, 10, kBuy),
                                 fill(4, 1, 100, 5, kBuy)}));
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Sell, 100, 5, 5}));
}

TEST_F(TypesTest, IcebergModifyShrinksHiddenFirst) {
  book.submit({.id = 1, .side = Side::Buy, .qty = 50, .price = 100, .display = 10});
  book.modify(1, 100, 15);
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Buy, 100, 15, 10}));
  book.modify(1, 100, 4);
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Buy, 100, 4, 4}));
}

TEST_F(TypesTest, IcebergReplaceKeepsPeakSize) {
  book.submit({.id = 1, .side = Side::Buy, .qty = 50, .price = 100, .display = 10});
  book.modify(1, 99, 60);
  EXPECT_EQ(book.find(1), (OrderView{1, Side::Buy, 99, 60, 10}));
}

// ---- stops ----------------------------------------------------------------

TEST_F(TypesTest, StopWaitsThenTriggersOnTradeThrough) {
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_limit(2, Side::Sell, 102, 5);
  book.submit({.id = 3, .side = Side::Buy, .qty = 3, .type = OrderType::Stop, .stop_price = 100});
  EXPECT_EQ(book.stop_count(), 1u);
  EXPECT_FALSE(book.find(3));
  take();
  book.add_market(4, Side::Buy, 2);  // prints at 100: triggers the stop
  EXPECT_EQ(take(), (std::vector{accept(4), fill(4, 1, 100, 2, kBuy), triggered(3),
                                 fill(3, 1, 100, 3, kBuy)}));
  EXPECT_EQ(book.stop_count(), 0u);
}

TEST_F(TypesTest, StopLimitRestsAfterTrigger) {
  book.add_limit(1, Side::Buy, 100, 5);
  book.submit({.id = 2, .side = Side::Sell, .qty = 4, .type = OrderType::StopLimit,
               .price = 99, .stop_price = 100});
  take();
  book.add_market(3, Side::Sell, 5);  // prints at 100, empties the bids
  EXPECT_EQ(take(), (std::vector{accept(3), fill(3, 1, 100, 5, kSell), triggered(2)}));
  EXPECT_EQ(book.find(2), (OrderView{2, Side::Sell, 99, 4, 4}));
}

TEST_F(TypesTest, StopTriggersImmediatelyIfAlreadyThrough) {
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_market(2, Side::Buy, 1);  // last trade 100
  take();
  book.submit({.id = 3, .side = Side::Buy, .qty = 1, .type = OrderType::Stop, .stop_price = 99});
  EXPECT_EQ(take(), (std::vector{accept(3), triggered(3), fill(3, 1, 100, 1, kBuy)}));
}

TEST_F(TypesTest, StopCascade) {
  // Thin asks at 100, 101, 102. Each triggered buy stop lifts the next
  // level, which triggers the next stop.
  book.add_limit(1, Side::Sell, 100, 1);
  book.add_limit(2, Side::Sell, 101, 1);
  book.add_limit(3, Side::Sell, 102, 1);
  book.submit({.id = 10, .side = Side::Buy, .qty = 1, .type = OrderType::Stop, .stop_price = 101});
  book.submit({.id = 11, .side = Side::Buy, .qty = 1, .type = OrderType::Stop, .stop_price = 102});
  take();
  book.add_market(20, Side::Buy, 2);  // prints 100 and 101
  EXPECT_EQ(take(), (std::vector{accept(20), fill(20, 1, 100, 1, kBuy), fill(20, 2, 101, 1, kBuy),
                                 triggered(10), fill(10, 3, 102, 1, kBuy), triggered(11),
                                 cancelled(11, 1, CancelReason::Unfilled)}));
}

TEST_F(TypesTest, SweepTriggersStopsAtIntermediatePrices) {
  // A buy sweep prints 100 then 103. A sell stop at 100 must trigger on the
  // first print, even though the final price is far above it.
  book.add_limit(1, Side::Sell, 100, 1);
  book.add_limit(2, Side::Sell, 103, 1);
  book.add_limit(3, Side::Buy, 90, 1);
  book.submit({.id = 10, .side = Side::Sell, .qty = 1, .type = OrderType::Stop, .stop_price = 100});
  take();
  book.add_market(20, Side::Buy, 2);
  EXPECT_EQ(take(), (std::vector{accept(20), fill(20, 1, 100, 1, kBuy), fill(20, 2, 103, 1, kBuy),
                                 triggered(10), fill(10, 3, 90, 1, kSell)}));
}

TEST_F(TypesTest, StopsCanBeCancelledButNotModified) {
  book.submit({.id = 1, .side = Side::Buy, .qty = 5, .type = OrderType::Stop, .stop_price = 100});
  book.submit({.id = 1, .side = Side::Buy, .qty = 5, .price = 90});  // duplicate id
  book.modify(1, 100, 3);
  book.cancel(1);
  EXPECT_EQ(take(), (std::vector{accept(1), rejected(1, RejectReason::DuplicateId),
                                 rejected(1, RejectReason::NotModifiable),
                                 cancelled(1, 5, CancelReason::Requested)}));
  EXPECT_EQ(book.stop_count(), 0u);
}

// ---- self-trade prevention ------------------------------------------------

TEST_F(TypesTest, StpCancelResting) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 5, .price = 100, .owner = 7});
  book.submit({.id = 2, .side = Side::Sell, .qty = 5, .price = 100, .owner = 8});
  take();
  book.submit({.id = 3, .side = Side::Buy, .qty = 5, .price = 100, .owner = 7,
               .stp = StpMode::CancelResting});
  EXPECT_EQ(take(), (std::vector{accept(3), cancelled(1, 5, CancelReason::SelfTrade),
                                 fill(3, 2, 100, 5, kBuy)}));
}

TEST_F(TypesTest, StpCancelIncoming) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 5, .price = 100, .owner = 8});
  book.submit({.id = 2, .side = Side::Sell, .qty = 5, .price = 100, .owner = 7});
  take();
  book.submit({.id = 3, .side = Side::Buy, .qty = 10, .price = 100, .owner = 7,
               .stp = StpMode::CancelIncoming});
  EXPECT_EQ(take(), (std::vector{accept(3), fill(3, 1, 100, 5, kBuy),
                                 cancelled(3, 5, CancelReason::SelfTrade)}));
  EXPECT_EQ(book.find(2)->qty, 5);  // the resting order survives
  EXPECT_FALSE(book.find(3));       // and the incoming remainder does not rest
}

TEST_F(TypesTest, StpCancelBoth) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 5, .price = 100, .owner = 7});
  take();
  book.submit({.id = 2, .side = Side::Buy, .qty = 5, .price = 100, .owner = 7,
               .stp = StpMode::CancelBoth});
  EXPECT_EQ(take(), (std::vector{accept(2), cancelled(1, 5, CancelReason::SelfTrade),
                                 cancelled(2, 5, CancelReason::SelfTrade)}));
  EXPECT_TRUE(book.empty());
}

TEST_F(TypesTest, StpOffOrAnonymousAllowsSelfTrade) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 5, .price = 100, .owner = 7});
  book.submit({.id = 2, .side = Side::Buy, .qty = 2, .price = 100, .owner = 7});
  EXPECT_EQ(book.find(1)->qty, 3);  // same owner, but STP off
  // STP on, but the incoming order is anonymous (owner 0).
  book.submit({.id = 3, .side = Side::Buy, .qty = 2, .price = 100, .stp = StpMode::CancelBoth});
  EXPECT_EQ(book.find(1)->qty, 1);
}

TEST_F(TypesTest, FokWithStpBlockSeesOnlyLiquidityAhead) {
  book.submit({.id = 1, .side = Side::Sell, .qty = 5, .price = 100, .owner = 8});
  book.submit({.id = 2, .side = Side::Sell, .qty = 5, .price = 100, .owner = 7});
  book.submit({.id = 3, .side = Side::Sell, .qty = 5, .price = 100, .owner = 8});
  take();
  book.submit({.id = 4, .side = Side::Buy, .qty = 6, .tif = TimeInForce::FOK, .price = 100,
               .owner = 7, .stp = StpMode::CancelIncoming});
  EXPECT_EQ(take(), (std::vector{accept(4), cancelled(4, 6, CancelReason::FillOrKill)}));
  book.submit({.id = 5, .side = Side::Buy, .qty = 10, .tif = TimeInForce::FOK, .price = 100,
               .owner = 7, .stp = StpMode::CancelResting});
  EXPECT_EQ(take(), (std::vector{accept(5), fill(5, 1, 100, 5, kBuy),
                                 cancelled(2, 5, CancelReason::SelfTrade),
                                 fill(5, 3, 100, 5, kBuy)}));
}

// ---- market data ----------------------------------------------------------

struct FeedRecorder : NullListener {
  std::vector<std::string> log;
  DepthBook l2;
  void on_level(Side s, Price p, Qty q, std::uint32_t n) {
    l2.on_level(s, p, q, n);
    log.push_back("L2 " + std::to_string(int(s)) + " " + std::to_string(p) + " " +
                  std::to_string(q) + " " + std::to_string(n));
  }
  void on_order_added(OrderId id, Side, Price p, Qty q) {
    log.push_back("add " + std::to_string(id) + " " + std::to_string(p) + " " + std::to_string(q));
  }
  void on_order_updated(OrderId id, Qty q) {
    log.push_back("upd " + std::to_string(id) + " " + std::to_string(q));
  }
  void on_order_removed(OrderId id) { log.push_back("del " + std::to_string(id)); }
};

TEST(MarketData, UpdateSequence) {
  FeedRecorder feed;
  OrderBook<FeedRecorder> book(feed);
  book.add_limit(1, Side::Sell, 100, 5);
  book.add_limit(2, Side::Sell, 100, 5);
  book.add_limit(3, Side::Sell, 101, 5);
  book.add_market(4, Side::Buy, 12);  // one L2 update per level touched
  book.cancel(3);
  EXPECT_EQ(feed.log, (std::vector<std::string>{
                          "add 1 100 5", "L2 1 100 5 1",
                          "add 2 100 5", "L2 1 100 10 2",
                          "add 3 101 5", "L2 1 101 5 1",
                          "del 1", "del 2", "L2 1 100 0 0",
                          "upd 3 3", "L2 1 101 3 1",
                          "del 3", "L2 1 101 0 0"}));
  EXPECT_EQ(feed.l2.top(), Quote{});
}

TEST(MarketData, QuoteTracksTopOfBook) {
  FeedRecorder feed;
  OrderBook<FeedRecorder> book(feed);
  book.add_limit(1, Side::Buy, 99, 3);
  book.add_limit(2, Side::Buy, 100, 4);
  book.submit({.id = 3, .side = Side::Sell, .qty = 20, .price = 102, .display = 6});
  EXPECT_EQ(feed.l2.top(), (Quote{100, 102, 4, 6}));
}

}  // namespace
}  // namespace lobsim

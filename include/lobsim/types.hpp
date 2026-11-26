// Basic vocabulary types shared by the whole engine.
#pragma once

#include <cstdint>

namespace lobsim {

// Client-assigned order identifier. Unique among live orders (resting or
// waiting stop orders).
using OrderId = std::uint64_t;

// Identifies the trading account behind an order, for self-trade
// prevention. Zero means "anonymous": never treated as a self-trade.
using OwnerId = std::uint32_t;

// Prices are integer multiples of the tick size. Floating point never
// enters the matching path, so price comparisons are exact.
using Price = std::int64_t;

// Quantities are signed so that an accidental underflow shows up as a
// negative number instead of wrapping to a huge positive one.
using Qty = std::int64_t;

enum class Side : std::uint8_t { Buy, Sell };

constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}

// True if price a is strictly better than price b for a resting order on
// side s: higher for bids, lower for asks.
constexpr bool better(Side s, Price a, Price b) noexcept {
  return s == Side::Buy ? a > b : a < b;
}

// True if an incoming order on side `taker` with limit `limit` can trade
// against a resting order at `resting`.
constexpr bool crosses(Side taker, Price limit, Price resting) noexcept {
  return taker == Side::Buy ? limit >= resting : limit <= resting;
}

enum class RejectReason : std::uint8_t {
  InvalidQty,          // quantity not positive, or negative display size
  InvalidPrice,        // limit or stop price not positive
  InvalidCombination,  // e.g. post-only market order, iceberg IOC
  DuplicateId,         // id already used by a live order
  UnknownOrder,        // cancel or modify of an id that is not live
  WouldCross,          // post-only order would have traded on arrival
  NotModifiable,       // modify of a stop order that has not triggered
};

// Why an order (or the unfilled part of one) left without trading.
enum class CancelReason : std::uint8_t {
  Requested,   // the client asked for it
  Unfilled,    // remainder of a market or IOC order that found no more liquidity
  FillOrKill,  // a FOK order could not fill completely, so nothing traded
  SelfTrade,   // removed by self-trade prevention
};

// One execution between a resting (maker) order and an incoming (taker)
// order. Trades always happen at the maker's price.
struct Trade {
  OrderId maker;
  OrderId taker;
  Side taker_side;
  Price price;
  Qty qty;

  friend bool operator==(const Trade&, const Trade&) = default;
};

}  // namespace lobsim

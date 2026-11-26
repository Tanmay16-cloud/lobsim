// The order entry request and its options.
#pragma once

#include <cstdint>

#include "lobsim/types.hpp"

namespace lobsim {

enum class OrderType : std::uint8_t {
  Limit,      // trade at `price` or better; may rest
  Market,     // trade at any price; never rests
  Stop,       // becomes a market order once the market trades at or through stop_price
  StopLimit,  // becomes a limit order at `price` once triggered
};

enum class TimeInForce : std::uint8_t {
  GTC,  // good till cancel: the unfilled part rests on the book
  IOC,  // immediate or cancel: the unfilled part is cancelled
  FOK,  // fill or kill: fill completely on arrival, or do nothing at all
};

// What happens when an incoming order would trade with a resting order
// from the same owner. Decided by the incoming order's setting.
enum class StpMode : std::uint8_t {
  None,            // allow the self-trade
  CancelResting,   // cancel the resting order and keep matching
  CancelIncoming,  // cancel the rest of the incoming order
  CancelBoth,      // cancel both
};

// A request to enter a new order. Designed for designated initializers:
//   book.submit({.id = 7, .side = Side::Buy, .qty = 100, .tif = TimeInForce::IOC,
//                .price = 10'050});
struct NewOrder {
  OrderId id = 0;
  Side side = Side::Buy;
  Qty qty = 0;
  OrderType type = OrderType::Limit;
  TimeInForce tif = TimeInForce::GTC;
  Price price = 0;       // limit price (Limit, StopLimit)
  Price stop_price = 0;  // trigger price (Stop, StopLimit)
  Qty display = 0;       // iceberg peak size; 0 shows the whole order
  bool post_only = false;  // reject instead of trading on arrival
  OwnerId owner = 0;
  StpMode stp = StpMode::None;
};

constexpr bool is_stop(OrderType t) noexcept {
  return t == OrderType::Stop || t == OrderType::StopLimit;
}

constexpr bool has_limit_price(OrderType t) noexcept {
  return t == OrderType::Limit || t == OrderType::StopLimit;
}

}  // namespace lobsim

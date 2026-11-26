// The binary wire protocol: order entry in, execution reports and market
// data out.
//
// Every message is a frame:
//
//   offset 0  u16  frame length in bytes, header included
//          2  u8   message type (an ASCII letter, readable in hex dumps)
//          3  ...  fixed-size payload for that type
//
// Integers are little-endian whatever the host byte order, and fields are
// written byte by byte, so there is no struct padding to leak and no
// alignment requirement on the buffer. Every type has exactly one valid
// length, and a decoder rejects any frame whose length, type or enum fields
// are out of range, so a decoded message is always one the engine can act on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "lobsim/order.hpp"
#include "lobsim/types.hpp"

namespace lobsim::wire {

// ---- in-process message forms ---------------------------------------------

// A request from a client, as it travels from the gateway to the engine.
struct Request {
  enum class Kind : std::uint8_t { New, Cancel, Modify };
  Kind kind = Kind::New;
  NewOrder order;  // Cancel uses order.id; Modify uses order.id, .price and .qty
  // Set by the gateway when the frame was decoded (cycles()). Used for
  // latency measurement only; not part of the wire format or the journal.
  std::uint64_t ts = 0;
};

// One engine output: an execution report or a market data update. A single
// flat struct, so it can sit in a ring buffer slot.
struct Report {
  enum class Kind : std::uint8_t {
    Accepted, Trade, Canceled, Replaced, Rejected, Triggered,  // execution reports
    Level, OrderAdded, OrderUpdated, OrderRemoved,             // market data
  };
  Kind kind = Kind::Accepted;
  Side side = Side::Buy;   // Trade: taker side; Level, OrderAdded: book side
  std::uint8_t code = 0;   // Canceled: CancelReason; Rejected: RejectReason
  std::uint32_t count = 0; // Level: orders at the price
  std::uint64_t seq = 0;   // engine output sequence number, gap-free from 1
  OrderId id = 0;          // Trade: taker
  OrderId other = 0;       // Trade: maker
  Price price = 0;
  Qty qty = 0;
  // Copied from the request that caused this report. Not on the wire.
  std::uint64_t ts = 0;

  // Compares everything that goes on the wire (not ts).
  friend bool operator==(const Report& a, const Report& b) {
    return a.kind == b.kind && a.side == b.side && a.code == b.code && a.count == b.count &&
           a.seq == b.seq && a.id == b.id && a.other == b.other && a.price == b.price &&
           a.qty == b.qty;
  }
};

// ---- frame layout ---------------------------------------------------------

enum MsgType : std::uint8_t {
  kNewOrder = 'O',
  kCancel = 'X',
  kModify = 'U',
  kReport = 'R',
};

constexpr std::size_t kHeaderSize = 3;
constexpr std::size_t kNewOrderSize = kHeaderSize + 49;
constexpr std::size_t kCancelSize = kHeaderSize + 8;
constexpr std::size_t kModifySize = kHeaderSize + 24;
constexpr std::size_t kReportSize = kHeaderSize + 47;
constexpr std::size_t kMaxFrameSize = kNewOrderSize;

enum class DecodeStatus : std::uint8_t {
  Ok,
  NeedMore,   // the buffer ends before the frame does
  BadLength,  // the length field does not match the message type
  BadType,    // unknown message type
  BadField,   // an enum or flag field holds an undefined value
};

struct DecodeResult {
  DecodeStatus status;
  std::size_t size;  // frame length when the length field was readable, else 0
};

namespace detail {

class Writer {
 public:
  explicit Writer(std::byte* p) : p_(p) {}
  void u8(std::uint8_t v) { *p_++ = static_cast<std::byte>(v); }
  void u16(std::uint16_t v) { put(v, 2); }
  void u32(std::uint32_t v) { put(v, 4); }
  void u64(std::uint64_t v) { put(v, 8); }
  void i64(std::int64_t v) { put(static_cast<std::uint64_t>(v), 8); }

 private:
  void put(std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i) *p_++ = static_cast<std::byte>(v >> (8 * i));
  }
  std::byte* p_;
};

class Reader {
 public:
  explicit Reader(const std::byte* p) : p_(p) {}
  std::uint8_t u8() { return static_cast<std::uint8_t>(*p_++); }
  std::uint16_t u16() { return static_cast<std::uint16_t>(get(2)); }
  std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
  std::uint64_t u64() { return get(8); }
  std::int64_t i64() { return static_cast<std::int64_t>(get(8)); }

 private:
  std::uint64_t get(int n) {
    std::uint64_t v = 0;
    for (int i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(*p_++) << (8 * i);
    return v;
  }
  const std::byte* p_;
};

inline std::uint16_t peek_u16(const std::byte* p) {
  return static_cast<std::uint16_t>(static_cast<unsigned>(p[0]) |
                                    (static_cast<unsigned>(p[1]) << 8));
}

}  // namespace detail

// ---- requests -------------------------------------------------------------

// Writes one request frame to out, which must have room for kMaxFrameSize
// bytes. Returns the frame length.
inline std::size_t encode(const Request& r, std::byte* out) {
  detail::Writer w(out);
  const NewOrder& o = r.order;
  switch (r.kind) {
    case Request::Kind::New:
      w.u16(kNewOrderSize);
      w.u8(kNewOrder);
      w.u64(o.id);
      w.u8(static_cast<std::uint8_t>(o.side));
      w.u8(static_cast<std::uint8_t>(o.type));
      w.u8(static_cast<std::uint8_t>(o.tif));
      w.u8(o.post_only ? 1 : 0);
      w.i64(o.qty);
      w.i64(o.price);
      w.i64(o.stop_price);
      w.i64(o.display);
      w.u32(o.owner);
      w.u8(static_cast<std::uint8_t>(o.stp));
      return kNewOrderSize;
    case Request::Kind::Cancel:
      w.u16(kCancelSize);
      w.u8(kCancel);
      w.u64(o.id);
      return kCancelSize;
    case Request::Kind::Modify:
      w.u16(kModifySize);
      w.u8(kModify);
      w.u64(o.id);
      w.i64(o.price);
      w.i64(o.qty);
      return kModifySize;
  }
  return 0;
}

// Decodes the request frame at the start of `in`. On anything but Ok, `out`
// is unspecified. Quantities and prices are not range-checked here: that is
// business validation, and the book rejects bad values with a reason the
// client can see.
inline DecodeResult decode(std::span<const std::byte> in, Request& out) {
  if (in.size() < kHeaderSize) return {DecodeStatus::NeedMore, 0};
  const std::size_t len = detail::peek_u16(in.data());
  const auto type = static_cast<std::uint8_t>(in[2]);
  std::size_t want = 0;
  switch (type) {
    case kNewOrder: want = kNewOrderSize; break;
    case kCancel: want = kCancelSize; break;
    case kModify: want = kModifySize; break;
    default: return {DecodeStatus::BadType, len};
  }
  if (len != want) return {DecodeStatus::BadLength, len};
  if (in.size() < len) return {DecodeStatus::NeedMore, len};

  detail::Reader rd(in.data() + kHeaderSize);
  out = Request{};
  NewOrder& o = out.order;
  o.id = rd.u64();
  if (type == kCancel) {
    out.kind = Request::Kind::Cancel;
    return {DecodeStatus::Ok, len};
  }
  if (type == kModify) {
    out.kind = Request::Kind::Modify;
    o.price = rd.i64();
    o.qty = rd.i64();
    return {DecodeStatus::Ok, len};
  }
  out.kind = Request::Kind::New;
  const std::uint8_t side = rd.u8(), otype = rd.u8(), tif = rd.u8(), flags = rd.u8();
  o.qty = rd.i64();
  o.price = rd.i64();
  o.stop_price = rd.i64();
  o.display = rd.i64();
  o.owner = rd.u32();
  const std::uint8_t stp = rd.u8();
  if (side > 1 || otype > 3 || tif > 2 || flags > 1 || stp > 3) {
    return {DecodeStatus::BadField, len};
  }
  o.side = static_cast<Side>(side);
  o.type = static_cast<OrderType>(otype);
  o.tif = static_cast<TimeInForce>(tif);
  o.post_only = flags == 1;
  o.stp = static_cast<StpMode>(stp);
  return {DecodeStatus::Ok, len};
}

// ---- reports --------------------------------------------------------------

// Reports use one fixed layout for every kind, which keeps the codec small
// at the price of some unused bytes per message. A production feed would
// give each kind its own tighter layout.
inline std::size_t encode(const Report& r, std::byte* out) {
  detail::Writer w(out);
  w.u16(kReportSize);
  w.u8(kReport);
  w.u8(static_cast<std::uint8_t>(r.kind));
  w.u8(static_cast<std::uint8_t>(r.side));
  w.u8(r.code);
  w.u32(r.count);
  w.u64(r.seq);
  w.u64(r.id);
  w.u64(r.other);
  w.i64(r.price);
  w.i64(r.qty);
  return kReportSize;
}

inline DecodeResult decode(std::span<const std::byte> in, Report& out) {
  if (in.size() < kHeaderSize) return {DecodeStatus::NeedMore, 0};
  const std::size_t len = detail::peek_u16(in.data());
  if (static_cast<std::uint8_t>(in[2]) != kReport) return {DecodeStatus::BadType, len};
  if (len != kReportSize) return {DecodeStatus::BadLength, len};
  if (in.size() < len) return {DecodeStatus::NeedMore, len};
  detail::Reader rd(in.data() + kHeaderSize);
  out = Report{};
  const std::uint8_t kind = rd.u8(), side = rd.u8();
  out.code = rd.u8();
  out.count = rd.u32();
  out.seq = rd.u64();
  out.id = rd.u64();
  out.other = rd.u64();
  out.price = rd.i64();
  out.qty = rd.i64();
  if (kind > static_cast<std::uint8_t>(Report::Kind::OrderRemoved) || side > 1) {
    return {DecodeStatus::BadField, len};
  }
  out.kind = static_cast<Report::Kind>(kind);
  out.side = static_cast<Side>(side);
  return {DecodeStatus::Ok, len};
}

}  // namespace lobsim::wire

// The exchange pipeline: gateway, matching engine, and replay.
//
//   client bytes ─▶ Gateway ─▶ SpscRing<Request> ─▶ MatchingEngine ─▶ SpscRing<Report> ─▶ publisher
//                   decode,                          journal, match,
//                   timestamp                        sequence reports
//
// Each stage can run on its own thread; the rings are the only shared
// state. The engine thread owns the book outright, so matching needs no
// locks at all. That is the usual design for exchange matching engines:
// one thread per instrument (or group of instruments), fed by queues.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "lobsim/journal.hpp"
#include "lobsim/latency.hpp"
#include "lobsim/order_book.hpp"
#include "lobsim/protocol.hpp"
#include "lobsim/spsc_ring.hpp"

namespace lobsim {

// Turns book callbacks into sequenced Reports and hands each to Out, which
// needs `void put(const wire::Report&)`. Sequence numbers start at 1 and
// have no gaps, so a consumer can detect lost messages.
template <class Out>
class ReportListener {
 public:
  explicit ReportListener(Out& out) : out_(out) {}

  // Timestamp of the request being processed, copied into its reports.
  void set_ts(std::uint64_t ts) noexcept { ts_ = ts; }
  std::uint64_t last_seq() const noexcept { return seq_; }

  void on_accept(OrderId id) { emit(K::Accepted, id); }
  void on_trade(const Trade& t) {
    wire::Report r = make(K::Trade, t.taker);
    r.other = t.maker;
    r.side = t.taker_side;
    r.price = t.price;
    r.qty = t.qty;
    out_.put(r);
  }
  void on_cancel(OrderId id, Qty q, CancelReason why) {
    wire::Report r = make(K::Canceled, id);
    r.qty = q;
    r.code = static_cast<std::uint8_t>(why);
    out_.put(r);
  }
  void on_replace(OrderId id, Price p, Qty q) {
    wire::Report r = make(K::Replaced, id);
    r.price = p;
    r.qty = q;
    out_.put(r);
  }
  void on_reject(OrderId id, RejectReason why) {
    wire::Report r = make(K::Rejected, id);
    r.code = static_cast<std::uint8_t>(why);
    out_.put(r);
  }
  void on_trigger(OrderId id) { emit(K::Triggered, id); }
  void on_level(Side s, Price p, Qty q, std::uint32_t n) {
    wire::Report r = make(K::Level, 0);
    r.side = s;
    r.price = p;
    r.qty = q;
    r.count = n;
    out_.put(r);
  }
  void on_order_added(OrderId id, Side s, Price p, Qty q) {
    wire::Report r = make(K::OrderAdded, id);
    r.side = s;
    r.price = p;
    r.qty = q;
    out_.put(r);
  }
  void on_order_updated(OrderId id, Qty q) {
    wire::Report r = make(K::OrderUpdated, id);
    r.qty = q;
    out_.put(r);
  }
  void on_order_removed(OrderId id) { emit(K::OrderRemoved, id); }

 private:
  using K = wire::Report::Kind;

  wire::Report make(K kind, OrderId id) noexcept {
    wire::Report r;
    r.kind = kind;
    r.id = id;
    r.seq = ++seq_;
    r.ts = ts_;
    return r;
  }
  void emit(K kind, OrderId id) { out_.put(make(kind, id)); }

  Out& out_;
  std::uint64_t seq_ = 0;
  std::uint64_t ts_ = 0;
};

// Applies one request to a book.
template <class Book>
void apply(Book& book, const wire::Request& r) {
  switch (r.kind) {
    case wire::Request::Kind::New: book.submit(r.order); break;
    case wire::Request::Kind::Cancel: book.cancel(r.order.id); break;
    case wire::Request::Kind::Modify: book.modify(r.order.id, r.order.price, r.order.qty); break;
  }
}

// Report outputs.
struct RingOut {
  RingOut(SpscRing<wire::Report>& r) : ring(r) {}  // NOLINT: implicit on purpose
  SpscRing<wire::Report>& ring;
  // Reports for one request are staged, then published together by flush().
  void put(const wire::Report& r) noexcept { ring.stage(r); }  // spins if the consumer lags
  void flush() noexcept { ring.publish(); }
};

// Counts reports and drops them.
struct CountOut {
  std::uint64_t n = 0;
  void put(const wire::Report&) noexcept { ++n; }
};

struct VectorOut {
  std::vector<wire::Report> reports;
  void put(const wire::Report& r) { reports.push_back(r); }
};

// The matching thread's loop: take a request, journal it, apply it. Reports
// go to Out (by default, a ring read by a publisher thread).
template <LevelStore Levels = SortedVectorLevels, class Out = RingOut>
class MatchingEngine {
 public:
  using Book = OrderBook<ReportListener<Out>, Levels>;

  MatchingEngine(SpscRing<wire::Request>& in, Out out, JournalWriter* journal = nullptr,
                 const BookOptions& opts = {})
      : in_(in), out_(std::move(out)), listener_(out_), book_(listener_, opts), journal_(journal) {}

  // Pre-sizes the book for n resting orders.
  void reserve(std::size_t n) { book_.reserve(n); }

  // Processes one request if one is waiting. Returns false if the inbound
  // ring was empty.
  bool poll() {
    wire::Request r;
    if (!in_.try_pop(r)) return false;
    if (journal_ != nullptr) journal_->append(r);  // write-ahead: journal before acting
    listener_.set_ts(r.ts);
    apply(book_, r);
    if constexpr (requires { out_.flush(); }) out_.flush();
    ++processed_;
    return true;
  }

  // Runs until `stop` is set and the inbound ring is empty, then flushes
  // the journal. Busy-polls: the thread never sleeps, so a request is picked
  // up within nanoseconds of arriving.
  void run(const std::atomic<bool>& stop) {
    for (;;) {
      if (poll()) continue;
      if (stop.load(std::memory_order_acquire) && in_.empty()) break;
      cpu_relax();
    }
    if (journal_ != nullptr) journal_->flush();
  }

  const Book& book() const noexcept { return book_; }
  const Out& output() const noexcept { return out_; }
  std::uint64_t processed() const noexcept { return processed_; }
  std::uint64_t reports() const noexcept { return listener_.last_seq(); }

 private:
  SpscRing<wire::Request>& in_;
  Out out_;
  ReportListener<Out> listener_;
  Book book_;
  JournalWriter* journal_;
  std::uint64_t processed_ = 0;
};

// Rebuilds every report from a sequence of requests, such as a journal, on
// the calling thread. Same requests in, same reports out.
template <LevelStore Levels = SortedVectorLevels>
std::vector<wire::Report> replay(std::span<const wire::Request> requests,
                                 const BookOptions& opts = {}) {
  VectorOut out;
  ReportListener<VectorOut> listener(out);
  OrderBook<ReportListener<VectorOut>, Levels> book(listener, opts);
  for (const auto& r : requests) apply(book, r);
  return std::move(out.reports);
}

// Decodes a client's byte stream into requests and pushes them to the
// engine. Bytes can arrive in arbitrary pieces, as from a TCP socket: a
// frame split across two reads is held until the rest arrives. A frame
// with the right length but an undefined field value is skipped and
// counted. An unknown message type or a wrong length ends the session:
// after that the stream can no longer be split into frames reliably, which
// is also how exchange order-entry protocols treat it (they disconnect).
class Gateway {
 public:
  explicit Gateway(SpscRing<wire::Request>& out) : out_(out) {}

  // Returns false once the session has hit a framing error; later bytes
  // are ignored. The requests decoded from one read reach the engine as one
  // batch.
  bool feed(std::span<const std::byte> bytes) {
    const bool ok = feed_batch(bytes);
    out_.publish();
    return ok;
  }

  std::uint64_t accepted() const noexcept { return accepted_; }
  std::uint64_t malformed() const noexcept { return malformed_; }
  bool failed() const noexcept { return failed_; }

 private:
  bool feed_batch(std::span<const std::byte> bytes) {
    if (failed_) return false;
    // Complete a frame left over from the previous read first.
    if (!partial_.empty()) {
      // Top up in steps: first the header, then (once the length is known)
      // the rest of the frame.
      for (std::size_t want; (want = need_more(partial_)) > 0;) {
        if (bytes.empty()) return true;
        const std::size_t take = std::min(bytes.size(), want);
        partial_.insert(partial_.end(), bytes.begin(),
                        bytes.begin() + static_cast<std::ptrdiff_t>(take));
        bytes = bytes.subspan(take);
      }
      consume(partial_);
      partial_.clear();
      if (failed_) return false;
    }
    while (!bytes.empty()) {
      const std::size_t used = consume(bytes);
      if (failed_) return false;
      if (used == 0) {  // incomplete frame: keep it for the next read
        partial_.assign(bytes.begin(), bytes.end());
        return true;
      }
      bytes = bytes.subspan(used);
    }
    return true;
  }

  // Bytes still missing before `buf` holds one whole frame. Zero also when
  // the header is already known to be bad, so the error surfaces at once
  // instead of after waiting for a bogus length's worth of bytes.
  static std::size_t need_more(std::span<const std::byte> buf) {
    if (buf.size() < wire::kHeaderSize) return wire::kHeaderSize - buf.size();
    wire::Request scratch;
    const auto res = wire::decode(buf, scratch);
    return res.status == wire::DecodeStatus::NeedMore ? res.size - buf.size() : 0;
  }

  // Handles the frame at the start of buf. Returns the bytes it used, or 0
  // if the frame is incomplete.
  std::size_t consume(std::span<const std::byte> buf) {
    wire::Request r;
    const auto res = wire::decode(buf, r);
    switch (res.status) {
      case wire::DecodeStatus::Ok:
        r.ts = cycles();
        out_.stage(r);
        ++accepted_;
        return res.size;
      case wire::DecodeStatus::NeedMore:
        return 0;
      case wire::DecodeStatus::BadField:
        ++malformed_;  // well framed, so skip just this frame
        return res.size;
      case wire::DecodeStatus::BadType:
      case wire::DecodeStatus::BadLength:
        ++malformed_;
        failed_ = true;
        return 0;
    }
    return 0;
  }

  SpscRing<wire::Request>& out_;
  std::vector<std::byte> partial_;
  std::uint64_t accepted_ = 0;
  std::uint64_t malformed_ = 0;
  bool failed_ = false;
};

}  // namespace lobsim

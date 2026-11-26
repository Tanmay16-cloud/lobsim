// lobsim_replay: inspect a journal and rebuild the book it describes.
//
// Usage: lobsim_replay <journal> [--dump N]
//
// Verifies every record's checksum, reports a torn tail if the writer
// crashed mid-record, replays the intact requests into a fresh book, and
// prints what happened: report counts by kind, trades, and the final book.
// With --dump N it also prints the first N reports.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <string>

#include "lobsim/engine.hpp"
#include "lobsim/journal.hpp"

using namespace lobsim;
using wire::Report;

namespace {

const char* kind_name(Report::Kind k) {
  static const char* names[] = {"accepted", "trade",     "canceled",      "replaced",
                                "rejected", "triggered", "level",         "order-added",
                                "order-updated", "order-removed"};
  return names[static_cast<int>(k)];
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <journal> [--dump N]\n", argv[0]);
    return 2;
  }
  std::size_t dump = 0;
  if (argc >= 4 && std::strcmp(argv[2], "--dump") == 0) dump = std::strtoull(argv[3], nullptr, 10);

  try {
    const auto journal = read_journal(argv[1]);
    std::printf("records       %zu\n", journal.requests.size());
    std::printf("intact bytes  %zu%s\n", journal.valid_bytes,
                journal.torn_tail ? "  (torn tail discarded)" : "");

    VectorOut out;
    ReportListener<VectorOut> listener(out);
    OrderBook<ReportListener<VectorOut>> book(listener);
    for (const auto& r : journal.requests) apply(book, r);

    std::map<std::string, std::size_t> by_kind;
    std::uint64_t volume = 0;
    for (const auto& r : out.reports) {
      ++by_kind[kind_name(r.kind)];
      if (r.kind == Report::Kind::Trade) volume += static_cast<std::uint64_t>(r.qty);
    }
    std::printf("reports       %zu\n", out.reports.size());
    for (const auto& [k, n] : by_kind) std::printf("  %-14s %zu\n", k.c_str(), n);
    std::printf("traded volume %llu\n", static_cast<unsigned long long>(volume));
    if (auto last = book.last_trade_price()) std::printf("last trade    %lld\n", static_cast<long long>(*last));
    std::printf("resting       %zu orders, %zu stops\n", book.order_count(), book.stop_count());
    std::printf("top of book   ");
    if (auto b = book.best_bid()) std::printf("bid %lld  ", static_cast<long long>(*b)); else std::printf("bid -  ");
    if (auto a = book.best_ask()) std::printf("ask %lld\n", static_cast<long long>(*a)); else std::printf("ask -\n");

    for (std::size_t i = 0; i < dump && i < out.reports.size(); ++i) {
      const Report& r = out.reports[i];
      std::printf("#%llu %-13s id=%llu other=%llu side=%d px=%lld qty=%lld code=%d count=%u\n",
                  static_cast<unsigned long long>(r.seq), kind_name(r.kind),
                  static_cast<unsigned long long>(r.id), static_cast<unsigned long long>(r.other),
                  static_cast<int>(r.side), static_cast<long long>(r.price),
                  static_cast<long long>(r.qty), r.code, r.count);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}

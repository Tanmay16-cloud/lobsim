// End-to-end pipeline benchmark: client bytes → gateway thread → ring →
// matching thread (journaling) → ring → publisher thread.
//
// Two measurements, each with the journal off and on:
//
//   throughput  The gateway feeds the whole workload as fast as it can, in
//               1,500-byte reads (one network packet each). Requests per
//               second from first byte to last report published.
//   latency     The gateway sends requests at a steady 1 million per second,
//               a load the pipeline sustains without queueing. Latency is
//               measured from the moment the gateway decodes a request to
//               the moment the publisher receives its first report (the
//               accept or reject): the in-process part of order-to-ack.
//
// Usage: bench_pipeline [--pin GW ENGINE PUB] [requests] [journal-path]
//        bench_pipeline --stages | --ring | --no-publish
// A journal path given on the command line is kept for lobsim_replay.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lobsim/engine.hpp"
#include "lobsim/latency.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

using namespace lobsim;
using wire::Report;
using wire::Request;

namespace {

// Logical CPUs for the gateway, engine and publisher threads, or -1 for
// "let the OS decide". Set by --pin.
int g_cpu[3] = {-1, -1, -1};

void pin_to(int cpu) {
  if (cpu < 0) return;
#ifdef _WIN32
  SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  pthread_setaffinity_np(pthread_self(), sizeof set, &set);
#endif
}

// The top-of-book workload from bench_book, as requests.
std::vector<Request> make_workload(std::size_t n, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> pct(0, 99), offset(0, 20), qty(1, 100);
  std::vector<Request> out;
  out.reserve(n);
  std::vector<OrderId> live;
  Price mid = 100'000;
  OrderId next = 1;
  for (std::size_t i = 0; i < n; ++i) {
    if (pct(rng) < 10) mid += pct(rng) < 50 ? -1 : 1;
    const int r = pct(rng);
    const Side side = pct(rng) < 50 ? Side::Buy : Side::Sell;
    Request q;
    if (r < 55 || live.empty()) {
      const int cross = pct(rng) < 8 ? 25 : 0;
      const Price px = side == Side::Buy ? mid - offset(rng) + cross : mid + offset(rng) - cross;
      q.order = {.id = next, .side = side, .qty = qty(rng), .price = px};
      live.push_back(next++);
    } else if (r < 95) {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const std::size_t k = pick(rng);
      q.kind = Request::Kind::Cancel;
      q.order.id = live[k];
      live[k] = live.back();
      live.pop_back();
    } else {
      q.order = {.id = next++, .side = side, .qty = qty(rng), .type = OrderType::Market};
    }
    out.push_back(q);
  }
  return out;
}

struct Frames {
  std::vector<std::byte> bytes;
  std::vector<std::size_t> offsets;  // start of each frame, plus the end
};

Frames encode_all(const std::vector<Request>& reqs) {
  Frames f;
  std::byte buf[wire::kMaxFrameSize];
  for (const auto& r : reqs) {
    f.offsets.push_back(f.bytes.size());
    const std::size_t n = wire::encode(r, buf);
    f.bytes.insert(f.bytes.end(), buf, buf + n);
  }
  f.offsets.push_back(f.bytes.size());
  return f;
}

struct Outcome {
  double seconds = 0;
  std::uint64_t reports = 0;
  LatencyHistogram ack;
};

// Runs the three-thread pipeline once. A pace of 0 means "as fast as possible".
Outcome run(const Frames& frames, double cycles_per_request, const std::string& journal_path) {
  SpscRing<Request> in(1 << 14);
  SpscRing<Report> out(1 << 16);
  std::atomic<bool> stop{false}, engine_done{false};
  Outcome res;

  std::unique_ptr<JournalWriter> journal;
  if (!journal_path.empty()) journal = std::make_unique<JournalWriter>(journal_path);
  MatchingEngine<ArrayLevels> engine(in, out, journal.get());
  engine.reserve(1 << 20);

  std::thread engine_thread([&] {
    pin_to(g_cpu[1]);
    engine.run(stop);
    engine_done.store(true, std::memory_order_release);
  });
  std::thread publisher([&] {
    pin_to(g_cpu[2]);
    Report r;
    std::uint64_t last_ts = 0;
    for (;;) {
      if (out.try_pop(r)) {
        ++res.reports;
        if (r.ts != last_ts) {  // first report caused by a new request
          res.ack.record(cycles() - r.ts);
          last_ts = r.ts;
        }
      } else if (engine_done.load(std::memory_order_acquire) && out.empty()) {
        break;
      } else {
        cpu_relax();
      }
    }
  });

  pin_to(g_cpu[0]);
  Gateway gw(in);
  const std::span<const std::byte> all(frames.bytes);
  const auto start = std::chrono::steady_clock::now();
  if (cycles_per_request <= 0) {
    for (std::size_t pos = 0; pos < all.size(); pos += 1500) {
      gw.feed(all.subspan(pos, std::min<std::size_t>(1500, all.size() - pos)));
    }
  } else {
    const std::uint64_t t0 = cycles();
    for (std::size_t i = 0; i + 1 < frames.offsets.size(); ++i) {
      const auto due = t0 + static_cast<std::uint64_t>(static_cast<double>(i) * cycles_per_request);
      while (cycles() < due) cpu_relax();
      gw.feed(all.subspan(frames.offsets[i], frames.offsets[i + 1] - frames.offsets[i]));
    }
  }
  stop.store(true, std::memory_order_release);
  engine_thread.join();
  publisher.join();
  res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return res;
}

// Gateway and engine only: the engine counts its reports instead of
// publishing them, which isolates the cost of the output hop.
double run_without_publisher(const Frames& frames) {
  SpscRing<Request> in(1 << 14);
  std::atomic<bool> stop{false};
  MatchingEngine<ArrayLevels, CountOut> engine(in, CountOut{});
  engine.reserve(1 << 20);
  std::thread engine_thread([&] {
    pin_to(g_cpu[1]);
    engine.run(stop);
  });
  pin_to(g_cpu[0]);
  Gateway gw(in);
  const std::span<const std::byte> all(frames.bytes);
  const auto start = std::chrono::steady_clock::now();
  for (std::size_t pos = 0; pos < all.size(); pos += 1500) {
    gw.feed(all.subspan(pos, std::min<std::size_t>(1500, all.size() - pos)));
  }
  stop.store(true, std::memory_order_release);
  engine_thread.join();
  return static_cast<double>(engine.processed()) /
         std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// The ring alone: one thread pushes n items of type T, another pops them.
template <class T>
double ring_items_per_sec(std::size_t n) {
  SpscRing<T> ring(1 << 14);
  const auto start = std::chrono::steady_clock::now();
  std::thread consumer([&] {
    T v;
    for (std::size_t got = 0; got < n;) {
      if (ring.try_pop(v)) {
        ++got;
      } else {
        cpu_relax();
      }
    }
  });
  T item{};
  for (std::size_t i = 0; i < n; ++i) ring.push(item);
  consumer.join();
  return static_cast<double>(n) /
         std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

int main(int argc, char** argv) {
  // --pin A B C: run the gateway, engine and publisher on logical CPUs A, B, C.
  if (argc > 4 && std::string(argv[1]) == "--pin") {
    for (int i = 0; i < 3; ++i) g_cpu[i] = std::atoi(argv[2 + i]);
    argv += 4;
    argc -= 4;
  }
  if (argc > 1 && std::string(argv[1]) == "--ring") {
    std::printf("ring alone: %.1f M Requests/s (%zu B), %.1f M Reports/s (%zu B)\n",
                ring_items_per_sec<Request>(50'000'000) / 1e6, sizeof(Request),
                ring_items_per_sec<Report>(50'000'000) / 1e6, sizeof(Report));
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--no-publish") {
    const Frames f = encode_all(make_workload(5'000'000, 42));
    for (int i = 0; i < 3; ++i) {
      std::printf("gateway + engine, no publisher: %.2f M requests/s\n",
                  run_without_publisher(f) / 1e6);
    }
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--stages") {
    const auto reqs = make_workload(5'000'000, 42);
    const Frames f = encode_all(reqs);
    auto rate = [](std::size_t n, auto t0) {
      return static_cast<double>(n) /
             std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / 1e6;
    };
    {
      auto t0 = std::chrono::steady_clock::now();
      std::uint64_t sink = 0;
      for (std::size_t i = 0; i + 1 < f.offsets.size(); ++i) {
        Request r;
        wire::decode(std::span(f.bytes).subspan(f.offsets[i]), r);
        sink += r.order.id;
      }
      std::printf("decode only         %6.1f M/s (%llu)\n", rate(reqs.size(), t0),
                  static_cast<unsigned long long>(sink));
    }
    {
      auto t0 = std::chrono::steady_clock::now();
      std::uint64_t sink = 0;
      for (std::size_t i = 0; i < reqs.size(); ++i) sink += cycles();
      std::printf("cycles() only       %6.1f M/s (%llu)\n", rate(reqs.size(), t0),
                  static_cast<unsigned long long>(sink & 1));
    }
    {
      struct CountOut {
        std::uint64_t n = 0;
        void put(const Report&) { ++n; }
      } out;
      ReportListener<CountOut> listener(out);
      OrderBook<ReportListener<CountOut>, ArrayLevels> book(listener);
      book.reserve(1 << 20);
      auto t0 = std::chrono::steady_clock::now();
      for (const auto& r : reqs) apply(book, r);
      std::printf("match + reports     %6.1f M/s (%.2f reports/request)\n", rate(reqs.size(), t0),
                  static_cast<double>(out.n) / static_cast<double>(reqs.size()));
    }
    return 0;
  }
  const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
  const std::string journal_path =
      argc > 2 ? argv[2] : (std::filesystem::temp_directory_path() / "lobsim_bench.journal").string();
  const double cpn = cycles_per_ns();
  const Frames frames = encode_all(make_workload(n, 42));
  const std::size_t paced_n = std::min<std::size_t>(n, 2'000'000);
  const Frames paced(encode_all(make_workload(paced_n, 43)));

  std::printf("pipeline: gateway -> ring -> matching -> ring -> publisher (3 threads)\n");
  std::printf("workload: %zu requests, %.1f MB on the wire\n\n", n, frames.bytes.size() / 1e6);
  for (const bool journaling : {false, true}) {
    const std::string jp = journaling ? journal_path : "";
    const Outcome t = run(frames, 0, jp);
    std::printf("journal %-3s  throughput %6.2f M requests/s  (%.1f M reports/s)\n",
                journaling ? "on" : "off", static_cast<double>(n) / t.seconds / 1e6,
                static_cast<double>(t.reports) / t.seconds / 1e6);
    const Outcome l = run(paced, cpn * 1000.0, jp);  // one request per microsecond
    auto ns = [&](double q) { return static_cast<double>(l.ack.percentile(q)) / cpn; };
    std::printf("             ack latency at 1 M req/s: p50 %4.0f ns  p99 %5.0f ns  p99.9 %6.0f ns  max %8.0f ns\n",
                ns(0.5), ns(0.99), ns(0.999), static_cast<double>(l.ack.max()) / cpn);
  }
  if (argc <= 2) std::filesystem::remove(journal_path);  // keep a journal the user asked for
  return 0;
}

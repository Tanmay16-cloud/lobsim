// Tests for milestone 4: wire protocol, SPSC ring, journal, gateway, and the
// threaded pipeline's determinism.

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

#include "lobsim/engine.hpp"
#include "lobsim/journal.hpp"
#include "lobsim/market_data.hpp"
#include "lobsim/protocol.hpp"
#include "lobsim/spsc_ring.hpp"

namespace lobsim {
namespace {

using wire::DecodeStatus;
using wire::Report;
using wire::Request;

// Random requests of every kind, including bad values the book must reject
// and ids that collide, over a narrow price band so plenty of them trade.
std::vector<Request> random_requests(std::uint64_t seed, int n) {
  std::mt19937_64 rng(seed);
  auto pick = [&](std::uint64_t k) { return rng() % k; };
  std::vector<Request> out;
  OrderId next = 1;
  for (int i = 0; i < n; ++i) {
    Request r;
    const auto op = pick(100);
    if (op < 60) {
      r.kind = Request::Kind::New;
      NewOrder& o = r.order;
      o.id = pick(50) == 0 ? 1 + pick(next) : next++;
      o.side = pick(2) ? Side::Buy : Side::Sell;
      o.qty = static_cast<Qty>(pick(30));  // includes 0: rejected
      o.type = static_cast<OrderType>(pick(10) < 7 ? 0 : pick(4));
      o.tif = static_cast<TimeInForce>(pick(10) < 7 ? 0 : pick(3));
      o.price = 95 + static_cast<Price>(pick(11));
      o.stop_price = 95 + static_cast<Price>(pick(11));
      o.display = pick(8) == 0 ? static_cast<Qty>(1 + pick(5)) : 0;
      o.post_only = pick(10) == 0;
      o.owner = static_cast<OwnerId>(pick(4));
      o.stp = static_cast<StpMode>(pick(4));
    } else if (op < 85) {
      r.kind = Request::Kind::Cancel;
      r.order.id = 1 + pick(next);
    } else {
      r.kind = Request::Kind::Modify;
      r.order.id = 1 + pick(next);
      r.order.price = 95 + static_cast<Price>(pick(11));
      r.order.qty = static_cast<Qty>(pick(30));
    }
    out.push_back(r);
  }
  return out;
}

std::vector<std::byte> encode_all(const std::vector<Request>& reqs) {
  std::vector<std::byte> bytes;
  std::byte frame[wire::kMaxFrameSize];
  for (const auto& r : reqs) {
    const std::size_t n = wire::encode(r, frame);
    bytes.insert(bytes.end(), frame, frame + n);
  }
  return bytes;
}

// Requests have no ==; two requests are equal if they encode identically.
std::vector<std::byte> bytes_of(const Request& r) {
  std::byte frame[wire::kMaxFrameSize];
  return {frame, frame + wire::encode(r, frame)};
}

// ---- protocol -------------------------------------------------------------

TEST(Protocol, RequestRoundTrip) {
  for (const Request& r : random_requests(1, 5000)) {
    const auto bytes = bytes_of(r);
    Request back;
    const auto res = wire::decode(bytes, back);
    ASSERT_EQ(res.status, DecodeStatus::Ok);
    ASSERT_EQ(res.size, bytes.size());
    ASSERT_EQ(bytes_of(back), bytes);
    ASSERT_EQ(back.kind, r.kind);
    ASSERT_EQ(back.order.id, r.order.id);
    if (r.kind != Request::Kind::Cancel) {
      ASSERT_EQ(back.order.qty, r.order.qty);
      ASSERT_EQ(back.order.price, r.order.price);
    }
  }
}

TEST(Protocol, ReportRoundTrip) {
  std::mt19937_64 rng(2);
  for (int i = 0; i < 5000; ++i) {
    Report r;
    r.kind = static_cast<Report::Kind>(rng() % 10);
    r.side = static_cast<Side>(rng() % 2);
    r.code = static_cast<std::uint8_t>(rng());
    r.count = static_cast<std::uint32_t>(rng());
    r.seq = rng();
    r.id = rng();
    r.other = rng();
    r.price = static_cast<Price>(rng());
    r.qty = static_cast<Qty>(rng());
    std::byte buf[wire::kReportSize];
    ASSERT_EQ(wire::encode(r, buf), wire::kReportSize);
    Report back;
    ASSERT_EQ(wire::decode(std::span(buf), back).status, DecodeStatus::Ok);
    ASSERT_EQ(back, r);
  }
}

TEST(Protocol, LittleEndianLayout) {
  Request r;
  r.kind = Request::Kind::Cancel;
  r.order.id = 0x0102030405060708ull;
  const auto b = bytes_of(r);
  const std::vector<int> want = {11, 0, 'X', 8, 7, 6, 5, 4, 3, 2, 1};
  ASSERT_EQ(b.size(), want.size());
  for (std::size_t i = 0; i < want.size(); ++i) EXPECT_EQ(static_cast<int>(b[i]), want[i]);
}

TEST(Protocol, RejectsMalformedFrames) {
  Request r;
  r.kind = Request::Kind::New;
  r.order = {.id = 1, .side = Side::Sell, .qty = 5, .price = 100};
  const auto good = bytes_of(r);
  Request out;

  EXPECT_EQ(wire::decode(std::span(good).first(2), out).status, DecodeStatus::NeedMore);
  EXPECT_EQ(wire::decode(std::span(good).first(20), out).status, DecodeStatus::NeedMore);

  auto bad_type = good;
  bad_type[2] = std::byte{'Z'};
  EXPECT_EQ(wire::decode(bad_type, out).status, DecodeStatus::BadType);

  auto bad_len = good;
  bad_len[0] = std::byte{60};
  EXPECT_EQ(wire::decode(bad_len, out).status, DecodeStatus::BadLength);

  auto bad_side = good;
  bad_side[11] = std::byte{2};  // the side byte follows the 8-byte id
  EXPECT_EQ(wire::decode(bad_side, out).status, DecodeStatus::BadField);

  auto bad_flags = good;
  bad_flags[14] = std::byte{0x80};
  EXPECT_EQ(wire::decode(bad_flags, out).status, DecodeStatus::BadField);
}

// Each enum field of a new-order frame, set to its first undefined value,
// must be refused. (Undefined values re-encode to the same bytes, so the
// garbage test below cannot catch a decoder that lets them through.)
TEST(Protocol, EveryEnumFieldIsRangeChecked) {
  Request r;
  r.order = {.id = 1, .side = Side::Sell, .qty = 5, .price = 100};
  const auto good = bytes_of(r);
  struct Field {
    const char* name;
    std::size_t offset;
    int first_invalid;
  };
  // Offsets: 3-byte header, 8-byte id, then side, type, tif, flags; stp is last.
  for (const Field f : {Field{"side", 11, 2}, Field{"type", 12, 4}, Field{"tif", 13, 3},
                        Field{"flags", 14, 2}, Field{"stp", good.size() - 1, 4}}) {
    for (int v = f.first_invalid - 1; v <= 255; ++v) {
      auto b = good;
      b[f.offset] = static_cast<std::byte>(v);
      Request out;
      const auto st = wire::decode(b, out).status;
      if (v < f.first_invalid) {
        EXPECT_EQ(st, DecodeStatus::Ok) << f.name << " = " << v;
      } else {
        EXPECT_EQ(st, DecodeStatus::BadField) << f.name << " = " << v;
      }
    }
  }
}

// Random garbage and single-byte corruptions of valid frames. Decoding must
// never read past the buffer (AddressSanitizer checks that in CI), and
// anything accepted must re-encode to exactly the bytes it came from, so
// there is only one valid encoding of each message.
TEST(Protocol, GarbageNeverMisdecodes) {
  std::mt19937_64 rng(3);
  const auto valid = encode_all(random_requests(4, 2000));
  for (int i = 0; i < 200'000; ++i) {
    std::vector<std::byte> buf;
    if (i % 2) {
      buf.resize(rng() % 64);
      for (auto& b : buf) b = static_cast<std::byte>(rng());
    } else {
      const std::size_t start = rng() % (valid.size() - wire::kMaxFrameSize);
      buf.assign(valid.begin() + static_cast<std::ptrdiff_t>(start),
                 valid.begin() + static_cast<std::ptrdiff_t>(start + wire::kMaxFrameSize));
      buf[rng() % buf.size()] ^= static_cast<std::byte>(1 + rng() % 255);
    }
    Request r;
    const auto res = wire::decode(buf, r);
    if (res.status == DecodeStatus::Ok) {
      ASSERT_LE(res.size, buf.size());
      ASSERT_EQ(bytes_of(r), std::vector<std::byte>(buf.begin(),
                                                    buf.begin() + static_cast<std::ptrdiff_t>(res.size)));
    }
  }
}

// ---- SPSC ring ------------------------------------------------------------

TEST(SpscRing, FullEmptyAndWrap) {
  SpscRing<int> ring(4);
  int v = 0;
  EXPECT_FALSE(ring.try_pop(v));
  for (int round = 0; round < 10; ++round) {  // wraps the indexes many times
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(ring.try_push(round * 10 + i));
    EXPECT_FALSE(ring.try_push(99));
    EXPECT_EQ(ring.size(), 4u);
    for (int i = 0; i < 4; ++i) {
      ASSERT_TRUE(ring.try_pop(v));
      EXPECT_EQ(v, round * 10 + i);
    }
    EXPECT_FALSE(ring.try_pop(v));
  }
  EXPECT_EQ(SpscRing<int>(5).capacity(), 8u);
}

// Two threads through a deliberately tiny ring, so it is constantly full
// or empty and both slow paths race. Every value must arrive once, in order.
TEST(SpscRing, TwoThreadsInOrderNoLoss) {
  struct Item {
    std::uint64_t seq, check;
  };
  SpscRing<Item> ring(8);
  constexpr std::uint64_t kCount = 3'000'000;
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kCount; ++i) ring.push({i, i * 0x9E3779B97F4A7C15ull});
  });
  std::uint64_t expected = 0;
  bool ok = true;
  while (expected < kCount) {
    Item it;
    if (!ring.try_pop(it)) {
      cpu_relax();
      continue;
    }
    if (it.seq != expected || it.check != expected * 0x9E3779B97F4A7C15ull) ok = false;
    ++expected;
  }
  producer.join();
  EXPECT_TRUE(ok);
  EXPECT_TRUE(ring.empty());
}

// ---- journal --------------------------------------------------------------

std::string temp_path(const char* name) {
  return (std::filesystem::temp_directory_path() / name).string();
}

TEST(Journal, WriteAndReadBack) {
  const auto reqs = random_requests(5, 20'000);
  const auto path = temp_path("lobsim_journal_test.bin");
  {
    JournalWriter w(path, 4096);  // small buffer: many flushes
    for (const auto& r : reqs) w.append(r);
    EXPECT_EQ(w.records(), reqs.size());
  }
  const auto j = read_journal(path);
  EXPECT_FALSE(j.torn_tail);
  ASSERT_EQ(j.requests.size(), reqs.size());
  for (std::size_t i = 0; i < reqs.size(); ++i) ASSERT_EQ(bytes_of(j.requests[i]), bytes_of(reqs[i]));
  std::filesystem::remove(path);
}

// Cuts the journal at every byte offset inside the last record, as a crash
// mid-write would. Every earlier record must survive and the tail must be
// reported as torn.
TEST(Journal, TornTailAtEveryOffset) {
  const auto reqs = random_requests(6, 50);
  const auto path = temp_path("lobsim_journal_torn.bin");
  {
    JournalWriter w(path);
    for (const auto& r : reqs) w.append(r);
  }
  const auto full = read_file(path);
  const std::size_t last = kRecordHeader + bytes_of(reqs.back()).size();
  for (std::size_t cut = 1; cut < last; ++cut) {
    const auto j = parse_journal(std::span(full).first(full.size() - cut));
    ASSERT_EQ(j.requests.size(), reqs.size() - 1) << "cut " << cut;
    ASSERT_TRUE(j.torn_tail);
    ASSERT_EQ(j.valid_bytes, full.size() - last);
  }
  std::filesystem::remove(path);
}

TEST(Journal, CorruptionStopsAtTheDamagedRecord) {
  const auto reqs = random_requests(7, 100);
  const auto path = temp_path("lobsim_journal_corrupt.bin");
  {
    JournalWriter w(path);
    for (const auto& r : reqs) w.append(r);
  }
  auto data = read_file(path);
  // Flip a byte inside record 40's frame: the checksum must catch it.
  std::size_t pos = sizeof kJournalMagic;
  for (int i = 0; i < 40; ++i) pos += kRecordHeader + bytes_of(reqs[static_cast<std::size_t>(i)]).size();
  data[pos + kRecordHeader + 5] ^= std::byte{0x10};
  const auto j = parse_journal(data);
  EXPECT_EQ(j.requests.size(), 40u);
  EXPECT_TRUE(j.torn_tail);

  data[0] = std::byte{'X'};
  EXPECT_THROW(parse_journal(data), std::runtime_error);
  std::filesystem::remove(path);
}

TEST(Journal, Crc32KnownValue) {
  const char* s = "123456789";
  EXPECT_EQ(crc32(reinterpret_cast<const std::byte*>(s), 9), 0xCBF43926u);  // standard check value
}

// ---- gateway --------------------------------------------------------------

std::vector<Request> drain(SpscRing<Request>& ring) {
  std::vector<Request> out;
  Request r;
  while (ring.try_pop(r)) out.push_back(r);
  return out;
}

// The same byte stream fed in random pieces (1 to 120 bytes, so frames and
// even headers are split) must yield exactly the same requests.
TEST(Gateway, ReassemblesFramesSplitAcrossReads) {
  const auto reqs = random_requests(8, 3000);
  const auto bytes = encode_all(reqs);
  for (std::uint64_t seed = 1; seed <= 5; ++seed) {
    SpscRing<Request> ring(1 << 13);
    Gateway gw(ring);
    std::mt19937_64 rng(seed);
    std::span<const std::byte> rest(bytes);
    while (!rest.empty()) {
      const std::size_t n = std::min<std::size_t>(rest.size(), 1 + rng() % 120);
      ASSERT_TRUE(gw.feed(rest.first(n)));
      rest = rest.subspan(n);
    }
    const auto got = drain(ring);
    ASSERT_EQ(got.size(), reqs.size());
    for (std::size_t i = 0; i < reqs.size(); ++i) ASSERT_EQ(bytes_of(got[i]), bytes_of(reqs[i]));
    EXPECT_EQ(gw.malformed(), 0u);
  }
}

TEST(Gateway, SkipsBadFieldsAndStopsOnFramingErrors) {
  Request good;
  good.order = {.id = 1, .side = Side::Buy, .qty = 5, .price = 100};
  auto a = bytes_of(good);
  auto bad = a;
  bad[11] = std::byte{7};  // undefined side: skippable
  auto broken = a;
  broken[0] = std::byte{200};  // impossible length: the stream is lost
  std::vector<std::byte> stream;
  for (const auto* f : {&a, &bad, &a, &broken, &a}) stream.insert(stream.end(), f->begin(), f->end());

  SpscRing<Request> ring(16);
  Gateway gw(ring);
  EXPECT_FALSE(gw.feed(stream));
  EXPECT_TRUE(gw.failed());
  EXPECT_EQ(gw.accepted(), 2u);
  EXPECT_EQ(gw.malformed(), 2u);
  EXPECT_EQ(drain(ring).size(), 2u);
  EXPECT_FALSE(gw.feed(a));  // nothing more is read from a failed session
}

TEST(Gateway, BadHeaderInSplitFrameFailsAtOnce) {
  Request good;
  good.order = {.id = 1, .side = Side::Buy, .qty = 5, .price = 100};
  auto f = bytes_of(good);
  f[0] = std::byte{0xFF};
  f[1] = std::byte{0xFF};  // claims 65535 bytes
  SpscRing<Request> ring(16);
  Gateway gw(ring);
  EXPECT_TRUE(gw.feed(std::span(f).first(1)));
  EXPECT_FALSE(gw.feed(std::span(f).subspan(1, 4)));  // header complete: rejected now
  EXPECT_TRUE(gw.failed());
}

// ---- end to end -----------------------------------------------------------

// Runs the full pipeline on three threads, gateway (fed in random pieces),
// engine (journaling), and publisher (collecting reports), and checks:
//   * report sequence numbers run 1..N with no gaps,
//   * the reports equal a single-threaded replay of the original requests,
//   * the journal holds every request, and replaying it gives the same
//     reports again,
//   * L2 depth rebuilt from the published market data equals the engine's.
template <class Levels>
void pipeline_round_trip(std::uint64_t seed) {
  const auto reqs = random_requests(seed, 40'000);
  const auto bytes = encode_all(reqs);
  const auto path = temp_path("lobsim_pipeline_journal.bin");

  SpscRing<Request> in(256);
  SpscRing<Report> out(256);
  std::atomic<bool> stop{false}, engine_done{false};
  std::vector<Report> published;
  DepthBook depth;
  std::uint64_t engine_reports = 0;
  std::vector<LevelView> engine_bids, engine_asks;
  {
    JournalWriter journal(path);
    MatchingEngine<Levels> engine(in, out, &journal, BookOptions{.max_price = 4095});
    std::thread engine_thread([&] {
      engine.run(stop);
      engine_done.store(true, std::memory_order_release);
    });
    std::thread publisher([&] {
      Report r;
      for (;;) {
        if (out.try_pop(r)) {
          published.push_back(r);
          if (r.kind == Report::Kind::Level) depth.on_level(r.side, r.price, r.qty, r.count);
        } else if (engine_done.load(std::memory_order_acquire) && out.empty()) {
          break;
        } else {
          cpu_relax();
        }
      }
    });
    Gateway gw(in);
    std::mt19937_64 rng(seed);
    std::span<const std::byte> rest(bytes);
    while (!rest.empty()) {
      const std::size_t n = std::min<std::size_t>(rest.size(), 1 + rng() % 1500);
      if (!gw.feed(rest.first(n))) {
        ADD_FAILURE() << "gateway rejected a valid stream";  // still join the threads below
        break;
      }
      rest = rest.subspan(n);
    }
    stop.store(true, std::memory_order_release);
    engine_thread.join();
    publisher.join();
    engine_reports = engine.reports();
    engine_bids = engine.book().depth(Side::Buy, SIZE_MAX);
    engine_asks = engine.book().depth(Side::Sell, SIZE_MAX);
    EXPECT_EQ(engine.processed(), reqs.size());
  }

  ASSERT_EQ(published.size(), engine_reports);
  for (std::size_t i = 0; i < published.size(); ++i) ASSERT_EQ(published[i].seq, i + 1);

  const auto direct = replay<Levels>(reqs, BookOptions{.max_price = 4095});
  ASSERT_EQ(direct, published);

  const auto j = read_journal(path);
  EXPECT_FALSE(j.torn_tail);
  ASSERT_EQ(j.requests.size(), reqs.size());
  ASSERT_EQ(replay<Levels>(j.requests, BookOptions{.max_price = 4095}), published);

  EXPECT_EQ(depth.depth(Side::Buy, SIZE_MAX), engine_bids);
  EXPECT_EQ(depth.depth(Side::Sell, SIZE_MAX), engine_asks);
  std::filesystem::remove(path);
}

TEST(Pipeline, ThreadedRunMatchesReplaySortedVector) {
  for (std::uint64_t seed = 1; seed <= 3; ++seed) {
    pipeline_round_trip<SortedVectorLevels>(seed);
    if (HasFatalFailure()) return;
  }
}

TEST(Pipeline, ThreadedRunMatchesReplayArray) {
  for (std::uint64_t seed = 11; seed <= 13; ++seed) {
    pipeline_round_trip<ArrayLevels>(seed);
    if (HasFatalFailure()) return;
  }
}

}  // namespace
}  // namespace lobsim

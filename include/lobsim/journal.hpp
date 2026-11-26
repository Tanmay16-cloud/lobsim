// An append-only journal of the engine's input, for deterministic replay.
//
// Matching is deterministic: the same requests in the same order always
// produce the same reports. So the engine journals only its *input*, in
// the order it processes it, before acting on each request (write-ahead).
// Replaying a journal into a fresh book reproduces every trade, report and
// market data update exactly, which supports recovery after a crash, audit,
// and reproducing a production incident offline.
//
// File layout:
//
//   "LOBSIMJ1"                          8-byte magic and format version
//   record*                             one per request
//     u32 length of the frame           little-endian
//     u32 CRC-32 of the frame
//     frame                             a request frame (see protocol.hpp)
//
// A crash can leave the last record half written. A reader stops at the
// first record that is incomplete, fails its checksum, or does not decode,
// and reports that it found a torn tail. Every record before it is intact.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "lobsim/protocol.hpp"

namespace lobsim {

// CRC-32 (IEEE 802.3, the zlib/PNG polynomial), table-driven.
inline std::uint32_t crc32(const std::byte* data, std::size_t n, std::uint32_t crc = 0) {
  static constexpr auto table = [] {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  crc = ~crc;
  for (std::size_t i = 0; i < n; ++i) {
    crc = table[(crc ^ static_cast<std::uint8_t>(data[i])) & 0xFF] ^ (crc >> 8);
  }
  return ~crc;
}

inline constexpr char kJournalMagic[8] = {'L', 'O', 'B', 'S', 'I', 'M', 'J', '1'};
inline constexpr std::size_t kRecordHeader = 8;

// Buffers records in memory and writes them out in large blocks, so the
// matching thread pays for a memcpy per request, not a system call. flush()
// hands the buffer to the operating system. It does not force it to disk:
// that would need an fsync, which costs milliseconds, and real exchanges
// get the same guarantee by replicating the journal instead.
class JournalWriter {
 public:
  explicit JournalWriter(const std::string& path, std::size_t buffer_bytes = 1 << 20)
      : out_(path, std::ios::binary | std::ios::trunc), buf_(buffer_bytes) {
    if (!out_) throw std::runtime_error("cannot open journal " + path);
    out_.write(kJournalMagic, sizeof kJournalMagic);
  }

  JournalWriter(const JournalWriter&) = delete;
  JournalWriter& operator=(const JournalWriter&) = delete;
  ~JournalWriter() {
    try {
      flush();
    } catch (...) {
      // Destructors must not throw; call flush() explicitly to see errors.
    }
  }

  void append(const wire::Request& r) {
    if (used_ + kRecordHeader + wire::kMaxFrameSize > buf_.size()) flush();
    std::byte* rec = buf_.data() + used_;
    const std::size_t n = wire::encode(r, rec + kRecordHeader);
    wire::detail::Writer w(rec);
    w.u32(static_cast<std::uint32_t>(n));
    w.u32(crc32(rec + kRecordHeader, n));
    used_ += kRecordHeader + n;
    ++records_;
  }

  void flush() {
    if (used_ > 0) {
      out_.write(reinterpret_cast<const char*>(buf_.data()), static_cast<std::streamsize>(used_));
      used_ = 0;
    }
    out_.flush();
    if (!out_) throw std::runtime_error("journal write failed");
  }

  std::uint64_t records() const noexcept { return records_; }

 private:
  std::ofstream out_;
  std::vector<std::byte> buf_;
  std::size_t used_ = 0;
  std::uint64_t records_ = 0;
};

struct JournalContents {
  std::vector<wire::Request> requests;
  bool torn_tail = false;      // bytes after the last valid record were discarded
  std::size_t valid_bytes = 0; // length of the intact prefix, header included
};

// Parses a journal image held in memory. Throws if the header is wrong, since
// that is not a torn write but the wrong file.
inline JournalContents parse_journal(std::span<const std::byte> data) {
  if (data.size() < sizeof kJournalMagic ||
      std::memcmp(data.data(), kJournalMagic, sizeof kJournalMagic) != 0) {
    throw std::runtime_error("not a lobsim journal");
  }
  JournalContents out;
  std::size_t pos = sizeof kJournalMagic;
  while (pos < data.size()) {
    if (data.size() - pos < kRecordHeader) break;
    wire::detail::Reader rd(data.data() + pos);
    const std::uint32_t len = rd.u32();
    const std::uint32_t crc = rd.u32();
    if (len > wire::kMaxFrameSize || data.size() - pos - kRecordHeader < len) break;
    const std::byte* frame = data.data() + pos + kRecordHeader;
    if (crc32(frame, len) != crc) break;
    wire::Request r;
    const auto res = wire::decode(std::span(frame, len), r);
    if (res.status != wire::DecodeStatus::Ok || res.size != len) break;
    out.requests.push_back(r);
    pos += kRecordHeader + len;
  }
  out.valid_bytes = pos;
  out.torn_tail = pos != data.size();
  return out;
}

inline std::vector<std::byte> read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) throw std::runtime_error("cannot open " + path);
  const auto size = static_cast<std::size_t>(in.tellg());
  std::vector<std::byte> data(size);
  in.seekg(0);
  in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size));
  return data;
}

inline JournalContents read_journal(const std::string& path) {
  const auto data = read_file(path);
  return parse_journal(data);
}

}  // namespace lobsim

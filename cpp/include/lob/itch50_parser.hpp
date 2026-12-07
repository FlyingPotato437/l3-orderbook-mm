#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "lob/types.hpp"

namespace lob {

/// Read-only mmap of a whole file (zero-copy).
class MappedFile {
 public:
  MappedFile() = default;
  explicit MappedFile(const std::string& path) { open(path); }
  ~MappedFile() { close(); }
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;
  MappedFile(MappedFile&& o) noexcept : data_(o.data_), size_(o.size_) {
    o.data_ = nullptr;
    o.size_ = 0;
  }

  void open(const std::string& path) {
    close();
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      throw std::runtime_error("cannot open " + path);
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
      ::close(fd);
      throw std::runtime_error("fstat failed " + path);
    }
    size_ = static_cast<size_t>(st.st_size);
    if (size_ > 0) {
      void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
      if (p == MAP_FAILED) {
        ::close(fd);
        size_ = 0;
        throw std::runtime_error("mmap failed " + path);
      }
      ::madvise(p, size_, MADV_SEQUENTIAL);
      data_ = static_cast<const uint8_t*>(p);
    }
    ::close(fd);
  }
  void close() noexcept {
    if (data_ != nullptr) {
      ::munmap(const_cast<uint8_t*>(data_), size_);
    }
    data_ = nullptr;
    size_ = 0;
  }
  [[nodiscard]] const uint8_t* data() const noexcept { return data_; }
  [[nodiscard]] size_t size() const noexcept { return size_; }

 private:
  const uint8_t* data_{nullptr};
  size_t size_{0};
};

namespace itch {

inline uint16_t be16(const uint8_t* p) noexcept { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
inline uint32_t be32(const uint8_t* p) noexcept {
  return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}
inline uint64_t be48(const uint8_t* p) noexcept {
  return (uint64_t{p[0]} << 40) | (uint64_t{p[1]} << 32) | (uint64_t{p[2]} << 24) |
         (uint64_t{p[3]} << 16) | (uint64_t{p[4]} << 8) | p[5];
}
inline uint64_t be64(const uint8_t* p) noexcept {
  return (uint64_t{be32(p)} << 32) | be32(p + 4);
}
inline void put16(uint8_t* p, uint16_t v) noexcept { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline void put32(uint8_t* p, uint32_t v) noexcept { put16(p, uint16_t(v >> 16)); put16(p + 2, uint16_t(v)); }
inline void put48(uint8_t* p, uint64_t v) noexcept { put16(p, uint16_t(v >> 32)); put32(p + 2, uint32_t(v)); }
inline void put64(uint8_t* p, uint64_t v) noexcept { put32(p, uint32_t(v >> 32)); put32(p + 4, uint32_t(v)); }

/// Exact NASDAQ TotalView-ITCH 5.0 payload lengths (bytes, excluding the 2-byte frame length).
/// Returns 0 for unknown message types.
constexpr uint16_t msg_len(uint8_t type) noexcept {
  switch (type) {
    case 'S': return 12;  case 'R': return 39;  case 'H': return 25;  case 'Y': return 20;
    case 'L': return 26;  case 'V': return 35;  case 'W': return 12;  case 'K': return 28;
    case 'J': return 35;  case 'h': return 21;  case 'A': return 36;  case 'F': return 40;
    case 'E': return 31;  case 'C': return 36;  case 'X': return 23;  case 'D': return 19;
    case 'U': return 35;  case 'P': return 44;  case 'Q': return 40;  case 'B': return 19;
    case 'I': return 50;  case 'N': return 20;  case 'O': return 48;
    default: return 0;
  }
}

}  // namespace itch

struct ItchStats {
  std::array<uint64_t, 256> type_counts{};  // per message type, frames with valid length
  uint64_t frames{0};                       // total frames decoded (known + unknown)
  uint64_t events{0};                       // L3Events emitted
  uint64_t unknown{0};                      // unknown message type (frame skipped by length)
  uint64_t parse_errors{0};                 // known type with wrong length / zero-length frame
  uint64_t bytes_consumed{0};
  bool truncated_tail{false};               // stream ended mid-frame (e.g. cut .gz); not an error
  size_t truncated_bytes{0};
  [[nodiscard]] uint64_t count(char t) const noexcept { return type_counts[uint8_t(t)]; }
};

/// NASDAQ ITCH 5.0 parser over a 2-byte big-endian length-prefixed frame stream.
class Itch50Parser {
 public:
  Itch50Parser() : tickers_(65536) {}

  /// Parse a buffer; `on_event(const L3Event&)` per order-book-affecting message.
  /// State (ticker map) persists across calls so a stream may be fed in chunks only if
  /// each chunk ends on a frame boundary (bytes_consumed tells you where to resume).
  template <typename F>
  ItchStats parse(const uint8_t* data, size_t len, F&& on_event) {
    ItchStats st;
    size_t off = 0;
    while (off < len) {
      if (len - off < 2) {
        st.truncated_tail = true;
        st.truncated_bytes = len - off;
        break;
      }
      const uint16_t flen = itch::be16(data + off);
      if (flen == 0) {  // malformed: skip the length word
        ++st.parse_errors;
        off += 2;
        continue;
      }
      if (len - off - 2 < flen) {
        st.truncated_tail = true;
        st.truncated_bytes = len - off;
        break;
      }
      handle(data + off + 2, flen, st, on_event);
      off += 2 + flen;
    }
    st.bytes_consumed = off;
    return st;
  }

  template <typename F>
  ItchStats parse_file(const std::string& path, F&& on_event) {
    MappedFile mf(path);
    return parse(mf.data(), mf.size(), std::forward<F>(on_event));
  }

  /// Ticker for a stock_locate learned from 'R' messages ("" if unknown).
  [[nodiscard]] std::string ticker(uint16_t locate) const { return tickers_[locate]; }
  [[nodiscard]] size_t known_tickers() const noexcept {
    size_t n = 0;
    for (const auto& t : tickers_) n += !t.empty();
    return n;
  }

 private:
  template <typename F>
  void handle(const uint8_t* p, uint16_t flen, ItchStats& st, F& emit) {
    const uint8_t type = p[0];
    ++st.frames;
    const uint16_t want = itch::msg_len(type);
    if (want == 0) {
      ++st.unknown;
      return;
    }
    if (want != flen) {
      ++st.parse_errors;
      return;
    }
    ++st.type_counts[type];
    L3Event e;
    e.stock_locate = itch::be16(p + 1);
    e.ts_event = itch::be48(p + 5);
    e.ts_recv = e.ts_event;
    switch (type) {
      case 'R': {
        std::string s(reinterpret_cast<const char*>(p + 11), 8);
        while (!s.empty() && s.back() == ' ') s.pop_back();
        tickers_[e.stock_locate] = std::move(s);
        return;
      }
      case 'A':
      case 'F':
        e.type = EventType::Add;
        e.order_id = itch::be64(p + 11);
        e.side = p[19] == 'S' ? Side::Ask : Side::Bid;
        e.qty = itch::be32(p + 20);
        e.price = static_cast<Price>(itch::be32(p + 32));
        break;
      case 'E':
        e.type = EventType::Execute;
        e.order_id = itch::be64(p + 11);
        e.qty = itch::be32(p + 19);
        break;
      case 'C':
        e.type = EventType::ExecuteWithPrice;
        e.order_id = itch::be64(p + 11);
        e.qty = itch::be32(p + 19);
        e.price = static_cast<Price>(itch::be32(p + 32));
        break;
      case 'X':
        e.type = EventType::Cancel;
        e.order_id = itch::be64(p + 11);
        e.qty = itch::be32(p + 19);
        break;
      case 'D':
        e.type = EventType::Delete;
        e.order_id = itch::be64(p + 11);
        break;
      case 'U':
        e.type = EventType::Replace;
        e.order_id = itch::be64(p + 11);
        e.new_order_id = itch::be64(p + 19);
        e.qty = itch::be32(p + 27);
        e.price = static_cast<Price>(itch::be32(p + 31));
        break;
      case 'P':
        e.type = EventType::Trade;
        e.order_id = itch::be64(p + 11);
        e.side = p[19] == 'S' ? Side::Ask : Side::Bid;
        e.qty = itch::be32(p + 20);
        e.price = static_cast<Price>(itch::be32(p + 32));
        break;
      default:
        return;  // counted only (S, H, Y, L, V, W, K, J, h, Q, B, I, N, O)
    }
    ++st.events;
    emit(static_cast<const L3Event&>(e));
  }

  std::vector<std::string> tickers_;
};

}  // namespace lob

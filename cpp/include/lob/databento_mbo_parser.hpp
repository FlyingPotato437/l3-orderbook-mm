#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include "lob/itch50_parser.hpp"  // MappedFile
#include "lob/types.hpp"

namespace lob {

#pragma pack(push, 1)
/// Databento MBO record (DBN v2 layout, little-endian, 56 bytes). Flat stream, no file header.
struct MboMsg {
  uint8_t length;         // record size in 4-byte words (14)
  uint8_t rtype;          // 0xA0 for MBO
  uint16_t publisher_id;
  uint32_t instrument_id;
  uint64_t ts_event;      // ns since epoch (exchange)
  uint64_t order_id;
  int64_t price;          // 1e-9 fixed point; INT64_MAX = undefined
  uint32_t size;
  uint8_t flags;
  uint8_t channel_id;
  char action;            // A add, C cancel, M modify, T trade, F fill, R clear
  char side;              // A ask, B bid, N none
  uint64_t ts_recv;       // ns since epoch (capture)
  int32_t ts_in_delta;    // ts_recv - exchange send ts
  uint32_t sequence;
};
#pragma pack(pop)
static_assert(sizeof(MboMsg) == 56, "MboMsg must be 56 bytes");
static_assert(offsetof(MboMsg, order_id) == 16 && offsetof(MboMsg, size) == 32 &&
              offsetof(MboMsg, action) == 38 && offsetof(MboMsg, ts_recv) == 40 &&
              offsetof(MboMsg, sequence) == 52);

inline constexpr uint8_t kMboRType = 0xA0;
inline constexpr int64_t kMboUndefPrice = INT64_MAX;
inline constexpr int64_t kMboPricePerTick = 100000;  // 1e-9 -> 1e-4

struct MboStats {
  uint64_t records{0};
  uint64_t events{0};
  uint64_t unknown_actions{0};
  uint64_t bad_records{0};   // wrong rtype/length
  uint64_t action_counts[256]{};
  bool truncated_tail{false};
  size_t truncated_bytes{0};
  uint64_t bytes_consumed{0};
};

class MboParser {
 public:
  /// Convert a 1e-9 price to 1e-4 ticks (undefined => 0).
  static Price to_ticks(int64_t p) noexcept {
    return p == kMboUndefPrice ? 0 : static_cast<Price>(p / kMboPricePerTick);
  }
  static int64_t from_ticks(Price t) noexcept { return t * kMboPricePerTick; }

  template <typename F>
  MboStats parse(const uint8_t* data, size_t len, F&& on_event) const {
    MboStats st;
    size_t off = 0;
    while (off < len) {
      if (len - off < sizeof(MboMsg)) {
        st.truncated_tail = true;
        st.truncated_bytes = len - off;
        break;
      }
      MboMsg m;
      std::memcpy(&m, data + off, sizeof(m));  // alignment-safe; compiles to loads
      off += sizeof(m);
      ++st.records;
      if (m.rtype != kMboRType || m.length != sizeof(MboMsg) / 4) {
        ++st.bad_records;
        continue;
      }
      ++st.action_counts[uint8_t(m.action)];
      L3Event e;
      e.ts_event = m.ts_event;
      e.ts_recv = m.ts_recv;
      e.order_id = m.order_id;
      e.price = to_ticks(m.price);
      e.qty = m.size;
      e.stock_locate = static_cast<uint16_t>(m.instrument_id);
      e.side = m.side == 'A' ? Side::Ask : Side::Bid;
      switch (m.action) {
        case 'A': e.type = EventType::Add; break;
        case 'C': e.type = EventType::Cancel; break;
        case 'M': e.type = EventType::Replace; e.new_order_id = m.order_id; break;
        case 'T': e.type = EventType::Trade; break;
        case 'F': e.type = EventType::Execute; break;
        case 'R': e.type = EventType::Clear; break;
        default: ++st.unknown_actions; continue;
      }
      ++st.events;
      on_event(static_cast<const L3Event&>(e));
    }
    st.bytes_consumed = off;
    return st;
  }

  template <typename F>
  MboStats parse_file(const std::string& path, F&& on_event) const {
    MappedFile mf(path);
    return parse(mf.data(), mf.size(), std::forward<F>(on_event));
  }
};

}  // namespace lob

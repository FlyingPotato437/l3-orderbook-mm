#pragma once

#include <cstdint>
#include <limits>
#include <type_traits>

namespace lob {

using Price = int64_t;      // 10^-4 USD ticks ($1.0000 == 10000)
using Qty = uint32_t;
using OrderId = uint64_t;
using TimestampNs = uint64_t;

inline constexpr Price kTickScale = 10000;

enum class Side : uint8_t {
  Bid = 0,
  Ask = 1,
};

enum class EventType : uint8_t {
  Add = 0,
  Execute = 1,
  ExecuteWithPrice = 2,
  Cancel = 3,
  Delete = 4,
  Replace = 5,
  Trade = 6,
  Clear = 7,
};

struct OrderNode;

struct PriceLevel {
  OrderNode* head{nullptr};
  OrderNode* tail{nullptr};
  uint64_t total_qty{0};
  Price price{0};
  uint32_t order_count{0};
  Side side{Side::Bid};
};

struct OrderNode {
  OrderNode* prev{nullptr};
  OrderNode* next{nullptr};
  PriceLevel* level{nullptr};
  OrderId order_id{0};
  Price price{0};
  TimestampNs ts_event{0};
  uint64_t seq{0};
  Qty qty{0};
  Qty initial_qty{0};
  Side side{Side::Bid};
  bool is_strategy{false};
};

struct L3Event {
  TimestampNs ts_event{0};
  TimestampNs ts_recv{0};
  OrderId order_id{0};
  OrderId new_order_id{0};
  Price price{0};
  Qty qty{0};
  uint16_t stock_locate{0};
  Side side{Side::Bid};
  EventType type{EventType::Add};
};

static_assert(std::is_trivially_copyable_v<L3Event>,
              "L3Event must remain trivially copyable for SPSC/mmap zero-copy transport");

struct LevelSnapshot {
  Price price{0};
  Qty total_qty{0};  // saturates at UINT32_MAX
  uint32_t order_count{0};
  friend bool operator==(const LevelSnapshot&, const LevelSnapshot&) = default;
};

/// Result of execute_order / execute_with_price.
struct ExecResult {
  bool ok{false};
  Qty executed{0};
  Price price{0};  // trade price (ticks)
};

/// Returned by best_bid()/best_ask() when that side is empty (no valid price is 0).
inline constexpr Price kNoPrice = 0;

}  // namespace lob

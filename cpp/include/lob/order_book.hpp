#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

#include "lob/flat_order_map.hpp"
#include "lob/slab_allocator.hpp"
#include "lob/types.hpp"

namespace lob {

struct BookConfig {
  size_t max_orders = size_t{1} << 19;
  size_t max_levels = 65536;
  size_t map_capacity = size_t{1} << 20;  // auto-raised to >= 2 * max_orders
  size_t side_capacity = 16384;           // max distinct price levels per side
  bool pretouch = false;
};

/// Fixed-capacity sorted array of PriceLevel*, ascending by "goodness":
/// bids ascending by price, asks descending by price => best level is back().
/// Near-BBO lookups scan from back() (cache hot); deep levels use binary search.
class FlatLevelSide {
 public:
  FlatLevelSide(Side side, size_t capacity)
      : side_(side), cap_(capacity), data_(new PriceLevel*[capacity]) {}
  FlatLevelSide(const FlatLevelSide&) = delete;
  FlatLevelSide& operator=(const FlatLevelSide&) = delete;

  [[nodiscard]] size_t size() const noexcept { return n_; }
  [[nodiscard]] size_t capacity() const noexcept { return cap_; }
  [[nodiscard]] bool full() const noexcept { return n_ >= cap_; }
  [[nodiscard]] bool empty() const noexcept { return n_ == 0; }
  [[nodiscard]] PriceLevel* best() const noexcept { return n_ ? data_[n_ - 1] : nullptr; }
  [[nodiscard]] PriceLevel* at_depth(size_t d) const noexcept {
    return d < n_ ? data_[n_ - 1 - d] : nullptr;
  }
  void clear() noexcept { n_ = 0; }

  /// First index whose level key >= key(price).
  [[nodiscard]] size_t lower_index(Price price) const noexcept {
    const Price k = key(price);
    size_t i = n_;
    for (int steps = 0; i > 0 && steps < kScan; ++steps) {
      if (key(data_[i - 1]->price) < k) {
        return i;
      }
      --i;
    }
    size_t lo = 0, hi = i;  // answer in [0, i]
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (key(data_[mid]->price) < k) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    return lo;
  }

  [[nodiscard]] PriceLevel* level_at(size_t idx, Price price) const noexcept {
    return (idx < n_ && data_[idx]->price == price) ? data_[idx] : nullptr;
  }

  [[nodiscard]] PriceLevel* find(Price price) const noexcept {
    const size_t i = lower_index(price);
    return (i < n_ && data_[i]->price == price) ? data_[i] : nullptr;
  }

  /// Caller guarantees !full() and that idx came from lower_index(level->price).
  void insert_at(size_t idx, PriceLevel* level) noexcept {
    if (idx < n_) {
      std::memmove(data_.get() + idx + 1, data_.get() + idx, (n_ - idx) * sizeof(PriceLevel*));
    }
    data_[idx] = level;
    ++n_;
  }

  void erase(Price price) noexcept {
    const size_t i = lower_index(price);
    if (i < n_ && data_[i]->price == price) {
      if (i + 1 < n_) {
        std::memmove(data_.get() + i, data_.get() + i + 1, (n_ - i - 1) * sizeof(PriceLevel*));
      }
      --n_;
    }
  }

 private:
  static constexpr int kScan = 16;
  [[nodiscard]] Price key(Price p) const noexcept { return side_ == Side::Bid ? p : -p; }

  Side side_;
  size_t cap_;
  std::unique_ptr<PriceLevel*[]> data_;
  size_t n_{0};
};

/// Zero-allocation L3 (order-by-order) limit order book.
/// All memory is acquired in the constructor; no hot-path method allocates.
/// Methods return false / ok=false on rejects (unknown id, duplicate id, zero qty, capacity).
class OrderBook {
 public:
  explicit OrderBook(const BookConfig& cfg = BookConfig{})
      : cfg_(normalize(cfg)),
        orders_(cfg_.max_orders, cfg_.pretouch),
        levels_(cfg_.max_levels, cfg_.pretouch),
        map_(cfg_.map_capacity, cfg_.pretouch),
        bids_(Side::Bid, cfg_.side_capacity),
        asks_(Side::Ask, cfg_.side_capacity) {}

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  // ---- L3 mutations ----
  bool add_order(OrderId id, Side side, Price price, Qty qty, TimestampNs ts = 0,
                 bool is_strategy = false) noexcept {
    if (qty == 0 || price <= 0 || map_.find(id) != nullptr || orders_.full()) {
      return false;
    }
    return add_impl(id, side, price, qty, ts, is_strategy, side_of(side));
  }

  bool cancel_order(OrderId id, Qty cancel_qty) noexcept {
    OrderNode* n = map_.find(id);
    if (n == nullptr || cancel_qty == 0) {
      return false;
    }
    reduce(n, cancel_qty);
    ++event_count_;
    return true;
  }

  bool delete_order(OrderId id) noexcept {
    OrderNode* n = map_.find(id);
    if (n == nullptr) {
      return false;
    }
    remove_node(n);
    ++event_count_;
    return true;
  }

  /// Execute at the order's resting price.
  ExecResult execute_order(OrderId id, Qty exec_qty) noexcept {
    OrderNode* n = map_.find(id);
    if (n == nullptr || exec_qty == 0) {
      return {};
    }
    const Price px = n->price;
    const Qty done = reduce(n, exec_qty);
    ++event_count_;
    return {true, done, px};
  }

  /// NASDAQ 'C': execute at an explicit trade price (order keeps resting price).
  ExecResult execute_with_price(OrderId id, Qty exec_qty, Price trade_price) noexcept {
    OrderNode* n = map_.find(id);
    if (n == nullptr || exec_qty == 0) {
      return {};
    }
    const Qty done = reduce(n, exec_qty);
    ++event_count_;
    return {true, done, trade_price};
  }

  /// ITCH 'U': drop old order, insert new_id at new price/qty at BACK of queue.
  /// Side and strategy flag are inherited. new_id == old_id is allowed.
  bool replace_order(OrderId old_id, OrderId new_id, Qty new_qty, Price new_price,
                     TimestampNs ts = 0) noexcept {
    OrderNode* n = map_.find(old_id);
    if (n == nullptr || new_qty == 0 || new_price <= 0) {
      return false;
    }
    if (new_id != old_id && map_.find(new_id) != nullptr) {
      return false;
    }
    const Side side = n->side;
    const bool strat = n->is_strategy;
    remove_node(n);
    // Capacity was just freed for an order; level capacity may still reject.
    const bool ok = add_impl(new_id, side, new_price, new_qty, ts, strat, side_of(side));
    if (ok) {
      --event_count_;  // add_impl counted; a replace is one event
    }
    ++event_count_;
    return ok;
  }

  void clear() noexcept {
    orders_.reset();
    levels_.reset();
    map_.clear();
    bids_.clear();
    asks_.clear();
    ++event_count_;
  }

  /// Apply one normalized event. Trade (non-displayed) is a no-op returning true.
  bool apply(const L3Event& e) noexcept {
    switch (e.type) {
      case EventType::Add:
        return add_order(e.order_id, e.side, e.price, e.qty, e.ts_event);
      case EventType::Execute:
        return execute_order(e.order_id, e.qty).ok;
      case EventType::ExecuteWithPrice:
        return execute_with_price(e.order_id, e.qty, e.price).ok;
      case EventType::Cancel:
        return cancel_order(e.order_id, e.qty);
      case EventType::Delete:
        return delete_order(e.order_id);
      case EventType::Replace:
        return replace_order(e.order_id, e.new_order_id, e.qty, e.price, e.ts_event);
      case EventType::Trade:
        return true;
      case EventType::Clear:
        clear();
        return true;
    }
    return false;
  }

  // ---- queries (BBO empty => kNoPrice / 0) ----
  [[nodiscard]] Price best_bid() const noexcept {
    const PriceLevel* l = bids_.best();
    return l ? l->price : kNoPrice;
  }
  [[nodiscard]] Price best_ask() const noexcept {
    const PriceLevel* l = asks_.best();
    return l ? l->price : kNoPrice;
  }
  [[nodiscard]] Qty best_bid_qty() const noexcept {
    const PriceLevel* l = bids_.best();
    return l ? sat(l->total_qty) : 0;
  }
  [[nodiscard]] Qty best_ask_qty() const noexcept {
    const PriceLevel* l = asks_.best();
    return l ? sat(l->total_qty) : 0;
  }
  [[nodiscard]] bool has_two_sided() const noexcept { return !bids_.empty() && !asks_.empty(); }
  /// Mid in ticks (may be x.5); 0.0 if not two-sided.
  [[nodiscard]] double mid_price_ticks() const noexcept {
    return has_two_sided() ? 0.5 * static_cast<double>(best_bid() + best_ask()) : 0.0;
  }
  /// ask - bid in ticks (negative if crossed); 0 if not two-sided.
  [[nodiscard]] Price spread_ticks() const noexcept {
    return has_two_sided() ? best_ask() - best_bid() : 0;
  }

  /// Allocation-free L2 snapshot into caller buffer; returns levels written.
  size_t l2_levels_into(Side side, LevelSnapshot* out, size_t depth) const noexcept {
    const FlatLevelSide& s = side_of(side);
    size_t i = 0;
    for (; i < depth; ++i) {
      const PriceLevel* l = s.at_depth(i);
      if (l == nullptr) {
        break;
      }
      out[i] = {l->price, sat(l->total_qty), l->order_count};
    }
    return i;
  }
  [[nodiscard]] std::vector<LevelSnapshot> l2_levels(Side side, size_t depth) const {
    std::vector<LevelSnapshot> v(std::min(depth, side_of(side).size()));
    v.resize(l2_levels_into(side, v.data(), v.size()));
    return v;
  }

  /// Sum of qty of orders ahead of `id` in its level's FIFO queue (0 if unknown id).
  [[nodiscard]] uint64_t queue_ahead(OrderId id) const noexcept {
    const OrderNode* n = map_.find(id);
    if (n == nullptr) {
      return 0;
    }
    uint64_t sum = 0;
    for (const OrderNode* p = n->level->head; p != nullptr && p != n; p = p->next) {
      sum += p->qty;
    }
    return sum;
  }

  [[nodiscard]] const OrderNode* find_order(OrderId id) const noexcept { return map_.find(id); }
  [[nodiscard]] size_t order_count() const noexcept { return orders_.in_use(); }
  [[nodiscard]] size_t level_count() const noexcept { return bids_.size() + asks_.size(); }
  [[nodiscard]] size_t level_count(Side s) const noexcept { return side_of(s).size(); }
  [[nodiscard]] uint64_t event_count() const noexcept { return event_count_; }
  [[nodiscard]] uint64_t next_seq() const noexcept { return next_seq_; }
  [[nodiscard]] const BookConfig& config() const noexcept { return cfg_; }
  [[nodiscard]] size_t order_high_water_mark() const noexcept { return orders_.high_water_mark(); }

 private:
  static BookConfig normalize(BookConfig c) {
    if (c.max_orders == 0 || c.max_levels == 0 || c.side_capacity == 0) {
      throw std::invalid_argument("BookConfig capacities must be > 0");
    }
    c.map_capacity = std::max(c.map_capacity, 2 * c.max_orders);
    return c;
  }
  static Qty sat(uint64_t v) noexcept {
    return v > UINT32_MAX ? UINT32_MAX : static_cast<Qty>(v);
  }
  FlatLevelSide& side_of(Side s) noexcept { return s == Side::Bid ? bids_ : asks_; }
  const FlatLevelSide& side_of(Side s) const noexcept { return s == Side::Bid ? bids_ : asks_; }

  bool add_impl(OrderId id, Side side, Price price, Qty qty, TimestampNs ts, bool strat,
                FlatLevelSide& s) noexcept {
    if (orders_.full()) {
      return false;
    }
    const size_t idx = s.lower_index(price);
    PriceLevel* lvl = s.level_at(idx, price);
    if (lvl == nullptr) {
      if (levels_.full() || s.full()) {
        return false;
      }
      lvl = levels_.allocate();
      lvl->price = price;
      lvl->side = side;
      s.insert_at(idx, lvl);
    }
    OrderNode* n = orders_.allocate();
    n->level = lvl;
    n->order_id = id;
    n->price = price;
    n->ts_event = ts;
    n->seq = next_seq_++;
    n->qty = qty;
    n->initial_qty = qty;
    n->side = side;
    n->is_strategy = strat;
    n->next = nullptr;
    n->prev = lvl->tail;
    if (lvl->tail != nullptr) {
      lvl->tail->next = n;
    } else {
      lvl->head = n;
    }
    lvl->tail = n;
    lvl->total_qty += qty;
    ++lvl->order_count;
    (void)map_.insert(id, n);  // capacity guaranteed by normalize()
    ++event_count_;
    return true;
  }

  /// Reduce by up to q; removes the node at zero. Returns qty actually removed.
  Qty reduce(OrderNode* n, Qty q) noexcept {
    if (q >= n->qty) {
      const Qty done = n->qty;
      remove_node(n);
      return done;
    }
    n->qty -= q;
    n->level->total_qty -= q;
    return q;
  }

  void remove_node(OrderNode* n) noexcept {
    PriceLevel* lvl = n->level;
    if (n->prev != nullptr) {
      n->prev->next = n->next;
    } else {
      lvl->head = n->next;
    }
    if (n->next != nullptr) {
      n->next->prev = n->prev;
    } else {
      lvl->tail = n->prev;
    }
    lvl->total_qty -= n->qty;
    --lvl->order_count;
    (void)map_.erase(n->order_id);
    if (lvl->order_count == 0) {
      side_of(lvl->side).erase(lvl->price);
      levels_.deallocate(lvl);
    }
    orders_.deallocate(n);
  }

  BookConfig cfg_;
  SlabAllocator<OrderNode> orders_;
  SlabAllocator<PriceLevel> levels_;
  FlatOrderMap map_;
  FlatLevelSide bids_;
  FlatLevelSide asks_;
  uint64_t event_count_{0};
  uint64_t next_seq_{1};
};

}  // namespace lob

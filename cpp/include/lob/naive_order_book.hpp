#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "lob/types.hpp"

namespace lob {

/// Reference (allocation-heavy) order book with identical semantics to OrderBook.
/// Used as the differential-fuzz oracle and as the "naive" benchmark baseline.
class NaiveOrderBook {
  struct NaiveOrder {
    OrderId id;
    Qty qty;
    bool is_strategy;
  };
  using Queue = std::list<NaiveOrder>;
  struct Locator {
    Side side;
    Price price;
    Queue::iterator it;
  };

 public:
  bool add_order(OrderId id, Side side, Price price, Qty qty, TimestampNs /*ts*/ = 0,
                 bool is_strategy = false) {
    if (qty == 0 || price <= 0 || index_.count(id) != 0) {
      return false;
    }
    insert(id, side, price, qty, is_strategy);
    return true;
  }

  bool cancel_order(OrderId id, Qty cancel_qty) {
    auto f = index_.find(id);
    if (f == index_.end() || cancel_qty == 0) {
      return false;
    }
    reduce(f, cancel_qty);
    return true;
  }

  bool delete_order(OrderId id) {
    auto f = index_.find(id);
    if (f == index_.end()) {
      return false;
    }
    remove(f);
    return true;
  }

  ExecResult execute_order(OrderId id, Qty exec_qty) {
    auto f = index_.find(id);
    if (f == index_.end() || exec_qty == 0) {
      return {};
    }
    const Price px = f->second.price;
    return {true, reduce(f, exec_qty), px};
  }

  ExecResult execute_with_price(OrderId id, Qty exec_qty, Price trade_price) {
    auto f = index_.find(id);
    if (f == index_.end() || exec_qty == 0) {
      return {};
    }
    return {true, reduce(f, exec_qty), trade_price};
  }

  bool replace_order(OrderId old_id, OrderId new_id, Qty new_qty, Price new_price,
                     TimestampNs /*ts*/ = 0) {
    auto f = index_.find(old_id);
    if (f == index_.end() || new_qty == 0 || new_price <= 0) {
      return false;
    }
    if (new_id != old_id && index_.count(new_id) != 0) {
      return false;
    }
    const Side side = f->second.side;
    const bool strat = f->second.it->is_strategy;
    remove(f);
    insert(new_id, side, new_price, new_qty, strat);
    return true;
  }

  void clear() {
    bids_.clear();
    asks_.clear();
    index_.clear();
  }

  bool apply(const L3Event& e) {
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

  [[nodiscard]] Price best_bid() const { return bids_.empty() ? kNoPrice : bids_.begin()->first; }
  [[nodiscard]] Price best_ask() const { return asks_.empty() ? kNoPrice : asks_.begin()->first; }
  [[nodiscard]] Qty best_bid_qty() const {
    return bids_.empty() ? 0 : sum(bids_.begin()->second);
  }
  [[nodiscard]] Qty best_ask_qty() const {
    return asks_.empty() ? 0 : sum(asks_.begin()->second);
  }

  [[nodiscard]] std::vector<LevelSnapshot> l2_levels(Side side, size_t depth) const {
    std::vector<LevelSnapshot> out;
    if (side == Side::Bid) {
      collect(bids_, depth, out);
    } else {
      collect(asks_, depth, out);
    }
    return out;
  }

  [[nodiscard]] uint64_t queue_ahead(OrderId id) const {
    auto f = index_.find(id);
    if (f == index_.end()) {
      return 0;
    }
    const auto& q = f->second.side == Side::Bid ? bids_.at(f->second.price)
                                                : asks_.at(f->second.price);
    uint64_t s = 0;
    for (auto it = q.begin(); it != f->second.it; ++it) {
      s += it->qty;
    }
    return s;
  }

  [[nodiscard]] size_t order_count() const { return index_.size(); }
  [[nodiscard]] size_t level_count() const { return bids_.size() + asks_.size(); }

 private:
  using BidMap = std::map<Price, Queue, std::greater<Price>>;
  using AskMap = std::map<Price, Queue, std::less<Price>>;
  using Index = std::unordered_map<OrderId, Locator>;

  static Qty sat(uint64_t v) { return v > UINT32_MAX ? UINT32_MAX : static_cast<Qty>(v); }
  static Qty sum(const Queue& q) {
    uint64_t s = 0;
    for (const auto& o : q) {
      s += o.qty;
    }
    return sat(s);
  }
  template <typename M>
  static void collect(const M& m, size_t depth, std::vector<LevelSnapshot>& out) {
    for (const auto& [px, q] : m) {
      if (out.size() >= depth) {
        break;
      }
      out.push_back({px, sum(q), static_cast<uint32_t>(q.size())});
    }
  }

  void insert(OrderId id, Side side, Price price, Qty qty, bool strat) {
    Queue& q = side == Side::Bid ? bids_[price] : asks_[price];
    q.push_back({id, qty, strat});
    index_[id] = {side, price, std::prev(q.end())};
  }

  Qty reduce(Index::iterator f, Qty q) {
    auto& o = *f->second.it;
    if (q >= o.qty) {
      const Qty done = o.qty;
      remove(f);
      return done;
    }
    o.qty -= q;
    return q;
  }

  void remove(Index::iterator f) {
    const Locator loc = f->second;
    if (loc.side == Side::Bid) {
      erase_from(bids_, loc);
    } else {
      erase_from(asks_, loc);
    }
    index_.erase(f);
  }
  template <typename M>
  static void erase_from(M& m, const Locator& loc) {
    auto lv = m.find(loc.price);
    lv->second.erase(loc.it);
    if (lv->second.empty()) {
      m.erase(lv);
    }
  }

  BidMap bids_;
  AskMap asks_;
  Index index_;
};

}  // namespace lob

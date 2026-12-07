#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/databento_mbo_parser.hpp"
#include "lob/itch50_parser.hpp"
#include "lob/types.hpp"

namespace lob {

// ---------------------------------------------------------------------------------------------
// Writers: spec-valid binary ITCH 5.0 / Databento MBO streams from normalized L3Events
// ---------------------------------------------------------------------------------------------

/// Appends 2-byte-BE length-prefixed ITCH 5.0 frames into an in-memory buffer.
class Itch50Writer {
 public:
  std::vector<uint8_t> buf;

  uint8_t* frame(char type, uint16_t locate, uint64_t ts) {
    const uint16_t len = itch::msg_len(static_cast<uint8_t>(type));
    const size_t base = buf.size();
    buf.resize(base + 2 + len, 0);
    uint8_t* p = buf.data() + base;
    itch::put16(p, len);
    p += 2;
    p[0] = static_cast<uint8_t>(type);
    itch::put16(p + 1, locate);
    itch::put16(p + 3, 0);  // tracking number
    itch::put48(p + 5, ts & 0xFFFFFFFFFFFFULL);
    return p;
  }
  static void put_symbol(uint8_t* p, const std::string& sym) {
    for (size_t i = 0; i < 8; ++i) p[i] = i < sym.size() ? uint8_t(sym[i]) : uint8_t(' ');
  }

  void system_event(uint64_t ts, char code) { frame('S', 0, ts)[11] = uint8_t(code); }
  void stock_directory(uint16_t locate, uint64_t ts, const std::string& sym) {
    uint8_t* p = frame('R', locate, ts);
    put_symbol(p + 11, sym);
    p[19] = 'Q';              // market category
    p[20] = 'N';              // financial status
    itch::put32(p + 21, 100); // round lot size
    p[25] = 'N';              // round lots only
    p[26] = 'C';              // issue classification
    p[27] = 'Z'; p[28] = ' '; // issue sub-type
    p[29] = 'P';              // authenticity
    p[30] = 'N'; p[31] = 'N'; p[32] = '1'; p[33] = 'N';
    itch::put32(p + 34, 0);
    p[38] = 'N';
  }
  void add(uint64_t ts, uint16_t locate, OrderId ref, Side side, Qty shares,
           const std::string& sym, Price price, bool with_mpid = false) {
    uint8_t* p = frame(with_mpid ? 'F' : 'A', locate, ts);
    itch::put64(p + 11, ref);
    p[19] = side == Side::Bid ? 'B' : 'S';
    itch::put32(p + 20, shares);
    put_symbol(p + 24, sym);
    itch::put32(p + 32, static_cast<uint32_t>(price));
    if (with_mpid) std::memcpy(p + 36, "SYNT", 4);
  }
  void executed(uint64_t ts, uint16_t locate, OrderId ref, Qty shares) {
    uint8_t* p = frame('E', locate, ts);
    itch::put64(p + 11, ref);
    itch::put32(p + 19, shares);
    itch::put64(p + 23, ++match_);
  }
  void executed_price(uint64_t ts, uint16_t locate, OrderId ref, Qty shares, Price price) {
    uint8_t* p = frame('C', locate, ts);
    itch::put64(p + 11, ref);
    itch::put32(p + 19, shares);
    itch::put64(p + 23, ++match_);
    p[31] = 'Y';
    itch::put32(p + 32, static_cast<uint32_t>(price));
  }
  void cancel(uint64_t ts, uint16_t locate, OrderId ref, Qty shares) {
    uint8_t* p = frame('X', locate, ts);
    itch::put64(p + 11, ref);
    itch::put32(p + 19, shares);
  }
  void del(uint64_t ts, uint16_t locate, OrderId ref) {
    itch::put64(frame('D', locate, ts) + 11, ref);
  }
  void replace(uint64_t ts, uint16_t locate, OrderId old_ref, OrderId new_ref, Qty shares,
               Price price) {
    uint8_t* p = frame('U', locate, ts);
    itch::put64(p + 11, old_ref);
    itch::put64(p + 19, new_ref);
    itch::put32(p + 27, shares);
    itch::put32(p + 31, static_cast<uint32_t>(price));
  }
  void trade(uint64_t ts, uint16_t locate, OrderId ref, Side side, Qty shares,
             const std::string& sym, Price price) {
    uint8_t* p = frame('P', locate, ts);
    itch::put64(p + 11, ref);
    p[19] = side == Side::Bid ? 'B' : 'S';
    itch::put32(p + 20, shares);
    put_symbol(p + 24, sym);
    itch::put32(p + 32, static_cast<uint32_t>(price));
    itch::put64(p + 36, ++match_);
  }

  /// Encode a full session: S(O), R, S(Q), events, S(M), S(C). Clear events are skipped.
  void write_session(const std::vector<L3Event>& events, uint16_t locate,
                     const std::string& sym, int mpid_every = 16) {
    const uint64_t t0 = events.empty() ? 0 : events.front().ts_event;
    const uint64_t t1 = events.empty() ? 0 : events.back().ts_event;
    system_event(t0 > 3 ? t0 - 3 : 0, 'O');
    stock_directory(locate, t0 > 2 ? t0 - 2 : 0, sym);
    system_event(t0 > 1 ? t0 - 1 : 0, 'Q');
    for (const L3Event& e : events) {
      switch (e.type) {
        case EventType::Add:
          add(e.ts_event, locate, e.order_id, e.side, e.qty, sym, e.price,
              mpid_every > 0 && e.order_id % uint64_t(mpid_every) == 0);
          break;
        case EventType::Execute: executed(e.ts_event, locate, e.order_id, e.qty); break;
        case EventType::ExecuteWithPrice:
          executed_price(e.ts_event, locate, e.order_id, e.qty, e.price);
          break;
        case EventType::Cancel: cancel(e.ts_event, locate, e.order_id, e.qty); break;
        case EventType::Delete: del(e.ts_event, locate, e.order_id); break;
        case EventType::Replace:
          replace(e.ts_event, locate, e.order_id, e.new_order_id, e.qty, e.price);
          break;
        case EventType::Trade: trade(e.ts_event, locate, e.order_id, e.side, e.qty, sym, e.price); break;
        case EventType::Clear: break;
      }
    }
    system_event(t1 + 1, 'M');
    system_event(t1 + 2, 'C');
  }

 private:
  uint64_t match_{0};
};

/// Encodes L3Events as Databento MBO records. Tracks resting orders so that Delete/Replace
/// (which carry no size/side in ITCH terms) can be expressed as sized MBO cancels.
/// Replace => 'C' (old order, remaining size) + 'A' (new order), as Databento does for ITCH 'U'.
class MboWriter {
 public:
  std::vector<uint8_t> buf;
  uint32_t instrument_id{1};
  uint16_t publisher_id{2};

  void push(const L3Event& e) {
    switch (e.type) {
      case EventType::Add:
        live_[e.order_id] = {e.side, e.price, e.qty};
        rec(e, 'A', e.order_id, e.side, e.price, e.qty);
        break;
      case EventType::Execute:
      case EventType::ExecuteWithPrice: {
        auto it = live_.find(e.order_id);
        if (it == live_.end()) return;
        const Qty q = std::min(e.qty, it->second.qty);
        const Price px = e.type == EventType::ExecuteWithPrice ? e.price : it->second.price;
        rec(e, 'F', e.order_id, it->second.side, px, q);
        shrink(it, q);
        break;
      }
      case EventType::Cancel: {
        auto it = live_.find(e.order_id);
        if (it == live_.end()) return;
        const Qty q = std::min(e.qty, it->second.qty);
        rec(e, 'C', e.order_id, it->second.side, it->second.price, q);
        shrink(it, q);
        break;
      }
      case EventType::Delete: {
        auto it = live_.find(e.order_id);
        if (it == live_.end()) return;
        rec(e, 'C', e.order_id, it->second.side, it->second.price, it->second.qty);
        live_.erase(it);
        break;
      }
      case EventType::Replace: {
        auto it = live_.find(e.order_id);
        if (it == live_.end()) return;
        const Live old = it->second;
        rec(e, 'C', e.order_id, old.side, old.price, old.qty);
        live_.erase(it);
        live_[e.new_order_id] = {old.side, e.price, e.qty};
        rec(e, 'A', e.new_order_id, old.side, e.price, e.qty);
        break;
      }
      case EventType::Trade: rec(e, 'T', e.order_id, e.side, e.price, e.qty); break;
      case EventType::Clear:
        live_.clear();
        rec(e, 'R', 0, Side::Bid, 0, 0, 'N');
        break;
    }
  }
  void write_all(const std::vector<L3Event>& events) {
    for (const auto& e : events) push(e);
  }

 private:
  struct Live {
    Side side;
    Price price;
    Qty qty;
  };
  void shrink(std::unordered_map<OrderId, Live>::iterator it, Qty q) {
    if (q >= it->second.qty) live_.erase(it); else it->second.qty -= q;
  }
  void rec(const L3Event& e, char action, OrderId oid, Side side, Price px, Qty size,
           char side_override = 0) {
    MboMsg m{};
    m.length = sizeof(MboMsg) / 4;
    m.rtype = kMboRType;
    m.publisher_id = publisher_id;
    m.instrument_id = instrument_id;
    m.ts_event = e.ts_event;
    m.order_id = oid;
    m.price = px == 0 ? kMboUndefPrice : MboParser::from_ticks(px);
    m.size = size;
    m.flags = 0x80;  // F_LAST
    m.action = action;
    m.side = side_override ? side_override : (side == Side::Bid ? 'B' : 'A');
    m.ts_recv = e.ts_recv ? e.ts_recv : e.ts_event;
    m.ts_in_delta = static_cast<int32_t>(m.ts_recv - m.ts_event);
    m.sequence = ++seq_;
    const auto* b = reinterpret_cast<const uint8_t*>(&m);
    buf.insert(buf.end(), b, b + sizeof(m));
  }
  std::unordered_map<OrderId, Live> live_;
  uint32_t seq_{0};
};

inline void write_file(const std::string& path, const std::vector<uint8_t>& bytes) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) throw std::runtime_error("cannot write " + path);
  const size_t n = bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), f);
  std::fclose(f);
  if (n != bytes.size()) throw std::runtime_error("short write " + path);
}

// ---------------------------------------------------------------------------------------------
// Synthetic event generator
// ---------------------------------------------------------------------------------------------

struct GeneratorConfig {
  uint64_t seed = 42;
  size_t num_events = 100000;
  uint16_t locate = 1;
  std::string symbol = "SYNTH";
  Price start_price = 1000000;  // $100.0000
  Price tick = 100;             // $0.01
  // Hawkes self-exciting arrivals: lambda(t) = mu + sum alpha*exp(-beta (t - ti)), events/sec.
  double mu = 40000.0;
  double alpha = 12000.0;
  double beta = 20000.0;  // branching ratio alpha/beta = 0.6
  // Latent fair value jumps; each jump triggers an informed sweep of now-stale quotes.
  double jump_prob = 0.003;      // per event
  int jump_min_ticks = 3;
  int jump_max_ticks = 12;
  int sweep_max_events = 10;
  double stub_prob = 0.003;      // fraction of adds placed far from touch (stub quotes)
  double wire_latency_mean_ns = 15000.0;  // ts_recv - ts_event = 5us + Exp(mean)
  TimestampNs start_ts = 34'200'000'000'000ULL;  // 09:30:00 ET in ns since midnight
};

class FeedGenerator {
 public:
  explicit FeedGenerator(GeneratorConfig cfg = {})
      : cfg_(std::move(cfg)), rng_(cfg_.seed * 0x9E3779B97F4A7C15ULL + 1), fair_(double(cfg_.start_price)) {}

  std::vector<L3Event> generate() {
    std::vector<L3Event> out;
    out.reserve(cfg_.num_events);
    ts_ = cfg_.start_ts;
    // seed the book with a ladder
    const Price base = round_tick(Price(fair_));
    for (int i = 1; i <= 5 && out.size() < cfg_.num_events; ++i) {
      emit_add(out, Side::Bid, base - i * cfg_.tick);
      if (out.size() < cfg_.num_events) emit_add(out, Side::Ask, base + i * cfg_.tick);
    }
    double excess = 0;
    int sweep_left = 0;
    Side sweep_hits = Side::Ask;  // side of resting orders being swept
    while (out.size() < cfg_.num_events) {
      const double lam = cfg_.mu + excess;
      const double dt = -std::log(1.0 - u01()) / lam;
      excess *= std::exp(-cfg_.beta * dt);
      excess += cfg_.alpha;
      ts_ += std::max<uint64_t>(1, uint64_t(dt * 1e9));

      if (sweep_left == 0 && u01() < cfg_.jump_prob) {
        const int ticks = cfg_.jump_min_ticks + int(u01() * (cfg_.jump_max_ticks - cfg_.jump_min_ticks + 1));
        const bool up = u01() < 0.5;
        fair_ += (up ? 1 : -1) * double(ticks) * double(cfg_.tick);
        fair_ = std::max(fair_, double(cfg_.tick) * 20);
        sweep_left = 1 + int(u01() * cfg_.sweep_max_events);
        sweep_hits = up ? Side::Ask : Side::Bid;  // informed buyer lifts stale asks
      }
      if (sweep_left > 0) {
        --sweep_left;
        if (emit_sweep(out, sweep_hits)) continue;
        sweep_left = 0;
      }
      emit_random(out);
    }
    return out;
  }

  [[nodiscard]] const GeneratorConfig& config() const noexcept { return cfg_; }

 private:
  struct Live {
    OrderId id;
    Side side;
    Price price;
    Qty qty;
  };

  uint64_t next_u64() {  // xorshift64*
    rng_ ^= rng_ >> 12; rng_ ^= rng_ << 25; rng_ ^= rng_ >> 27;
    return rng_ * 0x2545F4914F6CDD1DULL;
  }
  double u01() { return double(next_u64() >> 11) * (1.0 / 9007199254740992.0); }
  uint64_t below(uint64_t n) { return n ? next_u64() % n : 0; }
  Price round_tick(Price p) const { return std::max<Price>(cfg_.tick, (p / cfg_.tick) * cfg_.tick); }

  std::map<Price, std::vector<OrderId>>& lv(Side s) { return s == Side::Bid ? bid_lv_ : ask_lv_; }

  void fill_times(L3Event& e) {
    e.ts_event = ts_;
    e.ts_recv = ts_ + 5000 + uint64_t(-std::log(1.0 - u01()) * cfg_.wire_latency_mean_ns);
    e.stock_locate = cfg_.locate;
  }

  void track_add(const Live& o) {
    pos_[o.id] = live_.size();
    live_.push_back(o);
    lv(o.side)[o.price].push_back(o.id);
  }
  void track_remove(OrderId id) {
    const size_t i = pos_.at(id);
    const Live o = live_[i];
    auto& m = lv(o.side);
    auto& v = m[o.price];
    v.erase(std::find(v.begin(), v.end(), id));
    if (v.empty()) m.erase(o.price);
    if (i + 1 != live_.size()) {
      live_[i] = live_.back();
      pos_[live_[i].id] = i;
    }
    live_.pop_back();
    pos_.erase(id);
  }

  Qty random_qty() {
    const Qty lots = 1 + Qty(-std::log(1.0 - u01()) * 2.0);
    return std::min<Qty>(lots, 50) * 100;
  }

  void emit_add(std::vector<L3Event>& out, Side side, Price price) {
    L3Event e;
    fill_times(e);
    e.type = EventType::Add;
    e.order_id = next_id_++;
    e.side = side;
    e.price = price;
    e.qty = random_qty();
    track_add({e.order_id, side, price, e.qty});
    out.push_back(e);
  }

  void emit_random_add(std::vector<L3Event>& out) {
    const Side side = u01() < 0.5 ? Side::Bid : Side::Ask;
    const Price base = round_tick(Price(fair_));
    Price off_ticks;
    if (u01() < cfg_.stub_prob) {
      off_ticks = 200 + Price(below(3000));
    } else {
      off_ticks = 1 + Price(-std::log(1.0 - u01()) * 3.0);
    }
    Price px = side == Side::Bid ? base - off_ticks * cfg_.tick : base + off_ticks * cfg_.tick;
    px = std::max(px, cfg_.tick);
    // never cross the touch
    if (side == Side::Bid && !ask_lv_.empty()) px = std::min(px, ask_lv_.begin()->first - cfg_.tick);
    if (side == Side::Ask && !bid_lv_.empty()) px = std::max(px, bid_lv_.rbegin()->first + cfg_.tick);
    if (px <= 0) return;
    emit_add(out, side, px);
  }

  /// Informed taker lifts/hits stale quotes beyond fair value. Returns false if none are stale.
  bool emit_sweep(std::vector<L3Event>& out, Side hit_side) {
    auto& m = lv(hit_side);
    if (m.empty()) return false;
    const Price fair = Price(fair_);
    const bool stale = hit_side == Side::Ask ? m.begin()->first < fair : m.rbegin()->first > fair;
    if (!stale) return false;
    const Price px = hit_side == Side::Ask ? m.begin()->first : m.rbegin()->first;
    const OrderId id = m[px].front();  // FIFO head
    emit_exec(out, id, u01() < 0.7 ? 0 : 1, u01() < 0.15);
    return true;
  }

  void emit_exec(std::vector<L3Event>& out, OrderId id, int partial_mode, bool with_price) {
    Live& o = live_[pos_.at(id)];
    L3Event e;
    fill_times(e);
    e.type = with_price ? EventType::ExecuteWithPrice : EventType::Execute;
    e.order_id = id;
    e.side = o.side;
    e.price = o.price;
    Qty q = o.qty;
    if (partial_mode == 1 && o.qty > 1) q = 1 + Qty(below(o.qty - 1));
    e.qty = q;
    out.push_back(e);
    if (q >= o.qty) track_remove(id); else o.qty -= q;
  }

  void emit_random(std::vector<L3Event>& out) {
    if (live_.size() < 4) { emit_random_add(out); return; }
    const double r = u01();
    if (r < 0.42) { emit_random_add(out); return; }
    const Live pick = live_[below(live_.size())];
    L3Event e;
    fill_times(e);
    e.order_id = pick.id;
    e.side = pick.side;
    e.price = pick.price;
    if (r < 0.62) {  // delete
      e.type = EventType::Delete;
      e.qty = pick.qty;
      out.push_back(e);
      track_remove(pick.id);
    } else if (r < 0.70) {  // partial cancel
      if (pick.qty < 2) { emit_random_add(out); return; }
      e.type = EventType::Cancel;
      e.qty = 1 + Qty(below(pick.qty - 1));
      out.push_back(e);
      live_[pos_.at(pick.id)].qty -= e.qty;
    } else if (r < 0.82) {  // execution at the touch (FIFO head of best level)
      const Side s = u01() < 0.5 ? Side::Bid : Side::Ask;
      auto& m = lv(s);
      if (m.empty()) { emit_random_add(out); return; }
      const Price px = s == Side::Bid ? m.rbegin()->first : m.begin()->first;
      emit_exec(out, m[px].front(), u01() < 0.5 ? 0 : 1, u01() < 0.1);
    } else if (r < 0.96) {  // replace: new id, new price near old, loses priority
      e.type = EventType::Replace;
      e.new_order_id = next_id_++;
      Price np = pick.price + Price(int(below(5)) - 2) * cfg_.tick;
      np = std::max(np, cfg_.tick);
      if (pick.side == Side::Bid && !ask_lv_.empty()) np = std::min(np, ask_lv_.begin()->first - cfg_.tick);
      if (pick.side == Side::Ask && !bid_lv_.empty()) np = std::max(np, bid_lv_.rbegin()->first + cfg_.tick);
      if (np <= 0) { emit_random_add(out); return; }
      e.price = np;
      e.qty = random_qty();
      out.push_back(e);
      track_remove(pick.id);
      track_add({e.new_order_id, pick.side, np, e.qty});
    } else {  // non-displayed trade print
      e.type = EventType::Trade;
      e.order_id = 0;
      e.price = round_tick(Price(fair_));
      e.qty = random_qty();
      out.push_back(e);
    }
  }

  GeneratorConfig cfg_;
  uint64_t rng_;
  double fair_;
  uint64_t ts_{0};
  OrderId next_id_{1};
  std::vector<Live> live_;
  std::unordered_map<OrderId, size_t> pos_;
  std::map<Price, std::vector<OrderId>> bid_lv_, ask_lv_;
};

/// Convenience: generate events and encode to ITCH / MBO byte streams.
inline std::vector<uint8_t> encode_itch(const std::vector<L3Event>& ev, const GeneratorConfig& c = {}) {
  Itch50Writer w;
  w.write_session(ev, c.locate, c.symbol);
  return std::move(w.buf);
}
inline std::vector<uint8_t> encode_mbo(const std::vector<L3Event>& ev) {
  MboWriter w;
  w.write_all(ev);
  return std::move(w.buf);
}

}  // namespace lob

// nanobind bindings for lob_core + QueueSimBook: exact-L3-FIFO virtual-quote simulator.
//
// QueueSimBook wraps lob::OrderBook. Strategy quotes are VIRTUAL (never inserted into the book),
// so the book stays a pure replay of the market. Each live quote carries
//   (side, px, rem, quote_seq = book.next_seq() at arrival, ahead = visible qty at the level
//    when the quote arrived).
// Before each market event is applied, the resting node it touches is looked up
// (find_order) and compared against quote_seq:
//   node.seq <  quote_seq  -> order is AHEAD of us: cancels/deletes/replaces/executes shrink `ahead`
//   node.seq >  quote_seq  -> order is BEHIND us: cancels never change `ahead`; an execution of it
//                             while ahead == 0 fills us (FIFO says we traded first).
// Executions through our price and book crosses fill us in full (pick-off).
// Quote actions take effect at (now + delay); a cancel in flight leaves the old quote live and fillable.
#include <nanobind/nanobind.h>
#include <nanobind/ndarray.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "lob/databento_mbo_parser.hpp"
#include "lob/feed_generator.hpp"
#include "lob/itch50_parser.hpp"
#include "lob/order_book.hpp"
#include "lob/types.hpp"

namespace nb = nanobind;
using namespace nb::literals;
using namespace lob;

namespace {

constexpr TimestampNs kInf = std::numeric_limits<TimestampNs>::max();
constexpr int kOfiDepth = 5;

struct Fill {
  TimestampNs ts{0};          // exchange time of the fill
  TimestampNs arrive_ts{0};   // when the quote reached the book
  uint64_t quote_id{0};
  uint64_t ahead0{0};         // qty ahead when the quote arrived
  double mid_pre{0.0};        // mid (ticks) just before the fill-causing event
  Price px{0};
  Qty qty{0};
  Side side{Side::Bid};
  bool cancel_in_flight{false};
  bool through{false};        // filled by price moving through us (pick-off) rather than queue
};

struct QuoteState {
  bool live{false};
  bool cancel_pending{false};
  bool place_pending{false};
  Price px{0};
  Qty rem{0};
  uint64_t ahead{0};
  uint64_t quote_id{0};
  TimestampNs arrive_ts{0};
  Price pending_px{0};
  bool busy() const { return cancel_pending || place_pending; }
};

struct Obs {
  TimestampNs t_obs{0};  // strategy clock: ts_recv of last processed event
  Price best_bid{0}, best_ask{0};
  Qty bid_qty{0}, ask_qty{0};
  double mid{0.0};       // ticks
  double ofi{0.0};       // depth-weighted, time-decayed OFI (shares)
  size_t pos{0};
};

struct Quote {
  bool live{false};
  uint64_t id{0};
  Price px{0};
  Qty rem{0};
  uint64_t qseq{0};
  uint64_t ahead{0};
  uint64_t ahead0{0};
  TimestampNs arrive_ts{0};
  TimestampNs cancel_at{kInf};
};
struct Pending {
  bool active{false};
  Price px{0};
  Qty qty{0};
  TimestampNs at{0};
  uint64_t id{0};
};
struct SideSlot {
  Quote q;
  Pending pl;
};

class QueueSimBook {
 public:
  explicit QueueSimBook(const BookConfig& cfg) : book_(cfg) {}
  QueueSimBook(const QueueSimBook&) = delete;
  QueueSimBook& operator=(const QueueSimBook&) = delete;

  OrderBook& book() { return book_; }

  void set_ofi_params(double tau_ns, double depth_decay) {
    ofi_tau_ns_ = std::max(1.0, tau_ns);
    for (int k = 0; k < kOfiDepth; ++k) ofi_w_[k] = std::exp(-depth_decay * k);
  }
  void load_events(std::vector<L3Event> ev) {
    events_ = std::move(ev);
    pos_ = 0;
  }
  void load_generated(const GeneratorConfig& g) { load_events(FeedGenerator(g).generate()); }
  size_t num_events() const { return events_.size(); }
  size_t position() const { return pos_; }
  bool done() const { return pos_ >= events_.size(); }

  size_t advance(size_t n) {
    size_t k = 0;
    while (k < n && pos_ < events_.size()) {
      process(events_[pos_++]);
      ++k;
    }
    return k;
  }

  // ---- strategy actions (times in ns on the exchange clock) ----
  bool place(Side s, Price px, Qty qty, TimestampNs now, TimestampNs delay) {
    SideSlot& st = slot(s);
    if (st.pl.active || qty == 0 || px <= 0) return false;
    TimestampNs at = now + delay;
    if (st.q.live) {
      if (st.q.cancel_at == kInf) return false;  // must cancel first
      at = std::max(at, st.q.cancel_at);
    }
    st.pl = {true, px, qty, at, ++next_qid_};
    ++n_placed_;
    return true;
  }
  bool cancel(Side s, TimestampNs now, TimestampNs delay) {
    SideSlot& st = slot(s);
    if (!st.q.live || st.q.cancel_at != kInf) return false;
    st.q.cancel_at = now + delay;
    ++n_cancel_sent_;
    return true;
  }
  bool requote(Side s, Price px, Qty qty, TimestampNs now, TimestampNs delay) {
    SideSlot& st = slot(s);
    if (st.pl.active) return false;
    if (st.q.live && !cancel(s, now, delay)) return false;
    return place(s, px, qty, now, delay);
  }

  QuoteState quote_state(Side s) const {
    const SideSlot& st = slot(s);
    QuoteState o;
    o.live = st.q.live;
    o.cancel_pending = st.q.live && st.q.cancel_at != kInf;
    o.place_pending = st.pl.active;
    o.px = st.q.px;
    o.rem = st.q.rem;
    o.ahead = st.q.ahead;
    o.quote_id = st.q.id;
    o.arrive_ts = st.q.arrive_ts;
    o.pending_px = st.pl.px;
    return o;
  }
  uint64_t queue_ahead(Side s) const { return slot(s).q.live ? slot(s).q.ahead : 0; }

  Obs observe() const {
    Obs o;
    o.t_obs = t_obs_;
    o.best_bid = book_.best_bid();
    o.best_ask = book_.best_ask();
    o.bid_qty = book_.best_bid_qty();
    o.ask_qty = book_.best_ask_qty();
    o.mid = book_.has_two_sided() ? book_.mid_price_ticks() : last_mid_;
    o.ofi = ofi_acc_ * std::exp(-double(t_obs_ - ofi_ts_) / ofi_tau_ns_);
    o.pos = pos_;
    return o;
  }

  std::vector<Fill> drain_fills() {
    std::vector<Fill> out;
    out.swap(fills_);
    return out;
  }

  // series: ts_event and mid (ticks) after each event while two-sided
  std::vector<uint64_t> series_ts_;
  std::vector<double> series_mid_;

  uint64_t n_placed() const { return n_placed_; }
  uint64_t n_cancel_sent() const { return n_cancel_sent_; }
  uint64_t n_arrived() const { return n_arrived_; }
  uint64_t n_rejected_cross() const { return n_rejected_; }
  uint64_t n_fills() const { return n_fills_; }

  /// Single-event entry point (also used by tests).
  void process(const L3Event& ev) {
    apply_due(ev.ts_event);
    const double mid_pre = book_.has_two_sided() ? book_.mid_price_ticks() : last_mid_;
    LevelSnapshot pre_b[kOfiDepth], pre_a[kOfiDepth];
    const size_t nbp = book_.l2_levels_into(Side::Bid, pre_b, kOfiDepth);
    const size_t nap = book_.l2_levels_into(Side::Ask, pre_a, kOfiDepth);

    pre_event_queue_update(ev, mid_pre);
    book_.apply(ev);
    post_event_cross_check(ev, mid_pre);

    LevelSnapshot post_b[kOfiDepth], post_a[kOfiDepth];
    const size_t nbq = book_.l2_levels_into(Side::Bid, post_b, kOfiDepth);
    const size_t naq = book_.l2_levels_into(Side::Ask, post_a, kOfiDepth);
    const double e = ofi_event(pre_b, nbp, pre_a, nap, post_b, nbq, post_a, naq);
    const TimestampNs t = std::max<TimestampNs>(ev.ts_recv, ev.ts_event);
    if (t > ofi_ts_) ofi_acc_ *= std::exp(-double(t - ofi_ts_) / ofi_tau_ns_);
    ofi_ts_ = std::max(ofi_ts_, t);
    ofi_acc_ += e;
    last_event_ofi_ = e;
    t_obs_ = std::max(t_obs_, t);
    if (book_.has_two_sided()) {
      last_mid_ = book_.mid_price_ticks();
      series_ts_.push_back(ev.ts_event);
      series_mid_.push_back(last_mid_);
    }
    last_ts_ = ev.ts_event;
  }
  double last_event_ofi() const { return last_event_ofi_; }

 private:
  SideSlot& slot(Side s) { return slots_[static_cast<size_t>(s)]; }
  const SideSlot& slot(Side s) const { return slots_[static_cast<size_t>(s)]; }

  static bool worse(Side s, Price trade_px, Price quote_px) {
    return s == Side::Bid ? trade_px < quote_px : trade_px > quote_px;
  }

  uint64_t level_qty(Side s, Price px) const {
    std::array<LevelSnapshot, 256> buf;
    const size_t n = book_.l2_levels_into(s, buf.data(), buf.size());
    for (size_t i = 0; i < n; ++i)
      if (buf[i].price == px) return buf[i].total_qty;
    return 0;
  }

  void apply_due(TimestampNs ts) {
    for (Side s : {Side::Bid, Side::Ask}) {
      SideSlot& st = slot(s);
      for (;;) {
        const bool c = st.q.live && st.q.cancel_at <= ts;
        const bool p = st.pl.active && st.pl.at <= ts;
        if (!c && !p) break;
        if (c && (!p || st.q.cancel_at <= st.pl.at)) {
          st.q.live = false;
          st.q.cancel_at = kInf;
        } else {
          arrive(s, st);
        }
      }
    }
  }

  void arrive(Side s, SideSlot& st) {
    const Pending pl = st.pl;
    st.pl.active = false;
    // post-only: reject if marketable on arrival
    const Price ba = book_.best_ask(), bb = book_.best_bid();
    if ((s == Side::Bid && ba != kNoPrice && pl.px >= ba) ||
        (s == Side::Ask && bb != kNoPrice && pl.px <= bb)) {
      ++n_rejected_;
      return;
    }
    Quote& q = st.q;
    q.live = true;
    q.id = pl.id;
    q.px = pl.px;
    q.rem = pl.qty;
    q.qseq = book_.next_seq();
    q.ahead = level_qty(s, pl.px);
    q.ahead0 = q.ahead;
    q.arrive_ts = pl.at;
    q.cancel_at = kInf;
    ++n_arrived_;
  }

  void do_fill(Side s, SideSlot& st, Qty qty, TimestampNs ts, double mid_pre, bool through) {
    Quote& q = st.q;
    const Qty f = std::min(qty, q.rem);
    if (f == 0) return;
    Fill r;
    r.ts = ts;
    r.arrive_ts = q.arrive_ts;
    r.quote_id = q.id;
    r.ahead0 = q.ahead0;
    r.mid_pre = mid_pre;
    r.px = q.px;
    r.qty = f;
    r.side = s;
    r.cancel_in_flight = q.cancel_at != kInf;
    r.through = through;
    fills_.push_back(r);
    ++n_fills_;
    q.rem -= f;
    if (q.rem == 0) {
      q.live = false;
      q.cancel_at = kInf;
    }
  }

  void pre_event_queue_update(const L3Event& ev, double mid_pre) {
    if (ev.type == EventType::Clear) {
      for (auto& st : slots_) st.q.ahead = 0;
      return;
    }
    if (ev.type != EventType::Execute && ev.type != EventType::ExecuteWithPrice &&
        ev.type != EventType::Cancel && ev.type != EventType::Delete &&
        ev.type != EventType::Replace)
      return;
    const OrderNode* node = book_.find_order(ev.order_id);
    if (node == nullptr) return;
    SideSlot& st = slot(node->side);
    Quote& q = st.q;
    if (!q.live) return;
    const Side s = node->side;
    const bool same_level = node->price == q.px;
    const bool ahead_of_us = node->seq < q.qseq;
    switch (ev.type) {
      case EventType::Cancel:
        if (same_level && ahead_of_us)
          q.ahead -= std::min<uint64_t>(q.ahead, std::min<Qty>(ev.qty, node->qty));
        break;
      case EventType::Delete:
      case EventType::Replace:
        if (same_level && ahead_of_us) q.ahead -= std::min<uint64_t>(q.ahead, node->qty);
        break;
      case EventType::Execute:
      case EventType::ExecuteWithPrice: {
        const Qty done = std::min(ev.qty, node->qty);
        const Price tp = ev.type == EventType::ExecuteWithPrice ? ev.price : node->price;
        if (worse(s, tp, q.px) || worse(s, node->price, q.px)) {
          do_fill(s, st, q.rem, ev.ts_event, mid_pre, true);  // traded through us
        } else if (same_level) {
          if (ahead_of_us) {
            if (done > q.ahead) {
              const Qty excess = static_cast<Qty>(done - q.ahead);
              q.ahead = 0;
              do_fill(s, st, excess, ev.ts_event, mid_pre, false);
            } else {
              q.ahead -= done;
            }
          } else if (q.ahead == 0) {
            do_fill(s, st, done, ev.ts_event, mid_pre, false);  // behind us traded: we were first
          }
        }
        break;
      }
      default:
        break;
    }
  }

  void post_event_cross_check(const L3Event& ev, double mid_pre) {
    for (Side s : {Side::Bid, Side::Ask}) {
      SideSlot& st = slot(s);
      if (!st.q.live) continue;
      const Price opp = s == Side::Bid ? book_.best_ask() : book_.best_bid();
      if (opp == kNoPrice) continue;
      const bool crossed = s == Side::Bid ? opp <= st.q.px : opp >= st.q.px;
      if (crossed) do_fill(s, st, st.q.rem, ev.ts_event, mid_pre, true);
    }
  }

  double ofi_event(const LevelSnapshot* ob, size_t nob, const LevelSnapshot* oa, size_t noa,
                   const LevelSnapshot* nbk, size_t nnb, const LevelSnapshot* na, size_t nna) const {
    constexpr Price kBigAsk = std::numeric_limits<Price>::max();
    double tot = 0.0;
    for (int k = 0; k < kOfiDepth; ++k) {
      const Price pbo = size_t(k) < nob ? ob[k].price : 0;
      const double qbo = size_t(k) < nob ? double(ob[k].total_qty) : 0.0;
      const Price pbn = size_t(k) < nnb ? nbk[k].price : 0;
      const double qbn = size_t(k) < nnb ? double(nbk[k].total_qty) : 0.0;
      const Price pao = size_t(k) < noa ? oa[k].price : kBigAsk;
      const double qao = size_t(k) < noa ? double(oa[k].total_qty) : 0.0;
      const Price pan = size_t(k) < nna ? na[k].price : kBigAsk;
      const double qan = size_t(k) < nna ? double(na[k].total_qty) : 0.0;
      const double eb = (pbn >= pbo ? qbn : 0.0) - (pbn <= pbo ? qbo : 0.0);
      const double ea = (pan <= pao ? qan : 0.0) - (pan >= pao ? qao : 0.0);
      tot += ofi_w_[k] * (eb - ea);
    }
    return tot;
  }

  OrderBook book_;
  std::vector<L3Event> events_;
  size_t pos_{0};
  std::array<SideSlot, 2> slots_{};
  std::vector<Fill> fills_;
  uint64_t next_qid_{0}, n_placed_{0}, n_cancel_sent_{0}, n_arrived_{0}, n_rejected_{0},
      n_fills_{0};
  double ofi_tau_ns_{5e6};
  std::array<double, kOfiDepth> ofi_w_{1.0, std::exp(-0.5), std::exp(-1.0), std::exp(-1.5),
                                       std::exp(-2.0)};
  double ofi_acc_{0.0};
  double last_event_ofi_{0.0};
  TimestampNs ofi_ts_{0}, t_obs_{0}, last_ts_{0};
  double last_mid_{0.0};
};

template <typename T>
nb::ndarray<nb::numpy, T, nb::ndim<1>> to_numpy(const std::vector<T>& v) {
  auto* p = new std::vector<T>(v);
  nb::capsule owner(p, [](void* q) noexcept { delete static_cast<std::vector<T>*>(q); });
  return nb::ndarray<nb::numpy, T, nb::ndim<1>>(p->data(), {p->size()}, owner);
}

std::vector<L3Event> read_itch(const std::string& path) {
  std::vector<L3Event> out;
  Itch50Parser p;
  p.parse_file(path, [&](const L3Event& e) { out.push_back(e); });
  return out;
}
std::vector<L3Event> read_mbo(const std::string& path) {
  std::vector<L3Event> out;
  MboParser p;
  p.parse_file(path, [&](const L3Event& e) { out.push_back(e); });
  return out;
}

}  // namespace

NB_MODULE(_lob_core, m) {
  m.doc() = "l3-orderbook-mm: L3 order book, feed generator/parsers, exact-FIFO queue simulator";
  m.attr("TICK_SCALE") = static_cast<int64_t>(kTickScale);
  m.attr("NO_PRICE") = static_cast<int64_t>(kNoPrice);

  nb::enum_<Side>(m, "Side").value("Bid", Side::Bid).value("Ask", Side::Ask);
  nb::enum_<EventType>(m, "EventType")
      .value("Add", EventType::Add)
      .value("Execute", EventType::Execute)
      .value("ExecuteWithPrice", EventType::ExecuteWithPrice)
      .value("Cancel", EventType::Cancel)
      .value("Delete", EventType::Delete)
      .value("Replace", EventType::Replace)
      .value("Trade", EventType::Trade)
      .value("Clear", EventType::Clear);

  nb::class_<L3Event>(m, "L3Event")
      .def("__init__",
           [](L3Event* e, uint64_t ts_event, uint64_t ts_recv, uint64_t order_id,
              uint64_t new_order_id, int64_t price, uint32_t qty, int stock_locate, Side side,
              EventType type) {
             new (e) L3Event{ts_event, ts_recv ? ts_recv : ts_event, order_id, new_order_id, price,
                             qty, static_cast<uint16_t>(stock_locate), side, type};
           },
           "ts_event"_a = 0, "ts_recv"_a = 0, "order_id"_a = 0, "new_order_id"_a = 0,
           "price"_a = 0, "qty"_a = 0, "stock_locate"_a = 0, "side"_a = Side::Bid,
           "type"_a = EventType::Add)
      .def_rw("ts_event", &L3Event::ts_event)
      .def_rw("ts_recv", &L3Event::ts_recv)
      .def_rw("order_id", &L3Event::order_id)
      .def_rw("new_order_id", &L3Event::new_order_id)
      .def_rw("price", &L3Event::price)
      .def_rw("qty", &L3Event::qty)
      .def_rw("stock_locate", &L3Event::stock_locate)
      .def_rw("side", &L3Event::side)
      .def_rw("type", &L3Event::type)
      .def("__repr__", [](const L3Event& e) {
        return "L3Event(type=" + std::to_string(int(e.type)) + ", id=" +
               std::to_string(e.order_id) + ", px=" + std::to_string(e.price) +
               ", qty=" + std::to_string(e.qty) + ", ts=" + std::to_string(e.ts_event) + ")";
      });

  nb::class_<LevelSnapshot>(m, "LevelSnapshot")
      .def_ro("price", &LevelSnapshot::price)
      .def_ro("total_qty", &LevelSnapshot::total_qty)
      .def_ro("order_count", &LevelSnapshot::order_count)
      .def("__repr__", [](const LevelSnapshot& l) {
        return "LevelSnapshot(price=" + std::to_string(l.price) + ", qty=" +
               std::to_string(l.total_qty) + ", n=" + std::to_string(l.order_count) + ")";
      });

  nb::class_<BookConfig>(m, "BookConfig")
      .def("__init__",
           [](BookConfig* c, size_t max_orders, size_t max_levels, size_t map_capacity,
              size_t side_capacity, bool pretouch) {
             new (c) BookConfig{max_orders, max_levels, map_capacity, side_capacity, pretouch};
           },
           "max_orders"_a = size_t{1} << 17, "max_levels"_a = 16384,
           "map_capacity"_a = size_t{1} << 18, "side_capacity"_a = 8192, "pretouch"_a = false)
      .def_rw("max_orders", &BookConfig::max_orders)
      .def_rw("max_levels", &BookConfig::max_levels)
      .def_rw("map_capacity", &BookConfig::map_capacity)
      .def_rw("side_capacity", &BookConfig::side_capacity)
      .def_rw("pretouch", &BookConfig::pretouch);

  nb::class_<OrderBook>(m, "OrderBook")
      .def(nb::init<const BookConfig&>(), "config"_a)
      .def("__init__", [](OrderBook* b) { new (b) OrderBook(BookConfig{size_t{1} << 17, 16384, size_t{1} << 18, 8192, false}); })
      .def("add_order", &OrderBook::add_order, "order_id"_a, "side"_a, "price"_a, "qty"_a,
           "ts"_a = 0, "is_strategy"_a = false)
      .def("cancel_order", &OrderBook::cancel_order, "order_id"_a, "qty"_a)
      .def("delete_order", &OrderBook::delete_order, "order_id"_a)
      .def("execute_order",
           [](OrderBook& b, uint64_t id, uint32_t q) {
             const ExecResult r = b.execute_order(id, q);
             return std::make_tuple(r.ok, r.executed, r.price);
           },
           "order_id"_a, "qty"_a)
      .def("execute_with_price",
           [](OrderBook& b, uint64_t id, uint32_t q, int64_t px) {
             const ExecResult r = b.execute_with_price(id, q, px);
             return std::make_tuple(r.ok, r.executed, r.price);
           },
           "order_id"_a, "qty"_a, "price"_a)
      .def("replace_order", &OrderBook::replace_order, "old_id"_a, "new_id"_a, "new_qty"_a,
           "new_price"_a, "ts"_a = 0)
      .def("apply", &OrderBook::apply, "event"_a)
      .def("clear", &OrderBook::clear)
      .def("best_bid", &OrderBook::best_bid)
      .def("best_ask", &OrderBook::best_ask)
      .def("best_bid_qty", &OrderBook::best_bid_qty)
      .def("best_ask_qty", &OrderBook::best_ask_qty)
      .def("mid_price_ticks", &OrderBook::mid_price_ticks)
      .def("spread_ticks", &OrderBook::spread_ticks)
      .def("l2_levels", &OrderBook::l2_levels, "side"_a, "depth"_a = 5)
      .def("queue_ahead", &OrderBook::queue_ahead, "order_id"_a)
      .def("find_order",
           [](const OrderBook& b, uint64_t id) -> std::optional<std::tuple<int64_t, uint32_t, Side, uint64_t>> {
             const OrderNode* n = b.find_order(id);
             if (n == nullptr) return std::nullopt;
             return std::make_tuple(n->price, n->qty, n->side, n->seq);
           },
           "order_id"_a)
      .def("order_count", &OrderBook::order_count)
      .def("level_count", [](const OrderBook& b) { return b.level_count(); })
      .def("next_seq", &OrderBook::next_seq);

  nb::class_<GeneratorConfig>(m, "GeneratorConfig")
      .def(nb::init<>())
      .def_rw("seed", &GeneratorConfig::seed)
      .def_rw("num_events", &GeneratorConfig::num_events)
      .def_rw("locate", &GeneratorConfig::locate)
      .def_rw("symbol", &GeneratorConfig::symbol)
      .def_rw("start_price", &GeneratorConfig::start_price)
      .def_rw("tick", &GeneratorConfig::tick)
      .def_rw("mu", &GeneratorConfig::mu)
      .def_rw("alpha", &GeneratorConfig::alpha)
      .def_rw("beta", &GeneratorConfig::beta)
      .def_rw("jump_prob", &GeneratorConfig::jump_prob)
      .def_rw("jump_min_ticks", &GeneratorConfig::jump_min_ticks)
      .def_rw("jump_max_ticks", &GeneratorConfig::jump_max_ticks)
      .def_rw("sweep_max_events", &GeneratorConfig::sweep_max_events)
      .def_rw("stub_prob", &GeneratorConfig::stub_prob)
      .def_rw("wire_latency_mean_ns", &GeneratorConfig::wire_latency_mean_ns)
      .def_rw("start_ts", &GeneratorConfig::start_ts);

  m.def("generate_synthetic_events",
        [](const GeneratorConfig& c) { return FeedGenerator(c).generate(); }, "config"_a);
  m.def("read_itch_events", &read_itch, "path"_a);
  m.def("read_mbo_events", &read_mbo, "path"_a);
  m.def("write_itch_file",
        [](const std::vector<L3Event>& ev, const GeneratorConfig& c, const std::string& path) {
          write_file(path, encode_itch(ev, c));
        },
        "events"_a, "config"_a, "path"_a);
  m.def("write_mbo_file",
        [](const std::vector<L3Event>& ev, const std::string& path) {
          write_file(path, encode_mbo(ev));
        },
        "events"_a, "path"_a);

  nb::class_<Fill>(m, "Fill")
      .def_ro("ts", &Fill::ts)
      .def_ro("arrive_ts", &Fill::arrive_ts)
      .def_ro("quote_id", &Fill::quote_id)
      .def_ro("ahead0", &Fill::ahead0)
      .def_ro("mid_pre", &Fill::mid_pre)
      .def_ro("price", &Fill::px)
      .def_ro("qty", &Fill::qty)
      .def_ro("side", &Fill::side)
      .def_ro("cancel_in_flight", &Fill::cancel_in_flight)
      .def_ro("through", &Fill::through);

  nb::class_<QuoteState>(m, "QuoteState")
      .def_ro("live", &QuoteState::live)
      .def_ro("cancel_pending", &QuoteState::cancel_pending)
      .def_ro("place_pending", &QuoteState::place_pending)
      .def_ro("price", &QuoteState::px)
      .def_ro("rem", &QuoteState::rem)
      .def_ro("ahead", &QuoteState::ahead)
      .def_ro("quote_id", &QuoteState::quote_id)
      .def_ro("arrive_ts", &QuoteState::arrive_ts)
      .def_ro("pending_price", &QuoteState::pending_px)
      .def_prop_ro("busy", &QuoteState::busy);

  nb::class_<Obs>(m, "Obs")
      .def_ro("t_obs", &Obs::t_obs)
      .def_ro("best_bid", &Obs::best_bid)
      .def_ro("best_ask", &Obs::best_ask)
      .def_ro("bid_qty", &Obs::bid_qty)
      .def_ro("ask_qty", &Obs::ask_qty)
      .def_ro("mid", &Obs::mid)
      .def_ro("ofi", &Obs::ofi)
      .def_ro("pos", &Obs::pos);

  nb::class_<QueueSimBook>(m, "QueueSimBook")
      .def(nb::init<const BookConfig&>(), "config"_a)
      .def("__init__",
           [](QueueSimBook* s) {
             new (s) QueueSimBook(BookConfig{size_t{1} << 17, 16384, size_t{1} << 18, 8192, false});
           })
      .def_prop_ro("book", [](QueueSimBook& s) -> OrderBook& { return s.book(); },
                   nb::rv_policy::reference_internal)
      .def("set_ofi_params", &QueueSimBook::set_ofi_params, "tau_ns"_a, "depth_decay"_a)
      .def("load_events", &QueueSimBook::load_events, "events"_a)
      .def("load_generated", &QueueSimBook::load_generated, "config"_a)
      .def("num_events", &QueueSimBook::num_events)
      .def("position", &QueueSimBook::position)
      .def("done", &QueueSimBook::done)
      .def("advance", &QueueSimBook::advance, "n"_a)
      .def("process", &QueueSimBook::process, "event"_a)
      .def("place", &QueueSimBook::place, "side"_a, "price"_a, "qty"_a, "now"_a, "delay_ns"_a = 0)
      .def("cancel", &QueueSimBook::cancel, "side"_a, "now"_a, "delay_ns"_a = 0)
      .def("requote", &QueueSimBook::requote, "side"_a, "price"_a, "qty"_a, "now"_a,
           "delay_ns"_a = 0)
      .def("quote_state", &QueueSimBook::quote_state, "side"_a)
      .def("queue_ahead", &QueueSimBook::queue_ahead, "side"_a)
      .def("observe", &QueueSimBook::observe)
      .def("drain_fills", &QueueSimBook::drain_fills)
      .def("last_event_ofi", &QueueSimBook::last_event_ofi)
      .def("mid_series",
           [](const QueueSimBook& s) {
             return std::make_tuple(to_numpy(s.series_ts_), to_numpy(s.series_mid_));
           })
      .def_prop_ro("n_placed", &QueueSimBook::n_placed)
      .def_prop_ro("n_cancel_sent", &QueueSimBook::n_cancel_sent)
      .def_prop_ro("n_arrived", &QueueSimBook::n_arrived)
      .def_prop_ro("n_rejected_cross", &QueueSimBook::n_rejected_cross)
      .def_prop_ro("n_fills", &QueueSimBook::n_fills);
}

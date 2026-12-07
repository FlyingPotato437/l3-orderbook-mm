#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

#include "lob/databento_mbo_parser.hpp"
#include "lob/feed_generator.hpp"
#include "lob/itch50_parser.hpp"
#include "lob/latency_histogram.hpp"
#include "lob/naive_order_book.hpp"
#include "lob/order_book.hpp"
#include "lob/timing.hpp"

using namespace lob;

static std::vector<L3Event> parse_itch(const std::vector<uint8_t>& b, ItchStats* st = nullptr,
                                       Itch50Parser* p = nullptr) {
  std::vector<L3Event> out;
  Itch50Parser local;
  Itch50Parser& pp = p ? *p : local;
  ItchStats s = pp.parse(b.data(), b.size(), [&](const L3Event& e) { out.push_back(e); });
  if (st) *st = s;
  return out;
}

TEST(Itch, ExactSpecLengths) {
  const std::pair<char, int> spec[] = {
      {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28},
      {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40}, {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19},
      {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
  for (auto [t, n] : spec) EXPECT_EQ(itch::msg_len(uint8_t(t)), n) << t;
  EXPECT_EQ(itch::msg_len('Z'), 0);
}

TEST(Itch, EveryTypeFrameIsCountedWithoutErrors) {
  std::vector<uint8_t> b;
  const char types[] = "SRHYLVWKJhAFECXDUPQBINO";
  for (char t : types) {
    if (!t) break;
    const uint16_t n = itch::msg_len(uint8_t(t));
    const size_t base = b.size();
    b.resize(base + 2 + n, 0);
    itch::put16(&b[base], n);
    b[base + 2] = uint8_t(t);
  }
  ItchStats st;
  parse_itch(b, &st);
  EXPECT_EQ(st.frames, 23u);
  EXPECT_EQ(st.unknown, 0u);
  EXPECT_EQ(st.parse_errors, 0u);
  EXPECT_FALSE(st.truncated_tail);
  for (char t : types) if (t) EXPECT_EQ(st.count(t), 1u) << t;
  EXPECT_EQ(st.events, 8u);  // A F E C X D U P
}

TEST(Itch, RoundTripEveryEventTypeAndTickerMap) {
  Itch50Writer w;
  w.system_event(100, 'O');
  w.stock_directory(7, 101, "AAPL");
  w.system_event(102, 'S');
  w.add(1000, 7, 11, Side::Bid, 300, "AAPL", 1500000);
  w.add(1001, 7, 12, Side::Ask, 200, "AAPL", 1500100, true);  // 'F'
  w.executed(1002, 7, 11, 100);
  w.executed_price(1003, 7, 12, 50, 1500050);
  w.cancel(1004, 7, 11, 25);
  w.replace(1005, 7, 12, 13, 400, 1500200);
  w.trade(1006, 7, 0, Side::Ask, 60, "AAPL", 1500010);
  w.del(1007, 7, 13);
  Itch50Parser p;
  ItchStats st;
  auto ev = parse_itch(w.buf, &st, &p);
  EXPECT_EQ(st.parse_errors, 0u);
  EXPECT_EQ(st.count('F'), 1u);
  EXPECT_EQ(p.ticker(7), "AAPL");
  ASSERT_EQ(ev.size(), 8u);
  EXPECT_EQ(ev[0].type, EventType::Add);  EXPECT_EQ(ev[0].order_id, 11u);  EXPECT_EQ(ev[0].side, Side::Bid);
  EXPECT_EQ(ev[0].qty, 300u); EXPECT_EQ(ev[0].price, 1500000); EXPECT_EQ(ev[0].ts_event, 1000u);
  EXPECT_EQ(ev[0].stock_locate, 7);
  EXPECT_EQ(ev[1].type, EventType::Add);  EXPECT_EQ(ev[1].side, Side::Ask);
  EXPECT_EQ(ev[2].type, EventType::Execute); EXPECT_EQ(ev[2].qty, 100u);
  EXPECT_EQ(ev[3].type, EventType::ExecuteWithPrice); EXPECT_EQ(ev[3].price, 1500050); EXPECT_EQ(ev[3].qty, 50u);
  EXPECT_EQ(ev[4].type, EventType::Cancel); EXPECT_EQ(ev[4].qty, 25u);
  EXPECT_EQ(ev[5].type, EventType::Replace); EXPECT_EQ(ev[5].order_id, 12u); EXPECT_EQ(ev[5].new_order_id, 13u);
  EXPECT_EQ(ev[5].qty, 400u); EXPECT_EQ(ev[5].price, 1500200);
  EXPECT_EQ(ev[6].type, EventType::Trade); EXPECT_EQ(ev[6].price, 1500010);
  EXPECT_EQ(ev[7].type, EventType::Delete); EXPECT_EQ(ev[7].order_id, 13u);
}

TEST(Itch, FortyEightBitTimestampAndPriceRange) {
  Itch50Writer w;
  const uint64_t ts = 0xFFFFFFFFFFFFULL;
  w.add(ts, 1, 1, Side::Ask, 1, "X", 1999999900);  // $199,999.99
  auto ev = parse_itch(w.buf);
  ASSERT_EQ(ev.size(), 1u);
  EXPECT_EQ(ev[0].ts_event, ts);
  EXPECT_EQ(ev[0].price, 1999999900);
}

TEST(Itch, TruncatedTailIsReportedNotAnError) {
  Itch50Writer w;
  w.add(1, 1, 1, Side::Bid, 10, "X", 100);
  w.add(2, 1, 2, Side::Bid, 10, "X", 100);
  const size_t full = w.buf.size();
  for (size_t cut : {size_t{1}, size_t{2}, size_t{10}, size_t{37}}) {
    std::vector<uint8_t> t(w.buf.begin(), w.buf.begin() + (full - cut));
    ItchStats st;
    auto ev = parse_itch(t, &st);
    EXPECT_EQ(ev.size(), 1u) << cut;
    EXPECT_TRUE(st.truncated_tail) << cut;
    EXPECT_EQ(st.parse_errors, 0u);
    EXPECT_EQ(st.bytes_consumed, full / 2);
  }
  ItchStats st;
  parse_itch(w.buf, &st);
  EXPECT_FALSE(st.truncated_tail);  // clean EOF
  EXPECT_EQ(st.bytes_consumed, full);
}

TEST(Itch, UnknownTypeAndBadLengthAreSkippedAndCounted) {
  Itch50Writer w;
  w.add(1, 1, 1, Side::Bid, 10, "X", 100);
  std::vector<uint8_t> junk = {0, 5, 'Z', 1, 2, 3, 4};      // unknown type, len 5
  std::vector<uint8_t> bad = {0, 4, 'A', 0, 0, 0};          // 'A' with wrong length
  w.buf.insert(w.buf.end(), junk.begin(), junk.end());
  w.buf.insert(w.buf.end(), bad.begin(), bad.end());
  w.add(2, 1, 2, Side::Ask, 10, "X", 101);
  ItchStats st;
  auto ev = parse_itch(w.buf, &st);
  EXPECT_EQ(ev.size(), 2u);
  EXPECT_EQ(st.unknown, 1u);
  EXPECT_EQ(st.parse_errors, 1u);
}

TEST(Itch, FileMmapRoundTripWithGeneratedFeed) {
  GeneratorConfig cfg;
  cfg.num_events = 20000;
  auto events = FeedGenerator(cfg).generate();
  auto bytes = encode_itch(events, cfg);
  char path[] = "/tmp/lob_itch_XXXXXX";
  int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  write_file(path, bytes);
  OrderBook a({1 << 16, 4096, 1 << 17, 4096}), b({1 << 16, 4096, 1 << 17, 4096});
  for (const auto& e : events) a.apply(e);
  Itch50Parser p;
  size_t n = 0;
  ItchStats st = p.parse_file(path, [&](const L3Event& e) { b.apply(e); ++n; });
  std::remove(path);
  EXPECT_EQ(p.ticker(cfg.locate), cfg.symbol);
  EXPECT_EQ(st.parse_errors, 0u);
  EXPECT_EQ(st.unknown, 0u);
  EXPECT_EQ(st.count('R'), 1u);
  EXPECT_EQ(st.count('S'), 4u);
  EXPECT_GT(st.count('F'), 0u);
  size_t expected = 0;
  for (auto& e : events) expected += e.type != EventType::Clear;
  EXPECT_EQ(n, expected);
  EXPECT_EQ(a.best_bid(), b.best_bid());
  EXPECT_EQ(a.best_ask(), b.best_ask());
  EXPECT_EQ(a.order_count(), b.order_count());
  EXPECT_EQ(a.l2_levels(Side::Bid, 10), b.l2_levels(Side::Bid, 10));
  EXPECT_EQ(a.l2_levels(Side::Ask, 10), b.l2_levels(Side::Ask, 10));
}

TEST(Mbo, StructSizeAndPriceConversion) {
  static_assert(sizeof(MboMsg) == 56);
  EXPECT_EQ(MboParser::to_ticks(150'000'000'000LL), 1500000);  // $150.00
  EXPECT_EQ(MboParser::to_ticks(100'000), 1);                   // $0.0001
  EXPECT_EQ(MboParser::to_ticks(kMboUndefPrice), 0);
  EXPECT_EQ(MboParser::from_ticks(1999999900), 199999990000000LL);
}

TEST(Mbo, RoundTripPreservesTimestampsAndAllActions) {
  std::vector<L3Event> in;
  auto mk = [&](EventType t, OrderId id, Side s, Price px, Qty q, TimestampNs ts) {
    L3Event e; e.type = t; e.order_id = id; e.side = s; e.price = px; e.qty = q;
    e.ts_event = ts; e.ts_recv = ts + 12345; e.stock_locate = 1; in.push_back(e);
  };
  mk(EventType::Add, 1, Side::Bid, 1000000, 300, 1'700'000'000'000'000'000ULL);
  mk(EventType::Add, 2, Side::Ask, 1000100, 200, 1'700'000'000'000'000'100ULL);
  mk(EventType::Execute, 1, Side::Bid, 0, 100, 1'700'000'000'000'000'200ULL);
  mk(EventType::Cancel, 1, Side::Bid, 0, 50, 1'700'000'000'000'000'300ULL);
  mk(EventType::Trade, 0, Side::Ask, 1000050, 10, 1'700'000'000'000'000'400ULL);
  mk(EventType::Delete, 2, Side::Ask, 0, 0, 1'700'000'000'000'000'500ULL);
  mk(EventType::Clear, 0, Side::Bid, 0, 0, 1'700'000'000'000'000'600ULL);
  auto bytes = encode_mbo(in);
  ASSERT_EQ(bytes.size(), 7 * sizeof(MboMsg));
  std::vector<L3Event> out;
  MboStats st = MboParser{}.parse(bytes.data(), bytes.size(), [&](const L3Event& e) { out.push_back(e); });
  EXPECT_EQ(st.bad_records, 0u);
  ASSERT_EQ(out.size(), 7u);
  const EventType want[] = {EventType::Add, EventType::Add, EventType::Execute, EventType::Cancel,
                            EventType::Trade, EventType::Cancel, EventType::Clear};
  for (size_t i = 0; i < 7; ++i) {
    EXPECT_EQ(out[i].type, want[i]) << i;
    EXPECT_EQ(out[i].ts_event, in[i].ts_event);
    EXPECT_EQ(out[i].ts_recv, in[i].ts_recv);
  }
  EXPECT_EQ(out[0].price, 1000000);
  EXPECT_EQ(out[0].qty, 300u);
  EXPECT_EQ(out[2].price, 1000000);  // writer filled the resting price
  EXPECT_EQ(out[5].qty, 200u);       // Delete became sized cancel
  EXPECT_EQ(out[4].price, 1000050);
}

TEST(Mbo, TruncatedTailAndGeneratedFeedDrivesIdenticalBook) {
  GeneratorConfig cfg;
  cfg.num_events = 20000;
  cfg.seed = 9;
  auto events = FeedGenerator(cfg).generate();
  auto bytes = encode_mbo(events);
  OrderBook a({1 << 16, 4096, 1 << 17, 4096}), b({1 << 16, 4096, 1 << 17, 4096});
  for (const auto& e : events) a.apply(e);
  std::vector<uint8_t> cut(bytes.begin(), bytes.end() - 20);
  MboStats st = MboParser{}.parse(cut.data(), cut.size(), [](const L3Event&) {});
  EXPECT_TRUE(st.truncated_tail);
  EXPECT_EQ(st.truncated_bytes, sizeof(MboMsg) - 20);
  st = MboParser{}.parse(bytes.data(), bytes.size(), [&](const L3Event& e) { b.apply(e); });
  EXPECT_FALSE(st.truncated_tail);
  EXPECT_EQ(a.order_count(), b.order_count());
  EXPECT_EQ(a.best_bid(), b.best_bid());
  EXPECT_EQ(a.best_ask(), b.best_ask());
  EXPECT_EQ(a.l2_levels(Side::Bid, 10), b.l2_levels(Side::Bid, 10));
  EXPECT_EQ(a.l2_levels(Side::Ask, 10), b.l2_levels(Side::Ask, 10));
}

TEST(Generator, DeterministicRealisticAndAdverse) {
  GeneratorConfig cfg;
  cfg.num_events = 50000;
  auto e1 = FeedGenerator(cfg).generate();
  auto e2 = FeedGenerator(cfg).generate();
  ASSERT_EQ(e1.size(), 50000u);
  for (size_t i = 0; i < e1.size(); ++i) {
    ASSERT_EQ(e1[i].order_id, e2[i].order_id);
    ASSERT_EQ(e1[i].ts_event, e2[i].ts_event);
  }
  size_t counts[8] = {};
  uint64_t min_lat = UINT64_MAX;
  for (size_t i = 0; i < e1.size(); ++i) {
    ++counts[int(e1[i].type)];
    EXPECT_GE(e1[i].ts_recv, e1[i].ts_event);
    min_lat = std::min(min_lat, e1[i].ts_recv - e1[i].ts_event);
    if (i) EXPECT_GE(e1[i].ts_event, e1[i - 1].ts_event);
  }
  EXPECT_GE(min_lat, 5000u);
  for (EventType t : {EventType::Add, EventType::Execute, EventType::Cancel, EventType::Delete,
                      EventType::Replace, EventType::Trade, EventType::ExecuteWithPrice})
    EXPECT_GT(counts[int(t)], 0u) << int(t);
  // every generated event must be valid against the book
  OrderBook book({1 << 16, 4096, 1 << 17, 4096});
  for (auto& e : e1) ASSERT_TRUE(book.apply(e));
}

TEST(Timing, ResolutionAndHistogram) {
  EXPECT_GT(ns_per_tick(), 0.0);
  EXPECT_GT(tick_resolution_ns(), 0.0);
  LatencyHistogram h(1000);
  for (int i = 1; i <= 1000; ++i) h.record_ns(double(i));
  auto s = h.summarize();
  EXPECT_EQ(s.count, 1000u);
  EXPECT_DOUBLE_EQ(s.min, 1.0);
  EXPECT_DOUBLE_EQ(s.max, 1000.0);
  EXPECT_DOUBLE_EQ(s.p50, 500.0);
  EXPECT_DOUBLE_EQ(s.p90, 900.0);
  EXPECT_DOUBLE_EQ(s.p99, 990.0);
  EXPECT_DOUBLE_EQ(s.p999, 999.0);
  EXPECT_DOUBLE_EQ(s.p9999, 1000.0);
  EXPECT_DOUBLE_EQ(s.mean, 500.5);
  LatencyHistogram b(10);
  b.record(1000, 64);  // 1000 ticks over 64 ops
  EXPECT_NEAR(b.samples()[0], ticks_to_ns(1000) / 64.0, 1e-9);
  for (int i = 0; i < 20; ++i) b.record_ns(1.0);
  EXPECT_EQ(b.summarize().dropped, 11u);
}

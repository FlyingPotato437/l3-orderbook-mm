#include <gtest/gtest.h>

#include <cstdlib>
#include <new>
#include <random>
#include <vector>

#include "lob/feed_generator.hpp"
#include "lob/naive_order_book.hpp"
#include "lob/order_book.hpp"

// ---- global allocation counter (thread-local; counts only while armed) ------------------------
namespace {
thread_local bool g_armed = false;
thread_local uint64_t g_allocs = 0;
inline void* counted_alloc(size_t n) {
  if (g_armed) ++g_allocs;
  void* p = std::malloc(n ? n : 1);
  if (!p) throw std::bad_alloc();
  return p;
}
inline void* counted_alloc_aligned(size_t n, size_t al) {
  if (g_armed) ++g_allocs;
  void* p = nullptr;
  if (al < sizeof(void*)) al = sizeof(void*);
  if (posix_memalign(&p, al, n ? n : 1) != 0) throw std::bad_alloc();
  return p;
}
struct AllocScope {
  AllocScope() { g_allocs = 0; g_armed = true; }
  ~AllocScope() { g_armed = false; }
  [[nodiscard]] uint64_t count() const { return g_allocs; }
};
}  // namespace

void* operator new(size_t n) { return counted_alloc(n); }
void* operator new[](size_t n) { return counted_alloc(n); }
void* operator new(size_t n, std::align_val_t a) { return counted_alloc_aligned(n, size_t(a)); }
void* operator new[](size_t n, std::align_val_t a) { return counted_alloc_aligned(n, size_t(a)); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { try { return counted_alloc(n); } catch (...) { return nullptr; } }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { std::free(p); }

using namespace lob;

static BookConfig small_cfg() { return BookConfig{1 << 16, 8192, 1 << 17, 8192, false}; }

TEST(Book, EmptyBook) {
  OrderBook b(small_cfg());
  EXPECT_EQ(b.best_bid(), kNoPrice);
  EXPECT_EQ(b.best_ask(), kNoPrice);
  EXPECT_EQ(b.best_bid_qty(), 0u);
  EXPECT_EQ(b.mid_price_ticks(), 0.0);
  EXPECT_EQ(b.spread_ticks(), 0);
  EXPECT_TRUE(b.l2_levels(Side::Bid, 5).empty());
  EXPECT_EQ(b.queue_ahead(42), 0u);
  EXPECT_EQ(b.find_order(42), nullptr);
}

TEST(Book, AddCancelDeleteAndRejects) {
  OrderBook b(small_cfg());
  EXPECT_TRUE(b.add_order(1, Side::Bid, 10000, 100));
  EXPECT_FALSE(b.add_order(1, Side::Bid, 10000, 100));  // dup id
  EXPECT_FALSE(b.add_order(2, Side::Bid, 10000, 0));    // zero qty
  EXPECT_FALSE(b.add_order(3, Side::Bid, 0, 5));        // invalid price
  EXPECT_TRUE(b.add_order(2, Side::Ask, 10100, 50));
  EXPECT_EQ(b.best_bid(), 10000);
  EXPECT_EQ(b.best_ask(), 10100);
  EXPECT_EQ(b.spread_ticks(), 100);
  EXPECT_DOUBLE_EQ(b.mid_price_ticks(), 10050.0);
  EXPECT_TRUE(b.cancel_order(1, 40));
  EXPECT_EQ(b.best_bid_qty(), 60u);
  EXPECT_FALSE(b.cancel_order(99, 1));
  EXPECT_TRUE(b.cancel_order(1, 60));  // to zero => removed
  EXPECT_EQ(b.find_order(1), nullptr);
  EXPECT_EQ(b.best_bid(), kNoPrice);
  EXPECT_FALSE(b.delete_order(1));
  EXPECT_TRUE(b.delete_order(2));
  EXPECT_EQ(b.order_count(), 0u);
  EXPECT_EQ(b.level_count(), 0u);
}

TEST(Book, ExecutePartialFullAndWithPrice) {
  OrderBook b(small_cfg());
  b.add_order(1, Side::Ask, 20000, 100);
  auto r = b.execute_order(1, 30);
  EXPECT_TRUE(r.ok);
  EXPECT_EQ(r.executed, 30u);
  EXPECT_EQ(r.price, 20000);
  EXPECT_EQ(b.best_ask_qty(), 70u);
  r = b.execute_with_price(1, 20, 19990);
  EXPECT_TRUE(r.ok); EXPECT_EQ(r.executed, 20u); EXPECT_EQ(r.price, 19990);
  EXPECT_EQ(b.find_order(1)->price, 20000);  // resting price unchanged
  r = b.execute_order(1, 1000);              // over-execute clamps, removes
  EXPECT_EQ(r.executed, 50u);
  EXPECT_EQ(b.order_count(), 0u);
  EXPECT_FALSE(b.execute_order(1, 1).ok);
}

TEST(Book, FifoQueueAheadAndReplaceLosesPriority) {
  OrderBook b(small_cfg());
  b.add_order(1, Side::Bid, 10000, 100);
  b.add_order(2, Side::Bid, 10000, 200);
  b.add_order(3, Side::Bid, 10000, 300);
  EXPECT_EQ(b.queue_ahead(1), 0u);
  EXPECT_EQ(b.queue_ahead(2), 100u);
  EXPECT_EQ(b.queue_ahead(3), 300u);
  b.cancel_order(1, 50);  // partial cancel keeps priority
  EXPECT_EQ(b.queue_ahead(2), 50u);
  EXPECT_TRUE(b.replace_order(1, 4, 50, 10000));  // same price new id => back of queue
  EXPECT_EQ(b.find_order(1), nullptr);
  EXPECT_EQ(b.queue_ahead(2), 0u);
  EXPECT_EQ(b.queue_ahead(4), 500u);
  EXPECT_FALSE(b.replace_order(99, 5, 1, 1));
  EXPECT_FALSE(b.replace_order(2, 3, 1, 10000));  // new id exists
  EXPECT_TRUE(b.replace_order(2, 6, 10, 10100));  // moves level
  EXPECT_EQ(b.level_count(), 2u);
  EXPECT_EQ(b.best_bid(), 10100);
  EXPECT_EQ(b.find_order(6)->side, Side::Bid);
  EXPECT_LT(b.find_order(3)->seq, b.find_order(4)->seq);
}

TEST(Book, StubQuotesAndDeepLevels) {
  OrderBook b(small_cfg());
  NaiveOrderBook n;
  auto add = [&](OrderId id, Side s, Price p, Qty q) {
    ASSERT_EQ(b.add_order(id, s, p, q), n.add_order(id, s, p, q));
  };
  add(1, Side::Bid, 1, 100);            // $0.0001
  add(2, Side::Ask, 1999999900, 100);   // $199,999.99
  EXPECT_EQ(b.best_bid(), 1);
  EXPECT_EQ(b.best_ask(), 1999999900);
  add(3, Side::Bid, 10000, 10);
  add(4, Side::Ask, 10100, 10);
  EXPECT_EQ(b.best_bid(), 10000);
  EXPECT_EQ(b.best_ask(), 10100);
  EXPECT_EQ(b.l2_levels(Side::Bid, 5), n.l2_levels(Side::Bid, 5));
  EXPECT_EQ(b.l2_levels(Side::Ask, 5), n.l2_levels(Side::Ask, 5));
  // thousands of deep levels inserted in random order => binary-search path
  std::mt19937_64 rng(5);
  OrderId id = 100;
  for (int i = 0; i < 6000; ++i, ++id) {
    const Side s = (i & 1) ? Side::Ask : Side::Bid;
    const Price p = 1 + Price(rng() % 1999999000);
    add(id, s, p, 1 + Qty(rng() % 100));
  }
  for (Side s : {Side::Bid, Side::Ask}) {
    auto x = b.l2_levels(s, 100000), y = n.l2_levels(s, 100000);
    EXPECT_EQ(x, y);
    EXPECT_GT(x.size(), 2900u);
  }
  EXPECT_EQ(b.best_bid(), n.best_bid());
  EXPECT_EQ(b.best_ask(), n.best_ask());
  EXPECT_TRUE(b.delete_order(1)); EXPECT_TRUE(n.delete_order(1));
  EXPECT_TRUE(b.delete_order(2)); EXPECT_TRUE(n.delete_order(2));
  EXPECT_EQ(b.l2_levels(Side::Bid, 100000), n.l2_levels(Side::Bid, 100000));
  EXPECT_EQ(b.l2_levels(Side::Ask, 100000), n.l2_levels(Side::Ask, 100000));
}

TEST(Book, CapacityRejectsGracefully) {
  OrderBook b(BookConfig{4, 2, 8, 2, false});
  EXPECT_TRUE(b.add_order(1, Side::Bid, 100, 1));
  EXPECT_TRUE(b.add_order(2, Side::Bid, 101, 1));
  EXPECT_FALSE(b.add_order(3, Side::Bid, 102, 1));  // levels exhausted (2 slab levels)
  EXPECT_TRUE(b.add_order(4, Side::Bid, 100, 1));   // existing level OK
  EXPECT_TRUE(b.add_order(5, Side::Bid, 100, 1));
  EXPECT_FALSE(b.add_order(6, Side::Bid, 100, 1));  // orders exhausted
  EXPECT_EQ(b.order_count(), 4u);
  b.clear();
  EXPECT_EQ(b.order_count(), 0u);
  EXPECT_TRUE(b.add_order(1, Side::Ask, 100, 1));
}

TEST(Book, ApplyDispatch) {
  OrderBook b(small_cfg());
  L3Event e;
  e.type = EventType::Add; e.order_id = 1; e.side = Side::Bid; e.price = 500; e.qty = 100;
  EXPECT_TRUE(b.apply(e));
  e.type = EventType::Trade; EXPECT_TRUE(b.apply(e));
  e.type = EventType::Execute; e.qty = 40; EXPECT_TRUE(b.apply(e));
  EXPECT_EQ(b.best_bid_qty(), 60u);
  e.type = EventType::Replace; e.new_order_id = 2; e.qty = 7; e.price = 600; EXPECT_TRUE(b.apply(e));
  EXPECT_EQ(b.best_bid(), 600);
  e.type = EventType::Clear; EXPECT_TRUE(b.apply(e));
  EXPECT_EQ(b.order_count(), 0u);
  EXPECT_GE(b.event_count(), 4u);
  EXPECT_GT(b.next_seq(), 1u);
}

// ---- differential fuzz -------------------------------------------------------------------------
static void expect_same(const OrderBook& b, const NaiveOrderBook& n, uint64_t step) {
  ASSERT_EQ(b.best_bid(), n.best_bid()) << step;
  ASSERT_EQ(b.best_ask(), n.best_ask()) << step;
  ASSERT_EQ(b.best_bid_qty(), n.best_bid_qty()) << step;
  ASSERT_EQ(b.best_ask_qty(), n.best_ask_qty()) << step;
  ASSERT_EQ(b.order_count(), n.order_count()) << step;
  ASSERT_EQ(b.level_count(), n.level_count()) << step;
  ASSERT_EQ(b.l2_levels(Side::Bid, 5), n.l2_levels(Side::Bid, 5)) << step;
  ASSERT_EQ(b.l2_levels(Side::Ask, 5), n.l2_levels(Side::Ask, 5)) << step;
}

TEST(Fuzz, RandomOpsMatchNaiveAfterEveryOperation) {
  OrderBook b(small_cfg());
  NaiveOrderBook n;
  std::mt19937_64 rng(12345);
  std::vector<OrderId> ids;
  OrderId next = 1;
  const uint64_t kOps = 150000;
  for (uint64_t step = 0; step < kOps; ++step) {
    const int op = int(rng() % 100);
    const OrderId target = ids.empty() ? 999999999 : (rng() % 20 == 0 ? rng() % (next + 5) : ids[rng() % ids.size()]);
    if (op < 38) {
      const Side s = rng() & 1 ? Side::Bid : Side::Ask;
      Price p = 10000 + Price(rng() % 40) * 100;
      if (rng() % 200 == 0) p = (rng() & 1) ? 1 : 1999999900;
      const Qty q = Qty(rng() % 5 == 0 ? 0 : 1 + rng() % 500);
      const OrderId id = rng() % 50 == 0 && next > 1 ? rng() % next : next++;
      ASSERT_EQ(b.add_order(id, s, p, q), n.add_order(id, s, p, q)) << step;
      if (b.find_order(id) != nullptr) ids.push_back(id);
    } else if (op < 55) {
      const Qty q = Qty(rng() % 300);
      ASSERT_EQ(b.cancel_order(target, q), n.cancel_order(target, q)) << step;
    } else if (op < 68) {
      ASSERT_EQ(b.delete_order(target), n.delete_order(target)) << step;
    } else if (op < 80) {
      const Qty q = Qty(rng() % 400);
      auto x = b.execute_order(target, q), y = n.execute_order(target, q);
      ASSERT_EQ(x.ok, y.ok); ASSERT_EQ(x.executed, y.executed); ASSERT_EQ(x.price, y.price);
    } else if (op < 86) {
      const Qty q = Qty(rng() % 400);
      const Price tp = 9000 + Price(rng() % 8000);
      auto x = b.execute_with_price(target, q, tp), y = n.execute_with_price(target, q, tp);
      ASSERT_EQ(x.ok, y.ok); ASSERT_EQ(x.executed, y.executed); ASSERT_EQ(x.price, y.price);
    } else if (op < 99) {
      const OrderId nid = rng() % 30 == 0 ? target : next++;
      const Qty q = Qty(rng() % 8 == 0 ? 0 : 1 + rng() % 500);
      const Price p = 10000 + Price(rng() % 40) * 100;
      const bool r1 = b.replace_order(target, nid, q, p), r2 = n.replace_order(target, nid, q, p);
      ASSERT_EQ(r1, r2) << step;
      if (r1) ids.push_back(nid);
    } else if (rng() % 20 == 0) {
      b.clear(); n.clear(); ids.clear();
    }
    if (ids.size() > 4096) ids.erase(ids.begin(), ids.begin() + 2048);
    expect_same(b, n, step);
    if (::testing::Test::HasFatalFailure()) return;
  }
  // queue_ahead agrees for every surviving order
  for (OrderId id : ids) ASSERT_EQ(b.queue_ahead(id), n.queue_ahead(id));
}

TEST(Fuzz, GeneratedFeedMatchesNaive) {
  GeneratorConfig cfg;
  cfg.num_events = 100000;
  cfg.seed = 3;
  auto ev = FeedGenerator(cfg).generate();
  OrderBook b(small_cfg());
  NaiveOrderBook n;
  uint64_t step = 0;
  for (const auto& e : ev) {
    ASSERT_EQ(b.apply(e), n.apply(e)) << step;
    expect_same(b, n, step++);
    if (::testing::Test::HasFatalFailure()) return;
  }
}

// ---- zero heap allocation proof -------------------------------------------------------------------
TEST(ZeroAlloc, OrderBookHotPathNeverAllocatesNaiveDoes) {
  GeneratorConfig cfg;
  cfg.num_events = 100000;
  cfg.seed = 11;
  const std::vector<L3Event> ev = FeedGenerator(cfg).generate();  // allocate BEFORE arming
  OrderBook book(small_cfg());
  size_t applied = 0;
  uint64_t allocs;
  {
    AllocScope scope;
    for (const L3Event& e : ev) applied += book.apply(e);
    // also exercise every raw entry point once more
    book.add_order(9000000001, Side::Bid, 1, 10);
    book.add_order(9000000002, Side::Ask, 1999999900, 10);
    book.cancel_order(9000000001, 3);
    (void)book.execute_order(9000000002, 3);
    (void)book.execute_with_price(9000000002, 3, 5);
    book.replace_order(9000000001, 9000000003, 5, 77);
    book.delete_order(9000000003);
    book.delete_order(9000000002);
    LevelSnapshot buf[5];
    (void)book.l2_levels_into(Side::Bid, buf, 5);
    (void)book.queue_ahead(1);
    allocs = scope.count();
  }
  EXPECT_EQ(allocs, 0u);
  EXPECT_EQ(applied, ev.size());

  NaiveOrderBook naive;
  uint64_t naive_allocs;
  {
    AllocScope scope;
    for (const L3Event& e : ev) naive.apply(e);
    naive_allocs = scope.count();
  }
  EXPECT_GT(naive_allocs, 100000u);
  std::printf("[alloc proof] OrderBook: %llu allocs, NaiveOrderBook: %llu allocs over %zu events\n",
              (unsigned long long)allocs, (unsigned long long)naive_allocs, ev.size());
}

#include <gtest/gtest.h>

#include <random>
#include <unordered_map>
#include <vector>

#include "lob/flat_order_map.hpp"
#include "lob/slab_allocator.hpp"

using namespace lob;

TEST(FlatMap, BasicInsertFindErase) {
  SlabAllocator<OrderNode> slab(16);
  FlatOrderMap m(16);
  EXPECT_EQ(m.capacity(), 16u);
  OrderNode* a = slab.allocate();
  OrderNode* b = slab.allocate();
  EXPECT_TRUE(m.insert(1, a));
  EXPECT_TRUE(m.insert(2, b));
  EXPECT_FALSE(m.insert(1, b));  // dup
  EXPECT_EQ(m.find(1), a);
  EXPECT_EQ(m.find(2), b);
  EXPECT_EQ(m.find(3), nullptr);
  EXPECT_TRUE(m.erase(1));
  EXPECT_FALSE(m.erase(1));
  EXPECT_EQ(m.find(1), nullptr);
  EXPECT_EQ(m.size(), 1u);
  m.clear();
  EXPECT_EQ(m.size(), 0u);
  EXPECT_EQ(m.find(2), nullptr);
}

TEST(FlatMap, CapacityPowerOfTwoAndFullRejects) {
  SlabAllocator<OrderNode> slab(64);
  FlatOrderMap m(10);
  EXPECT_EQ(m.capacity(), 16u);
  int ok = 0;
  for (OrderId i = 1; i <= 32; ++i) ok += m.insert(i, slab.allocate()) ? 1 : 0;
  EXPECT_EQ(ok, 15);  // one slot always kept empty so probes terminate
}

TEST(FlatMap, RandomChurnMatchesStdUnorderedMap) {
  const size_t N = 4096;
  SlabAllocator<OrderNode> slab(N + 8);
  FlatOrderMap m(2 * N);
  std::unordered_map<OrderId, OrderNode*> ref;
  std::mt19937_64 rng(7);
  for (int i = 0; i < 400000; ++i) {
    const OrderId k = rng() % 6000 + 1;
    const int op = rng() % 3;
    if (op < 2) {
      if (ref.size() >= N) continue;
      OrderNode* n = slab.allocate();
      const bool ins = m.insert(k, n);
      EXPECT_EQ(ins, ref.emplace(k, n).second);
      if (!ins) slab.deallocate(n);
    } else {
      auto it = ref.find(k);
      OrderNode* got = m.erase_and_get(k);
      if (it == ref.end()) {
        EXPECT_EQ(got, nullptr);
      } else {
        EXPECT_EQ(got, it->second);
        slab.deallocate(it->second);
        ref.erase(it);
      }
    }
    if (i % 997 == 0) {
      ASSERT_EQ(m.size(), ref.size());
      for (auto& [key, v] : ref) ASSERT_EQ(m.find(key), v);
    }
  }
}

TEST(FlatMap, NoTombstoneDegradationAfterMillionsOfCancels) {
  SlabAllocator<OrderNode> slab(2048);
  FlatOrderMap m(4096);
  std::vector<OrderNode*> nodes;
  for (int i = 0; i < 1000; ++i) nodes.push_back(slab.allocate());
  OrderId next = 1;
  std::vector<OrderId> ids;
  for (int i = 0; i < 1000; ++i) { ids.push_back(next); ASSERT_TRUE(m.insert(next++, nodes[i])); }
  for (int i = 0; i < 3000000; ++i) {  // steady-state cancel + add (monotonic ids)
    const size_t j = i % ids.size();
    ASSERT_NE(m.erase_and_get(ids[j]), nullptr);
    ids[j] = next++;
    ASSERT_TRUE(m.insert(ids[j], nodes[j]));
  }
  size_t worst = 0;
  for (OrderId id : ids) worst = std::max(worst, m.probe_distance(id));
  EXPECT_LT(worst, 32u);
  EXPECT_EQ(m.size(), 1000u);
  EXPECT_EQ(m.find(next + 5), nullptr);  // miss terminates quickly
}

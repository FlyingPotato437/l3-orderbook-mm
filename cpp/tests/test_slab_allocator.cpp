#include <gtest/gtest.h>

#include <set>
#include <vector>

#include "lob/slab_allocator.hpp"
#include "lob/types.hpp"

using namespace lob;

TEST(Slab, AllocateDeallocateReuse) {
  SlabAllocator<OrderNode> a(8);
  EXPECT_EQ(a.capacity(), 8u);
  std::vector<OrderNode*> v;
  for (int i = 0; i < 8; ++i) {
    OrderNode* n = a.allocate();
    ASSERT_NE(n, nullptr);
    EXPECT_TRUE(a.owns(n));
    v.push_back(n);
  }
  EXPECT_TRUE(a.full());
  EXPECT_EQ(a.allocate(), nullptr);
  EXPECT_EQ(a.in_use(), 8u);
  EXPECT_EQ(a.high_water_mark(), 8u);
  std::set<OrderNode*> uniq(v.begin(), v.end());
  EXPECT_EQ(uniq.size(), 8u);
  a.deallocate(v[3]);
  EXPECT_EQ(a.in_use(), 7u);
  OrderNode* again = a.allocate();
  EXPECT_EQ(again, v[3]);  // LIFO free list
  EXPECT_EQ(a.high_water_mark(), 8u);
}

TEST(Slab, ConstructsWithArgsAndAlignment) {
  struct alignas(32) T {
    int x;
    explicit T(int v) : x(v) {}
  };
  SlabAllocator<T> a(4);
  T* p = a.allocate(7);
  EXPECT_EQ(p->x, 7);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % 32, 0u);
}

TEST(Slab, ResetRestoresCapacity) {
  SlabAllocator<PriceLevel> a(4);
  for (int i = 0; i < 4; ++i) (void)a.allocate();
  a.reset();
  EXPECT_EQ(a.in_use(), 0u);
  for (int i = 0; i < 4; ++i) EXPECT_NE(a.allocate(), nullptr);
  EXPECT_EQ(a.allocate(), nullptr);
}

TEST(Slab, ZeroCapacityThrows) { EXPECT_THROW(SlabAllocator<int>(0), std::invalid_argument); }

TEST(Slab, ChurnKeepsInUseConsistent) {
  SlabAllocator<OrderNode> a(1000);
  std::vector<OrderNode*> live;
  for (int i = 0; i < 100000; ++i) {
    if (live.size() < 1000 && (i % 3 != 0 || live.empty())) {
      live.push_back(a.allocate());
    } else {
      a.deallocate(live.back());
      live.pop_back();
    }
    ASSERT_EQ(a.in_use(), live.size());
  }
}

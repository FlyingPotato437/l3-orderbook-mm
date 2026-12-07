#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "lob/spsc_ring_buffer.hpp"
#include "lob/types.hpp"

using namespace lob;

TEST(Spsc, SingleThreadBasics) {
  SpscRingBuffer<int> q(5);
  EXPECT_EQ(q.capacity(), 8u);
  int v;
  EXPECT_FALSE(q.try_pop(v));
  for (int i = 0; i < 8; ++i) EXPECT_TRUE(q.try_push(i));
  EXPECT_FALSE(q.try_push(99));
  for (int i = 0; i < 8; ++i) { ASSERT_TRUE(q.try_pop(v)); EXPECT_EQ(v, i); }
  EXPECT_TRUE(q.empty());
}

TEST(Spsc, BatchWrapAround) {
  SpscRingBuffer<int> q(8);
  int in[6], out[8];
  int next = 0, expect = 0;
  for (int round = 0; round < 1000; ++round) {
    for (int& x : in) x = next++;
    size_t pushed = q.try_push_batch(in, 6);
    next -= int(6 - pushed);
    size_t got = q.try_pop_batch(out, 4);
    for (size_t i = 0; i < got; ++i) ASSERT_EQ(out[i], expect++);
  }
  size_t got;
  while ((got = q.try_pop_batch(out, 8)) > 0)
    for (size_t i = 0; i < got; ++i) ASSERT_EQ(out[i], expect++);
  EXPECT_EQ(expect, next);
}

TEST(Spsc, OneMillionItemsFifoAcrossThreads) {
  constexpr uint64_t N = 1'000'000;
  SpscRingBuffer<uint64_t> q(1024);
  std::atomic<bool> bad{false};
  std::thread prod([&] {
    for (uint64_t i = 0; i < N; ++i)
      while (!q.try_push(i)) std::this_thread::yield();
  });
  std::thread cons([&] {
    uint64_t expect = 0, v;
    while (expect < N) {
      if (q.try_pop(v)) {
        if (v != expect) { bad = true; return; }
        ++expect;
      } else {
        std::this_thread::yield();
      }
    }
  });
  prod.join();
  cons.join();
  EXPECT_FALSE(bad.load());
  EXPECT_TRUE(q.empty());
}

TEST(Spsc, BatchedMillionL3EventsAcrossThreads) {
  constexpr uint64_t N = 1'000'000;
  SpscRingBuffer<L3Event> q(4096);
  std::atomic<bool> bad{false};
  std::thread prod([&] {
    L3Event buf[32];
    uint64_t i = 0;
    while (i < N) {
      const size_t n = std::min<uint64_t>(32, N - i);
      for (size_t k = 0; k < n; ++k) { buf[k] = {}; buf[k].order_id = i + k; }
      size_t sent = 0;
      while (sent < n) {
        sent += q.try_push_batch(buf + sent, n - sent);
        if (sent < n) std::this_thread::yield();
      }
      i += n;
    }
  });
  std::thread cons([&] {
    L3Event buf[64];
    uint64_t expect = 0;
    while (expect < N) {
      const size_t g = q.try_pop_batch(buf, 64);
      if (g == 0) { std::this_thread::yield(); continue; }
      for (size_t k = 0; k < g; ++k)
        if (buf[k].order_id != expect++) { bad = true; return; }
    }
  });
  prod.join();
  cons.join();
  EXPECT_FALSE(bad.load());
}

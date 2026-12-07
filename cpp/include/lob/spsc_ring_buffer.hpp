#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>

namespace lob {

/// Lock-free single-producer / single-consumer ring buffer.
/// Capacity is rounded up to a power of two; storage is allocated once in the constructor.
/// head_/tail_ and their cached shadows each live on their own cache line.
template <typename T>
class SpscRingBuffer {
 public:
  explicit SpscRingBuffer(size_t min_capacity)
      : capacity_(std::bit_ceil(min_capacity < 2 ? size_t{2} : min_capacity)),
        mask_(capacity_ - 1),
        buf_(new T[capacity_]) {}

  SpscRingBuffer(const SpscRingBuffer&) = delete;
  SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;

  // ---- producer ----
  bool try_push(const T& v) noexcept {
    const size_t t = tail_.load(std::memory_order_relaxed);
    if (t - cached_head_ >= capacity_) {
      cached_head_ = head_.load(std::memory_order_acquire);
      if (t - cached_head_ >= capacity_) {
        return false;
      }
    }
    buf_[t & mask_] = v;
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  /// Pushes up to n items; returns number pushed.
  size_t try_push_batch(const T* items, size_t n) noexcept {
    const size_t t = tail_.load(std::memory_order_relaxed);
    size_t room = capacity_ - (t - cached_head_);
    if (room < n) {
      cached_head_ = head_.load(std::memory_order_acquire);
      room = capacity_ - (t - cached_head_);
    }
    const size_t k = n < room ? n : room;
    for (size_t i = 0; i < k; ++i) {
      buf_[(t + i) & mask_] = items[i];
    }
    if (k != 0) {
      tail_.store(t + k, std::memory_order_release);
    }
    return k;
  }

  // ---- consumer ----
  bool try_pop(T& out) noexcept {
    const size_t h = head_.load(std::memory_order_relaxed);
    if (h == cached_tail_) {
      cached_tail_ = tail_.load(std::memory_order_acquire);
      if (h == cached_tail_) {
        return false;
      }
    }
    out = buf_[h & mask_];
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  /// Pops up to max_n items into out; returns number popped.
  size_t try_pop_batch(T* out, size_t max_n) noexcept {
    const size_t h = head_.load(std::memory_order_relaxed);
    size_t avail = cached_tail_ - h;
    if (avail < max_n) {
      cached_tail_ = tail_.load(std::memory_order_acquire);
      avail = cached_tail_ - h;
    }
    const size_t k = max_n < avail ? max_n : avail;
    for (size_t i = 0; i < k; ++i) {
      out[i] = buf_[(h + i) & mask_];
    }
    if (k != 0) {
      head_.store(h + k, std::memory_order_release);
    }
    return k;
  }

  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
  /// Approximate occupancy (exact when called from either endpoint while idle).
  [[nodiscard]] size_t size_approx() const noexcept {
    return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool empty() const noexcept { return size_approx() == 0; }

 private:
  const size_t capacity_;
  const size_t mask_;
  std::unique_ptr<T[]> buf_;

  alignas(64) std::atomic<size_t> head_{0};  // consumer-owned
  alignas(64) size_t cached_tail_{0};        // consumer's view of tail_
  alignas(64) std::atomic<size_t> tail_{0};  // producer-owned
  alignas(64) size_t cached_head_{0};        // producer's view of head_
  char pad_[64 - sizeof(size_t)]{};
};

}  // namespace lob

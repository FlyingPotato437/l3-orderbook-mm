#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace lob {

/// Pre-allocated contiguous aligned object pool with intrusive O(1) free-list.
/// Performs zero heap allocations after construction.
template <typename T>
class SlabAllocator {
  struct FreeNode {
    FreeNode* next;
  };

  static constexpr size_t kAlignment = std::max<size_t>(alignof(T), 64);
  static constexpr size_t kSlotSize =
      ((std::max(sizeof(T), sizeof(FreeNode)) + alignof(T) - 1) / alignof(T)) * alignof(T);

 public:
  explicit SlabAllocator(size_t capacity, bool pretouch = false) : capacity_(capacity) {
    if (capacity_ == 0) {
      throw std::invalid_argument("SlabAllocator capacity must be > 0");
    }
    const size_t total_bytes = capacity_ * kSlotSize;
    pool_ = static_cast<std::byte*>(::operator new(total_bytes, std::align_val_t{kAlignment}));
    if (pretouch) {
      std::memset(pool_, 0, total_bytes);
    }
  }

  ~SlabAllocator() {
    if (pool_ != nullptr) {
      ::operator delete(pool_, std::align_val_t{kAlignment});
      pool_ = nullptr;
    }
  }

  SlabAllocator(const SlabAllocator&) = delete;
  SlabAllocator& operator=(const SlabAllocator&) = delete;

  SlabAllocator(SlabAllocator&& other) noexcept
      : pool_(other.pool_),
        free_head_(other.free_head_),
        capacity_(other.capacity_),
        bump_idx_(other.bump_idx_),
        in_use_(other.in_use_),
        high_water_mark_(other.high_water_mark_) {
    other.pool_ = nullptr;
    other.free_head_ = nullptr;
    other.capacity_ = 0;
    other.bump_idx_ = 0;
    other.in_use_ = 0;
    other.high_water_mark_ = 0;
  }

  SlabAllocator& operator=(SlabAllocator&& other) noexcept {
    if (this != &other) {
      if (pool_ != nullptr) {
        ::operator delete(pool_, std::align_val_t{kAlignment});
      }
      pool_ = other.pool_;
      free_head_ = other.free_head_;
      capacity_ = other.capacity_;
      bump_idx_ = other.bump_idx_;
      in_use_ = other.in_use_;
      high_water_mark_ = other.high_water_mark_;
      other.pool_ = nullptr;
      other.free_head_ = nullptr;
      other.capacity_ = 0;
      other.bump_idx_ = 0;
      other.in_use_ = 0;
      other.high_water_mark_ = 0;
    }
    return *this;
  }

  template <typename... Args>
  [[nodiscard]] T* allocate(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
    void* raw = nullptr;
    if (free_head_ != nullptr) {
      raw = free_head_;
      free_head_ = free_head_->next;
    } else if (bump_idx_ < capacity_) {
      raw = pool_ + bump_idx_ * kSlotSize;
      ++bump_idx_;
    } else {
      return nullptr;
    }
    ++in_use_;
    if (in_use_ > high_water_mark_) {
      high_water_mark_ = in_use_;
    }
    return new (raw) T(std::forward<Args>(args)...);
  }

  void deallocate(T* ptr) noexcept {
    if (ptr == nullptr) {
      return;
    }
    if constexpr (!std::is_trivially_destructible_v<T>) {
      ptr->~T();
    }
    auto* node = reinterpret_cast<FreeNode*>(ptr);
    node->next = free_head_;
    free_head_ = node;
    --in_use_;
  }

  /// O(1) reset of all slots (caller is responsible for clearing external pointers).
  void reset() noexcept {
    free_head_ = nullptr;
    bump_idx_ = 0;
    in_use_ = 0;
  }

  void pretouch() noexcept {
    if (pool_ != nullptr && capacity_ > 0) {
      volatile std::byte sink{0};
      const size_t total_bytes = capacity_ * kSlotSize;
      for (size_t offset = 0; offset < total_bytes; offset += 4096) {
        pool_[offset] = std::byte{0};
        sink = pool_[offset];
      }
      (void)sink;
    }
  }

  [[nodiscard]] bool owns(const T* ptr) const noexcept {
    if (ptr == nullptr || pool_ == nullptr) {
      return false;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    const auto begin = reinterpret_cast<std::uintptr_t>(pool_);
    const auto end = begin + capacity_ * kSlotSize;
    return addr >= begin && addr < end && ((addr - begin) % kSlotSize == 0);
  }

  [[nodiscard]] size_t in_use() const noexcept { return in_use_; }
  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] size_t high_water_mark() const noexcept { return high_water_mark_; }
  [[nodiscard]] bool full() const noexcept { return in_use_ >= capacity_; }
  static constexpr size_t slot_size() noexcept { return kSlotSize; }

 private:
  std::byte* pool_{nullptr};
  FreeNode* free_head_{nullptr};
  size_t capacity_{0};
  size_t bump_idx_{0};
  size_t in_use_{0};
  size_t high_water_mark_{0};
};

}  // namespace lob

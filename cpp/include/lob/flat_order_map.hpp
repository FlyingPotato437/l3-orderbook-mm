#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>

#include "lob/types.hpp"

namespace lob {

/// Pre-allocated open-addressing hash map (OrderId -> OrderNode*) with
/// SplitMix64 hashing, linear probing, and backward-shift deletion.
/// Zero tombstones and zero heap allocations after construction.
class FlatOrderMap {
  struct Entry {
    OrderId key{0};
    OrderNode* value{nullptr};
  };
  static_assert(sizeof(Entry) == 16);

 public:
  explicit FlatOrderMap(size_t min_capacity, bool pretouch = false) {
    if (min_capacity < 8) {
      min_capacity = 8;
    }
    capacity_ = std::bit_ceil(min_capacity);
    mask_ = capacity_ - 1;
    table_ = static_cast<Entry*>(
        ::operator new(capacity_ * sizeof(Entry), std::align_val_t{64}));
    std::memset(table_, 0, capacity_ * sizeof(Entry));
    if (pretouch) {
      this->pretouch();
    }
  }

  ~FlatOrderMap() {
    if (table_ != nullptr) {
      ::operator delete(table_, std::align_val_t{64});
      table_ = nullptr;
    }
  }

  FlatOrderMap(const FlatOrderMap&) = delete;
  FlatOrderMap& operator=(const FlatOrderMap&) = delete;

  FlatOrderMap(FlatOrderMap&& other) noexcept
      : table_(other.table_),
        capacity_(other.capacity_),
        mask_(other.mask_),
        size_(other.size_) {
    other.table_ = nullptr;
    other.capacity_ = 0;
    other.mask_ = 0;
    other.size_ = 0;
  }

  FlatOrderMap& operator=(FlatOrderMap&& other) noexcept {
    if (this != &other) {
      if (table_ != nullptr) {
        ::operator delete(table_, std::align_val_t{64});
      }
      table_ = other.table_;
      capacity_ = other.capacity_;
      mask_ = other.mask_;
      size_ = other.size_;
      other.table_ = nullptr;
      other.capacity_ = 0;
      other.mask_ = 0;
      other.size_ = 0;
    }
    return *this;
  }

  static inline uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }

  [[nodiscard]] bool insert(OrderId key, OrderNode* value) noexcept {
    if (value == nullptr || size_ + 1 >= capacity_) [[unlikely]] {
      return false;
    }
    size_t pos = hash_index(key);
    while (table_[pos].value != nullptr) {
      if (table_[pos].key == key) [[unlikely]] {
        return false;
      }
      pos = (pos + 1) & mask_;
    }
    table_[pos].key = key;
    table_[pos].value = value;
    ++size_;
    return true;
  }

  [[nodiscard]] OrderNode* find(OrderId key) const noexcept {
    size_t pos = hash_index(key);
    while (table_[pos].value != nullptr) {
      if (table_[pos].key == key) {
        return table_[pos].value;
      }
      pos = (pos + 1) & mask_;
    }
    return nullptr;
  }

  bool erase(OrderId key) noexcept { return erase_and_get(key) != nullptr; }

  [[nodiscard]] OrderNode* erase_and_get(OrderId key) noexcept {
    size_t pos = hash_index(key);
    while (table_[pos].value != nullptr) {
      if (table_[pos].key == key) {
        OrderNode* removed = table_[pos].value;
        size_t gap = pos;
        size_t curr = (pos + 1) & mask_;
        while (table_[curr].value != nullptr) {
          const size_t home = hash_index(table_[curr].key);
          if (((gap - home) & mask_) < ((curr - home) & mask_)) {
            table_[gap] = table_[curr];
            gap = curr;
          }
          curr = (curr + 1) & mask_;
        }
        table_[gap].key = 0;
        table_[gap].value = nullptr;
        --size_;
        return removed;
      }
      pos = (pos + 1) & mask_;
    }
    return nullptr;
  }

  void clear() noexcept {
    if (size_ > 0 && table_ != nullptr) {
      std::memset(table_, 0, capacity_ * sizeof(Entry));
      size_ = 0;
    }
  }

  void pretouch() noexcept {
    if (table_ != nullptr && capacity_ > 0) {
      auto* bytes = reinterpret_cast<volatile std::byte*>(table_);
      const size_t total_bytes = capacity_ * sizeof(Entry);
      for (size_t offset = 0; offset < total_bytes; offset += 4096) {
        bytes[offset] = std::byte{0};
      }
    }
  }

  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] double load_factor() const noexcept {
    return capacity_ == 0 ? 0.0 : static_cast<double>(size_) / static_cast<double>(capacity_);
  }

  /// Diagnostic helper for verifying zero tombstone buildup / bounded probe lengths.
  [[nodiscard]] size_t probe_distance(OrderId key) const noexcept {
    size_t pos = hash_index(key);
    size_t dist = 0;
    while (table_[pos].value != nullptr) {
      if (table_[pos].key == key) {
        return dist;
      }
      pos = (pos + 1) & mask_;
      ++dist;
    }
    return dist;
  }

 private:
  [[nodiscard]] inline size_t hash_index(OrderId key) const noexcept {
    return static_cast<size_t>(splitmix64(key)) & mask_;
  }

  Entry* table_{nullptr};
  size_t capacity_{0};
  size_t mask_{0};
  size_t size_{0};
};

}  // namespace lob

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

#include "lob/timing.hpp"

namespace lob {

struct LatencySummary {
  size_t count{0};
  size_t dropped{0};
  double min{0}, p50{0}, p90{0}, p99{0}, p999{0}, p9999{0}, max{0}, mean{0};  // nanoseconds/op
};

/// Exact latency recorder: stores one per-op nanosecond sample per record call (preallocated;
/// record() never allocates, extra samples beyond capacity are counted as dropped).
/// Supports amortized micro-batch timing: time N ops with one tick pair, record(ticks, N)
/// stores ticks_to_ns(ticks)/N, giving sub-tick resolution on coarse (24 MHz) counters.
class LatencyHistogram {
 public:
  explicit LatencyHistogram(size_t max_samples = 1u << 20) { samples_.reserve(max_samples); cap_ = max_samples; }

  void record_ns(double ns_per_op) noexcept {
    if (samples_.size() < cap_) {
      samples_.push_back(ns_per_op);  // within reserved capacity => no allocation
    } else {
      ++dropped_;
    }
  }
  /// `ticks` = elapsed counter ticks covering `batch_size` operations.
  void record(uint64_t ticks, uint32_t batch_size = 1) noexcept {
    record_ns(ticks_to_ns(ticks) / static_cast<double>(batch_size ? batch_size : 1));
  }

  void clear() noexcept { samples_.clear(); dropped_ = 0; }
  [[nodiscard]] size_t size() const noexcept { return samples_.size(); }

  /// Nearest-rank percentile, p in [0,100]. Sorts a copy-free view lazily.
  [[nodiscard]] LatencySummary summarize() {
    LatencySummary s;
    s.count = samples_.size();
    s.dropped = dropped_;
    if (samples_.empty()) {
      return s;
    }
    std::sort(samples_.begin(), samples_.end());
    s.min = samples_.front();
    s.max = samples_.back();
    s.mean = std::accumulate(samples_.begin(), samples_.end(), 0.0) / static_cast<double>(s.count);
    s.p50 = rank(50.0);
    s.p90 = rank(90.0);
    s.p99 = rank(99.0);
    s.p999 = rank(99.9);
    s.p9999 = rank(99.99);
    return s;
  }

  [[nodiscard]] const std::vector<double>& samples() const noexcept { return samples_; }

 private:
  [[nodiscard]] double rank(double pct) const noexcept {  // requires sorted samples_
    const double n = static_cast<double>(samples_.size());
    size_t r = static_cast<size_t>(std::ceil(pct / 100.0 * n - 1e-9));
    r = std::clamp<size_t>(r, 1, samples_.size());
    return samples_[r - 1];
  }

  std::vector<double> samples_;
  size_t cap_{0};
  size_t dropped_{0};
};

}  // namespace lob

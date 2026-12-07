#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#define LOB_TIMING_X86 1
#elif defined(__aarch64__) && !defined(__APPLE__)
#define LOB_TIMING_ARM_GENERIC 1
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#if defined(__aarch64__)
#define LOB_TIMING_APPLE_ARM 1
#else
#define LOB_TIMING_MACH 1
#endif
#endif

namespace lob {

/// Raw monotonic tick counter (cheap, ~1-2 ns to read).
///  x86-64: rdtsc; arm64: cntvct_el0 (24 MHz on Apple Silicon); fallback: steady_clock ns.
inline uint64_t read_ticks() noexcept {
#if defined(LOB_TIMING_X86)
  return __rdtsc();
#elif defined(LOB_TIMING_APPLE_ARM) || defined(LOB_TIMING_ARM_GENERIC)
  uint64_t v;
  asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v)::"memory");
  return v;
#elif defined(LOB_TIMING_MACH)
  return mach_absolute_time();
#else
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
#endif
}

/// Serializing end-of-region read (rdtscp on x86; isb-guarded on arm64).
inline uint64_t read_ticks_end() noexcept {
#if defined(LOB_TIMING_X86)
  unsigned aux;
  return __rdtscp(&aux);
#else
  return read_ticks();
#endif
}

namespace detail {
inline double calibrate_ns_per_tick() noexcept {
#if defined(LOB_TIMING_APPLE_ARM) || defined(LOB_TIMING_ARM_GENERIC)
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f ? 1e9 / static_cast<double>(f) : 1.0;
#elif defined(LOB_TIMING_MACH)
  mach_timebase_info_data_t tb{};
  mach_timebase_info(&tb);
  return static_cast<double>(tb.numer) / static_cast<double>(tb.denom);
#elif defined(LOB_TIMING_X86)
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::now();
  const uint64_t c0 = read_ticks();
  while (clk::now() - t0 < std::chrono::milliseconds(20)) {
  }
  const uint64_t c1 = read_ticks();
  const auto t1 = clk::now();
  const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
  return ns / static_cast<double>(c1 - c0);
#else
  return 1.0;
#endif
}
}  // namespace detail

/// Nanoseconds per tick (calibrated once).
inline double ns_per_tick() noexcept {
  static const double v = detail::calibrate_ns_per_tick();
  return v;
}

inline double ticks_to_ns(uint64_t ticks) noexcept { return static_cast<double>(ticks) * ns_per_tick(); }

/// Runtime-measured effective clock resolution in ns: the smallest non-zero delta between
/// back-to-back tick reads (e.g. ~41.7 ns on a 24 MHz Apple counter, ~0.3 ns on x86 TSC).
inline double tick_resolution_ns(int samples = 2000) noexcept {
  uint64_t best = UINT64_MAX;
  for (int i = 0; i < samples; ++i) {
    const uint64_t a = read_ticks();
    uint64_t b = read_ticks();
    int guard = 0;
    while (b == a && ++guard < 100000) {
      b = read_ticks();
    }
    if (b > a) {
      best = std::min(best, b - a);
    }
  }
  return best == UINT64_MAX ? ns_per_tick() : static_cast<double>(best) * ns_per_tick();
}

/// Simple scoped timer helper: elapsed ticks between construction and elapsed_ticks().
struct TickTimer {
  uint64_t start{read_ticks()};
  [[nodiscard]] uint64_t elapsed_ticks() const noexcept { return read_ticks_end() - start; }
  [[nodiscard]] double elapsed_ns() const noexcept { return ticks_to_ns(elapsed_ticks()); }
};

}  // namespace lob

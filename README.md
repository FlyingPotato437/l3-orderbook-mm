# `l3-orderbook-mm` — Zero-Allocation C++20 L3 Order Book & Queue-Aware Market-Making Simulator

A low-latency **C++20 Level-3 (order-by-order) Limit Order Book** replaying **NASDAQ ITCH 5.0** and **Databento MBO** binary feeds with **zero hot-path heap allocations**, paired via **`nanobind`** with an event-driven, **FIFO queue-aware Avellaneda–Stoikov + Order Flow Imbalance (OFI)** market-making simulator and adverse-selection latency study.

---

## Architecture

```mermaid
flowchart LR
    A["NASDAQ ITCH 5.0 / Databento MBO<br/>(zero-copy mmap parser)"] -->|"L3Event (trivially copyable)"| B["Lock-Free SPSC Ring Buffer<br/>(alignas(64), shadow indices)"]
    B --> C["Zero-Alloc C++20 OrderBook<br/>SlabAllocator + FlatOrderMap + FlatLevelSide"]
    D["NaiveOrderBook Baseline<br/>(std::map + std::list + std::unordered_map)"] -. "100k+250k differential fuzz<br/>bit-identical BBO/L2/qty" .- C
    C --> E["nanobind (_lob_core)<br/>QueueSimBook (exact FIFO seq < quote_seq)"]
    E --> F["Multi-Level Cont-Kukanov-Stoikov OFI<br/>+ Avellaneda-Stoikov Quoter"]
    F -->|"Quotes & In-Flight Cancels<br/>(wire lag + round-trip latency)"| E
    E --> G["Adverse-Selection Markouts<br/>(+10ms to +10s) & Latency Ablation"]
```

### C++20 Engine Design Highlights
- **Fixed-point pricing**: `int64_t` in $10^{-4}$ USD ticks (`$1.0000 = 10000`) — zero floating-point rounding drift.
- **Pre-allocated memory pools (`SlabAllocator<OrderNode>`, `SlabAllocator<PriceLevel>`)**: intrusive free-list O(1) allocation/deallocation; **0 heap allocations** on the hot path after construction.
- **Open-addressed `FlatOrderMap` (`OrderId -> OrderNode*`)**: power-of-2 table with SplitMix64 mixing, linear probing, and **backward-shift deletion** (no tombstone accumulation over millions of cancels/replaces).
- **Cache-hot `FlatLevelSide`**: contiguous pre-allocated sorted array of `PriceLevel*` (`best_bid` / `best_ask` at `back()`), reverse linear scan over top-16 near-BBO levels with binary search fallback — handles real NASDAQ stub quotes (`$0.0001` to `$199,999.99`) with zero allocations.
- **Lock-free `SpscRingBuffer<L3Event>`**: `alignas(64)` separated producer/consumer atomics, acquire/release ordering, and cached shadow indices to minimize cross-core cache-line bouncing.
- **Zero-copy `mmap` feed parsers**:
  - **NASDAQ ITCH 5.0** (`S, R, H, Y, L, V, W, K, J, h, A, F, E, C, X, D, U, P, Q, B, I, N, O`) with stock locate directory (`R`) and graceful truncated-tail handling.
  - **Databento MBO** (`56`-byte little-endian `MboMsg`, `1e-9` to `1e-4` tick scaling, preserving native `ts_event` and `ts_recv`).

---

## Benchmarks & Profiling

> **Hardware Disclosure**: All local benchmarks and profiles below were measured on an **Apple M3 Pro (11 cores, 18 GB unified memory, macOS Darwin 25.0.0, Apple Clang 17.0.0 `-O3 -std=c++20 -mcpu=native`)**.
> On ARM64, `cntvct_el0` runs at a `17 ns` measured resolution; end-to-end replay histograms use amortized micro-batches of `batch_size = 64` (`0.2656 ns` per-event resolution). A ready-to-run Linux `perf stat` / `perf record` script (`scripts/profile_linux_perf.sh`) is included for x86-64/Linux servers.

### 1. Microbenchmarks (Google Benchmark `v1.9.1` — [`results/google_bench.json`](results/google_bench.json))

| Benchmark | `OrderBook` (Zero-Alloc) | `NaiveOrderBook` (`std::map+list`) | Speedup |
|---|---:|---:|---:|
| `Add` | **104.11M items/s** | 37.42M items/s | **2.78x** |
| `Cancel` | 197.14M items/s | 215.62M items/s | 0.91x |
| `Delete` | **113.66M items/s** | 34.48M items/s | **3.30x** |
| `Execute` | **223.33M items/s** | 201.86M items/s | **1.11x** |
| `Replace` | **57.22M items/s** | 19.09M items/s | **3.00x** |
| `MixedReplay` | **50.28M items/s** | 16.38M items/s | **3.07x** |
| `SPSC_PipelineThroughput` | **30.13M items/s** | — | 2-thread lock-free |

### 2. End-to-End 1,000,000-Event ITCH 5.0 Replay ([`results/cpp_benchmarks.json`](results/cpp_benchmarks.json))

| Mode | Throughput | p50 (ns) | p99 (ns) | p99.9 (ns) | p99.99 (ns) | Hot-Path Heap Allocs |
|---|---:|---:|---:|---:|---:|---:|
| **`OrderBook` (zero-alloc)** | **21.94M msgs/s** | **44.3** | **70.3** | **86.6** | **262.0** | **0** |
| `NaiveOrderBook` (`std::map+list`) | 12.15M msgs/s | 78.8 | 127.0 | 167.3 | 5,545.6 | 1,112,968 |
| **2-Thread SPSC Pipeline** | **20.99M msgs/s** | **43.6** | **68.6** | **82.7** | **285.8** | **0** |

![C++ Latency & Throughput Benchmark](results/cpp_latency_benchmark.png)

### 3. Live NASDAQ Production ITCH 5.0 Verification ([`results/nasdaq_itch_validation.json`](results/nasdaq_itch_validation.json))
Replayed the first ~26.1 MB uncompressed prefix of official NASDAQ [`01302019.NASDAQ_ITCH50.gz`](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/01302019.NASDAQ_ITCH50.gz):
- **Total frames decoded**: **900,326** (`680,522` L3 book events, `8,713` stock directory `R` records, `0` unknown types, **`0` parse errors**, graceful 21-byte truncated-tail handling).
- **Busiest symbol (`stock_locate = 6836`, `38,129` events, `0` rejected)**:
  - `OrderBook`: **60.62M msgs/s**, p50 **15.6 ns**, p99 **24.1 ns**, **0 heap allocations**
  - `NaiveOrderBook`: **23.30M msgs/s**, p50 **41.3 ns**, p99 **72.9 ns**, **31,009 heap allocations** (**2.60x faster**, **3.03x lower p99**)

### 4. CPU Flamegraphs (`/usr/bin/sample`)
Captured directly via macOS `/usr/bin/sample` over 4-second runs of `bench_replay`:
- [`results/flamegraph_naive.svg`](results/flamegraph_naive.svg): **430 samples** inside `NaiveOrderBook::apply` hit heap allocator / `std::_Rb_tree` / `std::list` node allocation paths (`operator new`, `malloc`, `free`).
- [`results/flamegraph_zero_alloc.svg`](results/flamegraph_zero_alloc.svg): **0 allocator samples** inside `OrderBook::apply` — flat slab and array access only.

---

## Microstructure & Adverse-Selection Study (`nanobind` + Queue-Aware Simulator)

[`QueueSimBook`](cpp/bindings/py_lob.cpp) wraps C++ `lob::OrderBook` and models virtual resting strategy orders with **exact L3 FIFO queue priority**:
- Orders resting before arrival (`node->seq < quote_seq`) must clear via cancels/executions before our quote becomes fillable.
- Cancels *behind* our quote (`node->seq > quote_seq`) do **not** advance our queue position.
- Actions incur explicit feed wire lag (`ts_recv - ts_event`, 50 µs mean) plus configurable round-trip decision latency (`0 ms → 0.5 ms → 2 ms → 10 ms → 50 ms`). **Cancel-in-flight quotes remain live on the exchange and suffer adverse pick-off until the cancel lands.**

### Verified Study Results ([`results/mm_study_results.json`](results/mm_study_results.json))
Mean across **8 held-out seeds × 3 strategies × 5 latencies (120 simulations, 300,000 events per run)**:

| Strategy | RT Latency | Fills | PnL ($) | Ann. Sharpe | Inv RMS (lots) | Spread Cap (bps) | +100ms Markout | +1s Markout | +10s Markout |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **Naive Symmetric** | 0 ms | 751.5 | $29.53 | 129.3 | 34.86 | 0.36 | +0.30 | +1.06 | +4.74 |
| **Avellaneda–Stoikov** | 0 ms | 1,086.9 | $804.77 | **1,514.7** | **4.77** | 0.33 | +0.39 | +2.11 | +8.74 |
| **OFI + AS (queue-aware)** | 0 ms | 348.2 | **$1,483.95** | 1,489.3 | 6.39 | 0.35 | +0.39 | **+2.87** | **+10.82** |
| **OFI + AS** | 0.5 ms | 308.4 | $1,413.43 | 1,450.0 | 6.03 | 0.35 | +0.47 | +2.76 | +12.81 |
| **OFI + AS** | 2.0 ms | 344.0 | $726.09 | 912.5 | 6.62 | 0.35 | +0.18 | +2.05 | +9.98 |
| **OFI + AS** | 10.0 ms | 247.4 | -$1,614.01 | -1,241.0 | 7.74 | 0.33 | **-0.10** | **-0.78** | **-1.55** |
| **OFI + AS** | 50.0 ms | 84.2 | -$1,698.42 | -1,376.5 | 7.05 | 0.32 | **-0.73** | **-5.21** | **-26.07** |

**Key Findings & Honest Caveats**:
1. **Latency crossover**: The OFI alpha edge (`PnL(OFI+AS) - PnL(AS)`) decays from **+$679** at 0 ms to **+$142** at 2 ms and crosses zero at **~3.5 ms** (-$591 at 10 ms). Total PnL for `OFI+AS` crosses zero at **~4.5 ms**, and `+100ms` markout turns negative at **~7.1 ms**.
2. **Queue positioning vs Naive MM**: Naive quoting holds **~7x higher inventory RMS** (`34.9` vs `4.8–6.4` lots) and near-zero PnL (`$29.53`, std `$6.7k`) even at 0 ms; `OFI+AS` joins closer to the front of the FIFO queue on arrival (`1,480` sh ahead vs `5,973` sh for plain AS and `8,076` sh for Naive).
3. **Methodology notes**: Short ~50 s simulated horizon per 300k-event run creates large seed-to-seed PnL variance on Naive MM; large positive `+10s` markouts at 0 ms reflect the synthetic feed's mean-reverting fair-value drift after informed sweeps.

![Adverse-Selection Markout Curves](results/markout_curves.png)
![Latency-Decay Ablation](results/latency_decay_ablation.png)

---

## Reproducing Everything

```bash
# 1. Setup Python 3.12 virtualenv
uv venv --python 3.12 .venv
uv pip install --python .venv/bin/python nanobind numpy scipy pandas matplotlib pytest

# 2. Build C++20 engine, tests, benchmarks & nanobind bindings
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPython_EXECUTABLE=.venv/bin/python
cmake --build build -j8

# 3. Run all 35 C++ tests (incl. zero-heap-alloc proof & 250k differential fuzz)
ctest --test-dir build --output-on-failure

# 4. Run all 16 Python bindings & FIFO queue priority tests
PYTHONPATH=python .venv/bin/pytest python/tests -v

# 5. Run Google Benchmark + 1M-event ITCH replay benchmark
./build/cpp/benchmarks/bench_google --benchmark_out=results/google_bench.json --benchmark_out_format=json
./build/cpp/benchmarks/bench_replay --generate-events 1000000 --mode all --out results/cpp_benchmarks.json

# 6. Validate against real NASDAQ ITCH 5.0 (first ~10 MB gzipped slice)
bash scripts/download_nasdaq_itch.sh
./build/cpp/benchmarks/bench_replay --feed data/nasdaq_01302019_slice.itch --locate 6836 --mode all --out results/nasdaq_itch_validation.json

# 7. Run Queue-Aware Avellaneda-Stoikov + OFI simulation study & plots
PYTHONPATH=python .venv/bin/python -m lob_mm.run_study

# 8. Linux perf cache-miss profiling & flamegraphs (on Linux servers)
bash scripts/profile_linux_perf.sh
```

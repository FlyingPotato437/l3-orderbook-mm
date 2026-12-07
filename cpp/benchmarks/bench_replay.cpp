#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sys/resource.h>
#include <thread>

#include "lob/feed_generator.hpp"
#include "lob/latency_histogram.hpp"
#include "lob/naive_order_book.hpp"
#include "lob/order_book.hpp"
#include "lob/spsc_ring_buffer.hpp"

using namespace lob;
using Clock = std::chrono::steady_clock;
thread_local uint64_t* allocations = nullptr;

static void* allocate(size_t size, size_t alignment = 0) {
  void* ptr = nullptr;
  size = std::max(size, size_t{1});
  if (alignment) {
    if (posix_memalign(&ptr, alignment, size)) throw std::bad_alloc();
  } else {
    ptr = std::malloc(size);
    if (!ptr) throw std::bad_alloc();
  }
  if (allocations) ++*allocations;
  return ptr;
}
void* operator new(size_t n) { return allocate(n); }
void* operator new[](size_t n) { return allocate(n); }
void* operator new(size_t n, std::align_val_t a) { return allocate(n, size_t(a)); }
void* operator new[](size_t n, std::align_val_t a) { return allocate(n, size_t(a)); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { std::free(p); }

struct Options {
  std::string feed, mode = "all", out;
  size_t events = 1000000, seconds = 0, batch = 64;
  size_t locate = 0;
  bool explicit_locate = false;
};

static size_t number(std::string_view value) {
  size_t result;
  auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (error != std::errc{} || end != value.data() + value.size())
    throw std::runtime_error("Invalid integer: " + std::string(value));
  return result;
}

static Options options(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; ++i) {
    const std::string_view key = argv[i];
    if (++i == argc) throw std::runtime_error("Missing value for " + std::string(key));
    const std::string value = argv[i];
    if (key == "--feed") opt.feed = value;
    else if (key == "--mode") opt.mode = value;
    else if (key == "--out") opt.out = value;
    else if (key == "--generate-events") opt.events = number(value);
    else if (key == "--duration-sec") opt.seconds = number(value);
    else if (key == "--batch-size") opt.batch = number(value);
    else if (key == "--locate") { opt.locate = number(value); opt.explicit_locate = true; }
    else throw std::runtime_error("Unknown flag: " + std::string(key));
  }
  if (!opt.events || !opt.batch || opt.batch > UINT32_MAX || opt.locate > UINT16_MAX ||
      (opt.mode != "all" && opt.mode != "naive" && opt.mode != "zero_alloc" && opt.mode != "spsc"))
    throw std::runtime_error("Invalid benchmark options");
  return opt;
}

struct Feed {
  MappedFile mapped;
  bool mbo;
  size_t file_bytes;
  explicit Feed(const std::string& path)
      : mapped(path), mbo(path.ends_with(".mbo")), file_bytes(mapped.size()) {}
  template<class Emit>
  ItchStats parse(Emit emit, Itch50Parser& parser) const {
    if (!mbo) return parser.parse(mapped.data(), mapped.size(), emit);
    const auto stats = MboParser().parse(mapped.data(), mapped.size(), emit);
    return {.frames = stats.records, .events = stats.events, .unknown = stats.unknown_actions,
            .parse_errors = stats.bad_records, .bytes_consumed = stats.bytes_consumed,
            .truncated_tail = stats.truncated_tail, .truncated_bytes = stats.truncated_bytes};
  }
};

using Counts = std::array<size_t, 65536>;
template<class Book>
class Books {
 public:
  explicit Books(const Counts& counts) : books_(counts.size()) {
    for (size_t i = 0; i < counts.size(); ++i) {
      if (!counts[i]) continue;
      if constexpr (std::is_same_v<Book, OrderBook>) {
        const auto capacity = counts[i];
        books_[i] = std::make_unique<Book>(BookConfig{capacity, capacity, capacity, capacity});
      } else {
        books_[i] = std::make_unique<Book>();
      }
      active_.push_back(books_[i].get());
    }
  }
  void clear() { for (auto* book : active_) book->clear(); }
  bool apply(const L3Event& event) { return books_[event.stock_locate]->apply(event); }

 private:
  std::vector<std::unique_ptr<Book>> books_;
  std::vector<Book*> active_;
};

template<class Book>
[[gnu::noinline]] static size_t apply_batch(Books<Book>& books, const L3Event* events, size_t count) {
  size_t rejected = 0;
  for (size_t i = 0; i < count; ++i) rejected += !books.apply(events[i]);
  return rejected;
}

template<class Book>
static void measure(std::ostream& out, const char* name, const Feed& feed,
                    const Options& opt, const Counts& counts, const std::vector<L3Event>& events,
                    bool pipeline) {
  Books<Book> books(counts);
  LatencyHistogram histogram;
  SpscRingBuffer<L3Event> ring(8192);
  std::vector<L3Event> buffer(opt.batch);
  Itch50Parser parser;
  uint64_t news = 0, messages = 0, rejected = 0, passes = 0;
  double elapsed = 0;
  const auto start = Clock::now();
  auto apply = [&](const L3Event* batch, size_t count) {
    allocations = &news;
    const auto tick = read_ticks_end();
    const auto failures = apply_batch(books, batch, count);
    const auto end = read_ticks_end();
    allocations = nullptr;
    histogram.record(end - tick, static_cast<uint32_t>(count));
    rejected += failures;
    messages += count;
  };
  do {
    if (passes) books.clear();
    const auto begin = Clock::now();
    if (pipeline) {
      std::thread producer([&] {
        feed.parse([&](const L3Event& event) {
          if (opt.locate && opt.locate != event.stock_locate) return;
          while (!ring.try_push(event)) {}
        }, parser);
      });
      for (size_t offset = 0; offset < events.size();) {
        const auto count = std::min(opt.batch, events.size() - offset);
        for (size_t i = 0; i < count; ++i) while (!ring.try_pop(buffer[i])) {}
        apply(buffer.data(), count);
        offset += count;
      }
      producer.join();
    } else {
      for (size_t offset = 0; offset < events.size(); offset += opt.batch)
        apply(events.data() + offset, std::min(opt.batch, events.size() - offset));
    }
    elapsed += std::chrono::duration<double>(Clock::now() - begin).count();
    ++passes;
  } while (std::chrono::duration<double>(Clock::now() - start).count() < opt.seconds);

  const auto latency = histogram.summarize();
  struct rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage)) throw std::runtime_error("getrusage failed");
  const uint64_t rss = usage.ru_maxrss
#ifndef __APPLE__
      * 1024ULL
#endif
      ;
  out << '"' << name << "\":{\"messages\":" << messages
      << ",\"passes\":" << passes << ",\"rejected_events\":" << rejected
      << ",\"seconds\":" << elapsed << ",\"msgs_per_sec\":" << messages / elapsed
      << ",\"allocations\":" << news << ",\"process_peak_rss_bytes\":" << rss
      << ",\"latency_samples\":" << latency.count << ",\"dropped_samples\":" << latency.dropped
      << ",\"latency_ns\":{\"min\":" << latency.min << ",\"p50\":" << latency.p50
      << ",\"p90\":" << latency.p90 << ",\"p99\":" << latency.p99
      << ",\"p99.9\":" << latency.p999 << ",\"p99.99\":" << latency.p9999
      << ",\"max\":" << latency.max << ",\"mean\":" << latency.mean << "}}";
}

int main(int argc, char** argv) try {
  auto opt = options(argc, argv);
  const bool synthetic = opt.feed.empty();
  if (synthetic) {
    opt.feed = "data/bench_1m.itch";
    std::filesystem::create_directories("data");
    Itch50Writer writer;
    writer.write_session(FeedGenerator(GeneratorConfig{.num_events = opt.events}).generate(), 1, "SYNTH");
    write_file(opt.feed, writer.buf);
  }
  const Feed feed(opt.feed);
  Itch50Parser parser;
  Counts counts{};
  auto stats = feed.parse([&](const L3Event& event) { ++counts[event.stock_locate]; }, parser);
  if (!opt.explicit_locate && !synthetic)
    opt.locate = std::max_element(counts.begin(), counts.end()) - counts.begin();
  std::vector<L3Event> events;
  if (opt.locate) {
    const auto selected = counts[opt.locate];
    counts.fill(0);
    counts[opt.locate] = selected;
    events.reserve(selected);
  } else {
    events.reserve(stats.events);
  }
  feed.parse([&](const L3Event& event) {
    if (!opt.locate || event.stock_locate == opt.locate) events.push_back(event);
  }, parser);
  if (events.empty()) throw std::runtime_error("No replayable events for requested locate");
  (void)ns_per_tick();

  std::ofstream file;
  if (!opt.out.empty()) {
    file.open(opt.out);
    if (!file) throw std::runtime_error("Cannot open output: " + opt.out);
  }
  std::ostream& out = opt.out.empty() ? std::cout : file;
  const auto resolution = tick_resolution_ns();
  out << "{\"synthetic\":" << std::boolalpha << synthetic
      << ",\"format\":\"" << (feed.mbo ? "mbo" : "itch50") << "\""
      << ",\"batch_size\":" << opt.batch << ",\"tick_resolution_ns\":" << resolution
      << ",\"full_batch_resolution_ns\":" << resolution / opt.batch
      << ",\"locate\":" << opt.locate << ",\"file_bytes\":" << feed.file_bytes
      << ",\"frames\":" << stats.frames << ",\"events\":" << stats.events
      << ",\"selected_events\":" << events.size() << ",\"unknown\":" << stats.unknown
      << ",\"parse_errors\":" << stats.parse_errors << ",\"bytes_consumed\":" << stats.bytes_consumed
      << ",\"truncated_tail\":" << stats.truncated_tail
      << ",\"truncated_bytes\":" << stats.truncated_bytes << ",\"type_counts\":{";
  const std::string_view types = "RAFECXDUP";
  for (size_t i = 0; i < types.size(); ++i)
    out << (i ? ",\"" : "\"") << types[i] << "\":" << stats.count(types[i]);
  out << "},\"modes\":{";
  if (opt.mode == "all" || opt.mode == "zero_alloc")
    measure<OrderBook>(out, "zero_alloc", feed, opt, counts, events, false);
  if (opt.mode == "all") out << ',';
  if (opt.mode == "all" || opt.mode == "naive")
    measure<NaiveOrderBook>(out, "naive", feed, opt, counts, events, false);
  if (opt.mode == "all") out << ',';
  if (opt.mode == "all" || opt.mode == "spsc")
    measure<OrderBook>(out, "spsc", feed, opt, counts, events, true);
  out << "}}\n";
  out.flush();
  if (!out) throw std::runtime_error("Cannot write benchmark output");
  return stats.parse_errors ? 1 : 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}

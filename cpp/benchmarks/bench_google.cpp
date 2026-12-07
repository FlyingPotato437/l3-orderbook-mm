#include <benchmark/benchmark.h>
#include <thread>

#include "lob/feed_generator.hpp"
#include "lob/naive_order_book.hpp"
#include "lob/order_book.hpp"
#include "lob/spsc_ring_buffer.hpp"

using namespace lob;

template<class Book, EventType Type>
static void Mutation(benchmark::State& state) {
  constexpr size_t count = 256;
  auto book = [] {
    if constexpr (std::is_same_v<Book, OrderBook>) return Book(BookConfig{count, 16, count * 2, 16});
    else return Book();
  }();
  for (auto iteration : state) {
    (void)iteration;
    state.PauseTiming();
    book.clear();
    if constexpr (Type != EventType::Add) {
      for (size_t id = 1; id <= count; ++id) book.add_order(id, Side::Bid, 10000, 10);
    }
    state.ResumeTiming();
    for (size_t id = 1; id <= count; ++id) {
      L3Event event{.order_id = id, .new_order_id = id + count, .price = 10000,
                    .qty = 2, .type = Type};
      benchmark::DoNotOptimize(book.apply(event));
    }
  }
  state.SetItemsProcessed(state.iterations() * count);
}

static const auto& mixed_events() {
  static const auto events = [] {
    Itch50Writer writer;
    writer.write_session(FeedGenerator().generate(), 1, "SYNTH");
    std::vector<L3Event> decoded;
    Itch50Parser().parse(writer.buf.data(), writer.buf.size(),
                        [&](const L3Event& event) { decoded.push_back(event); });
    return decoded;
  }();
  return events;
}

template<class Book>
static void MixedReplay(benchmark::State& state) {
  Book book;
  const auto& events = mixed_events();
  for (auto iteration : state) {
    (void)iteration;
    state.PauseTiming();
    book.clear();
    state.ResumeTiming();
    for (const auto& event : events) benchmark::DoNotOptimize(book.apply(event));
  }
  state.SetItemsProcessed(state.iterations() * events.size());
}

static void SPSC_PipelineThroughput(benchmark::State& state) {
  const auto& events = mixed_events();
  SpscRingBuffer<L3Event> ring(4096);
  OrderBook book;
  for (auto iteration : state) {
    (void)iteration;
    book.clear();
    std::thread producer([&] {
      for (const auto& event : events) while (!ring.try_push(event)) {}
    });
    for (size_t i = 0; i < events.size(); ++i) {
      L3Event event;
      while (!ring.try_pop(event)) {}
      benchmark::DoNotOptimize(book.apply(event));
    }
    producer.join();
  }
  state.SetItemsProcessed(state.iterations() * events.size());
}

#define REGISTER(Book, Op) BENCHMARK_TEMPLATE(Mutation, Book, EventType::Op)->Name(#Book "/" #Op)
#define REGISTER_BOOK(Book) \
  REGISTER(Book, Add); REGISTER(Book, Cancel); REGISTER(Book, Delete); \
  REGISTER(Book, Execute); REGISTER(Book, Replace); BENCHMARK_TEMPLATE(MixedReplay, Book)
REGISTER_BOOK(OrderBook);
REGISTER_BOOK(NaiveOrderBook);
BENCHMARK(SPSC_PipelineThroughput)->UseRealTime();

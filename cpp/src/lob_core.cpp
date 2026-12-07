// lob_core: header-mostly library. This TU compiles every public header (catching ODR/
// self-containment problems), instantiates the common templates, and exports a version string.
#include "lob/databento_mbo_parser.hpp"
#include "lob/feed_generator.hpp"
#include "lob/flat_order_map.hpp"
#include "lob/itch50_parser.hpp"
#include "lob/latency_histogram.hpp"
#include "lob/naive_order_book.hpp"
#include "lob/order_book.hpp"
#include "lob/slab_allocator.hpp"
#include "lob/spsc_ring_buffer.hpp"
#include "lob/timing.hpp"
#include "lob/types.hpp"

namespace lob {
template class SlabAllocator<OrderNode>;
template class SlabAllocator<PriceLevel>;
template class SpscRingBuffer<L3Event>;

const char* core_version() noexcept { return "lob_core 1.0"; }
}  // namespace lob

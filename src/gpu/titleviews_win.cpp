#include "larp/gpu/heapfeed.h"
#include "larp/gpu/titleviews.h"

namespace larp::gpu::titleviews {

void install() {
  heapfeed::HeapfeedHooks h = heapfeed::heapfeed_hooks();
  h.titleviews_shown = [](usize at, usize len) { return shown(at, len); };
  heapfeed::set_heapfeed_hooks(h);
}

}  // namespace larp::gpu::titleviews

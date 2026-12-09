// made.rs's line and the hooks it fills: Windows-only, as heaps, allocators
// and texheap are.
#include "larp/core/log.h"
#include "larp/gpu/allocators.h"
#include "larp/gpu/heaps.h"
#include "larp/gpu/made.h"
#include "larp/gpu/texheap.h"

namespace larp::gpu::made {

void log(f64 frames) { log_text(Level::Debug, "larp_gpu::made", detail::take_line(frames, heaps::counts())); }

void install() {
  heaps::HeapsHooks h = heaps::heaps_hooks();
  h.made_at = &at;
  heaps::set_heaps_hooks(h);

  allocators::AllocatorsHooks a = allocators::allocators_hooks();
  a.made_at = &at;
  allocators::set_allocators_hooks(a);

  texheap::TexheapHooks t = texheap::texheap_hooks();
  t.made_at = &at;
  texheap::set_texheap_hooks(t);
}

}  // namespace larp::gpu::made

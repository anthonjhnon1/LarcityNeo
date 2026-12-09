#include "larp/gpu/list.h"
#include "larp/gpu/rootsize.h"

namespace larp::gpu::rootsize {

void install() {
  list::ListHooks h = list::list_hooks();
  h.rootsize_bound = [](bool compute, bool uav, u32 slot, u64 address) { return bound(compute, uav, slot, address); };
  list::set_list_hooks(h);
}

}  // namespace larp::gpu::rootsize

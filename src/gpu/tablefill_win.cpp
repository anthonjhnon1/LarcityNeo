#include "larp/gpu/descriptor.h"
#include "larp/gpu/tablefill.h"

namespace larp::gpu::tablefill {

void install() {
  descriptor::DescriptorHooks h = descriptor::descriptor_hooks();
  h.tablefill_written = [](u64 dst, u64 len) { written(dst, len); };
  descriptor::set_descriptor_hooks(h);
}

}  // namespace larp::gpu::tablefill

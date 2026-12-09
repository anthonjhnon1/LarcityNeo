#include "larp/gpu/fillclose.h"

#include <mutex>

#include "larp/gpu/regions.h"

namespace larp::gpu::fillclose {

namespace {

std::mutex g_hooks_mu;
FillcloseHooks g_hooks;

}  // namespace

void set_fillclose_hooks(const FillcloseHooks& hooks) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = hooks;
}

bool AtClose::hold(usize dst, usize src, usize len, list::StepFrom from) {
  if (from != list::StepFrom::FillTable) return false;
  if (!regions::in_execute_read(src, len)) return false;
  fills_.emplace_back(dst, src, len);
  return true;
}

void AtClose::run(bool closed) {
  (void)closed;
  if (fills_.empty()) return;
  FillcloseHooks h;
  {
    const std::lock_guard lock(g_hooks_mu);
    h = g_hooks;
  }
  for (const auto& [dst, src, len] : fills_) {
    // `dst` is `len` bytes of the list's scratch memory, which it holds until
    // its reset.
    if (h.host_copy_mapped != nullptr) h.host_copy_mapped(reinterpret_cast<u8*>(dst), reinterpret_cast<const u8*>(src), len);
  }
  fills_.clear();
}

void AtClose::reuse() noexcept {
  if (fills_.capacity() * sizeof(fills_[0]) > kKeepBytes) {
    fills_ = {};
  } else {
    fills_.clear();
  }
}

}  // namespace larp::gpu::fillclose

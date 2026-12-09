#include "larp/gpu/rootsize.h"

#include <array>
#include <atomic>

#include "larp/gpu/frame.h"

namespace larp::gpu::rootsize {

namespace {

std::atomic<bool> g_hooked{false};

// What the setters of each kind (graphics, compute) last stored on this
// thread and no bind has taken yet; address 0 for none.
struct Set {
  u64 address = 0;
  u64 size = 0;
  u64 frame = 0;
};
thread_local std::array<Set, 2> t_set{};

}  // namespace

void hooked() noexcept { g_hooked.store(true, std::memory_order_relaxed); }

void learned(bool compute, u64 address, u64 size) noexcept {
  if (address == 0) return;
  t_set[compute ? 1 : 0] = Set{address, size, frame::current()};
}

std::optional<u64> bound(bool compute, bool uav, u32 slot, u64 address) noexcept {
  (void)slot;
  if (!g_hooked.load(std::memory_order_relaxed)) return std::nullopt;
  if (uav || address == 0) return std::nullopt;
  Set& entry = t_set[compute ? 1 : 0];
  const u64 now = frame::current();
  const u64 since = now > entry.frame ? now - entry.frame : 0;
  if (entry.address != address || since > 1) return std::nullopt;
  const u64 size = entry.size;
  entry = Set{};
  if (size == 0) return std::nullopt;
  return size;
}

namespace detail {

void reset() noexcept {
  g_hooked.store(false, std::memory_order_relaxed);
  t_set = {};
}

}  // namespace detail

}  // namespace larp::gpu::rootsize

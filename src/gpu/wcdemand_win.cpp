#include "larp/gpu/wcdemand.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <iterator>
#include <map>
#include <mutex>

#include "larp/core/log.h"
#include "larp/gpu/queue.h"
#include "larp/gpu/regions.h"

namespace larp::gpu::wcdemand {
namespace {

// The title's allocator object for the heap, 0 until `arm`.
std::atomic<usize> g_allocator{0};
// The heap's reservation and the protection its pages are committed with,
// zeros until `reserved`.
std::atomic<usize> g_range[2]{};
std::atomic<u32> g_protect{0};
// Live allocations by address: their lengths.
std::mutex g_live_mu;
std::map<usize, usize> g_live;
// Bytes committed now and at most, pages committed by the handler, and
// commits the host refused; then, since `figures` last took them, the
// commits of `allocated`, nanoseconds in them, the decommits of `freeing`
// and nanoseconds in them.
std::atomic<u64> g_counts[8]{};
constexpr usize kCommits = 4;
constexpr usize kCommitNs = 5;
constexpr usize kDecommits = 6;
constexpr usize kDecommitNs = 7;
// Frames presented when `figures` last took the per-frame counts.
std::atomic<u64> g_figures_frame{0};

bool in_range(usize at) noexcept {
  const usize base = g_range[0].load(std::memory_order_relaxed);
  return base != 0 && base <= at && at < g_range[1].load(std::memory_order_relaxed);
}

u64 nanos_since(std::chrono::steady_clock::time_point started) noexcept {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
}

void fetch_max(std::atomic<u64>& a, u64 v) noexcept {
  u64 seen = a.load(std::memory_order_relaxed);
  while (seen < v && !a.compare_exchange_weak(seen, v, std::memory_order_relaxed)) {
  }
}

// An access of the heap outside a live allocation: its page committed and
// the instruction run again.
LONG CALLBACK outside(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD& r = *info->ExceptionRecord;
  if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  const usize what = r.ExceptionInformation[0];
  const usize at = r.ExceptionInformation[1];
  if (what > 1 || !in_range(at)) return EXCEPTION_CONTINUE_SEARCH;
  const usize page = at & ~(kPage - 1);
  // A page of the heap's reservation. No lock is taken: a free giving the
  // same page back at this moment leaves it to fault once more.
  if (VirtualAlloc(reinterpret_cast<void*>(page), kPage, MEM_COMMIT, g_protect.load(std::memory_order_relaxed)) ==
      nullptr)
    return EXCEPTION_CONTINUE_SEARCH;
  if (g_counts[2].fetch_add(1, std::memory_order_relaxed) < 8) {
    const void* const address = reinterpret_cast<const void*>(at);
    const void* const code = r.ExceptionAddress;
    const bool write = what == 1;
    LARP_LOG(Warn, "gpu", "write-combined heap: an access outside a live allocation, its page committed",
             LARP_KV(address), LARP_KV(code), LARP_KV(write));
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

// Installs the handler, once.
void install() noexcept {
  static std::once_flag once;
  std::call_once(once, [] { AddVectoredExceptionHandler(1, &outside); });
}

}  // namespace

void arm(usize allocator) noexcept { g_allocator.store(allocator, std::memory_order_relaxed); }

bool on_demand(u32 kind, u64 flags, u32 protect) noexcept {
  return g_allocator.load(std::memory_order_relaxed) != 0 && regions::is_wc_heap(kind, flags, protect);
}

void reserved(usize base, usize len, u32 protect) noexcept {
  g_protect.store(protect, std::memory_order_relaxed);
  g_range[1].store(base + len, std::memory_order_relaxed);
  g_range[0].store(base, std::memory_order_relaxed);
  install();
}

void allocated(usize allocator, usize at, usize len) {
  if (at == 0 || allocator != g_allocator.load(std::memory_order_relaxed) || !in_range(at)) return;
  if (len == 0) len = 1;
  const auto [from, to] = detail::commit_span(at, len);
  const std::lock_guard lock(g_live_mu);
  g_live[at] = len;
  const auto started = std::chrono::steady_clock::now();
  // Pages of the heap's reservation; committing a committed page leaves it
  // as it is.
  void* const done =
      VirtualAlloc(reinterpret_cast<void*>(from), to - from, MEM_COMMIT, g_protect.load(std::memory_order_relaxed));
  g_counts[kCommitNs].fetch_add(nanos_since(started), std::memory_order_relaxed);
  g_counts[kCommits].fetch_add(1, std::memory_order_relaxed);
  if (done == nullptr) {
    const u32 error = GetLastError();
    g_counts[3].fetch_add(1, std::memory_order_relaxed);
    const void* const address = reinterpret_cast<const void*>(at);
    LARP_LOG(Error, "gpu", "write-combined heap: an allocation's pages could not be committed", LARP_KV(address),
             LARP_KV(len), LARP_KV(error));
    return;
  }
  const u64 now = g_counts[0].fetch_add(to - from, std::memory_order_relaxed) + (to - from);
  fetch_max(g_counts[1], now);
}

void freeing(usize allocator, usize at) {
  if (at == 0 || allocator != g_allocator.load(std::memory_order_relaxed) || !in_range(at)) return;
  const std::lock_guard lock(g_live_mu);
  const auto found = g_live.find(at);
  if (found == g_live.end()) return;
  const usize len = found->second;
  g_live.erase(found);
  const auto next = g_live.lower_bound(at);
  const usize below = next == g_live.begin() ? 0 : std::prev(next)->first + std::prev(next)->second;
  const usize above = next == g_live.end() ? ~usize{0} : next->first;
  const auto [from, to] = detail::free_span(at, len, below, above);
  // What the commit counted and this does not give back stays counted with
  // the neighbours that share it: the figure is pages, not bytes asked for,
  // and a page two allocations share was counted by each.
  const auto [counted_from, counted_to] = detail::commit_span(at, len);
  g_counts[0].fetch_sub(counted_to - counted_from, std::memory_order_relaxed);
  if (from < to) {
    const auto started = std::chrono::steady_clock::now();
    // Whole pages of the heap's reservation that no live allocation reaches;
    // the allocator has not freed the range yet, so none is handed it
    // meanwhile.
    VirtualFree(reinterpret_cast<void*>(from), to - from, MEM_DECOMMIT);
    g_counts[kDecommitNs].fetch_add(nanos_since(started), std::memory_order_relaxed);
    g_counts[kDecommits].fetch_add(1, std::memory_order_relaxed);
  }
}

bool figures(hostmem::WcDemand* out) noexcept {
  if (g_range[0].load(std::memory_order_relaxed) == 0) return false;
  const u64 now = queue::presented();
  const u64 last = g_figures_frame.exchange(now, std::memory_order_relaxed);
  const f64 frames = static_cast<f64>(now > last ? now - last : 1);
  constexpr usize kPerFrame[4] = {kCommits, kCommitNs, kDecommits, kDecommitNs};
  for (usize i = 0; i < 4; ++i) {
    const f64 n = static_cast<f64>(g_counts[kPerFrame[i]].exchange(0, std::memory_order_relaxed)) / frames;
    out->a_frame[i] = kPerFrame[i] == kCommitNs || kPerFrame[i] == kDecommitNs ? n / 1e6 : n;
  }
  for (usize i = 0; i < 4; ++i) out->counts[i] = g_counts[i].load(std::memory_order_relaxed);
  return true;
}

namespace detail {

void reset() noexcept {
  g_allocator.store(0, std::memory_order_relaxed);
  g_range[0].store(0, std::memory_order_relaxed);
  g_range[1].store(0, std::memory_order_relaxed);
  g_protect.store(0, std::memory_order_relaxed);
  {
    const std::lock_guard lock(g_live_mu);
    g_live.clear();
  }
  for (auto& c : g_counts) c.store(0, std::memory_order_relaxed);
  g_figures_frame.store(0, std::memory_order_relaxed);
}

}  // namespace detail

}  // namespace larp::gpu::wcdemand

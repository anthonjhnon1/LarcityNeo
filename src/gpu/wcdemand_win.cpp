#include <windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/gpu/queue.h"
#include "larp/gpu/regions.h"
#include "larp/gpu/wcdemand.h"

namespace larp::gpu::wcdemand {
namespace {

using namespace detail;
using SteadyClock = std::chrono::steady_clock;

constexpr auto kRelaxed = std::memory_order_relaxed;

// The title's allocator object for the heap, 0 until arm.
std::atomic<usize> g_allocator{0};
// The heap's reservation and the protection its pages are committed with,
// zeros until reserved.
std::atomic<usize> g_range[2]{};
std::atomic<usize> g_protect{0};
// Live allocations by address: their lengths.
std::mutex g_live_lock;
std::map<usize, usize> g_live;
// Bytes committed now and at most, pages committed by the handler, and
// commits the host refused; then, since figures last took them, the commits
// of allocated, nanoseconds in them, the decommits of freeing and
// nanoseconds in them (each under the live allocations' lock, in every
// build).
std::atomic<u64> g_counts[8]{};
constexpr usize kNow = 0, kMost = 1, kOutside = 2, kRefused = 3;
constexpr usize kCommits = 4, kCommitNs = 5, kDecommits = 6, kDecommitNs = 7;
// Frames presented when figures last took the per-frame counts.
std::atomic<u64> g_figures_frame{0};

bool in_range(usize at) noexcept {
  const usize base = g_range[0].load(kRelaxed);
  return base != 0 && base <= at && at < g_range[1].load(kRelaxed);
}

u64 nanos_since(SteadyClock::time_point started) noexcept {
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - started).count());
}

void count_max(u64 now) noexcept {
  u64 most = g_counts[kMost].load(kRelaxed);
  while (most < now && !g_counts[kMost].compare_exchange_weak(most, now, kRelaxed)) {
  }
}

// An access of the heap outside a live allocation: its page is committed and
// the instruction runs again.
LONG CALLBACK outside(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD& r = *info->ExceptionRecord;
  if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  const ULONG_PTR what = r.ExceptionInformation[0];
  const usize at = static_cast<usize>(r.ExceptionInformation[1]);
  if (what > 1 || !in_range(at)) return EXCEPTION_CONTINUE_SEARCH;
  // A page of the heap's reservation. No lock is taken: a free giving the
  // same page back at this moment leaves it to fault once more.
  if (VirtualAlloc(reinterpret_cast<void*>(page_down(at)), kPage, MEM_COMMIT,
                   static_cast<DWORD>(g_protect.load(kRelaxed))) == nullptr)
    return EXCEPTION_CONTINUE_SEARCH;
  if (g_counts[kOutside].fetch_add(1, kRelaxed) < 8)
    LARP_LOG(Warn, "larp_gpu::wcdemand", "write-combined heap: an access outside a live allocation, its page committed",
             log_arg("at", reinterpret_cast<const void*>(at)), log_arg("code", r.ExceptionAddress),
             log_arg("write", what == 1));
  return EXCEPTION_CONTINUE_EXECUTION;
}

// Installs the handler for an access of the heap outside a live allocation,
// once.
void install_handler() {
  static std::once_flag once;
  std::call_once(once, [] { AddVectoredExceptionHandler(1, &outside); });
}

}  // namespace

void arm(usize allocator) noexcept { g_allocator.store(allocator, kRelaxed); }

bool on_demand(u32 kind, u64 flags, u32 protect) noexcept {
  return g_allocator.load(kRelaxed) != 0 && regions::is_wc_heap(kind, flags, protect);
}

void reserved(usize base, usize len, u32 protect) {
  g_protect.store(protect, kRelaxed);
  g_range[1].store(base + len, kRelaxed);
  g_range[0].store(base, kRelaxed);
  install_handler();
  log_text(Level::Info, "larp_gpu::wcdemand",
           std::format("write-combined heap reserved at {:#x}+{:#x}, committed as the title allocates (C++ wcdemand)",
                       base, len));
}

void allocated(usize allocator, usize at, usize len) {
  if (at == 0 || allocator != g_allocator.load(kRelaxed) || !in_range(at)) return;
  if (len == 0) len = 1;
  const Pages pages = commit_pages(at, len);
  std::lock_guard live(g_live_lock);
  g_live.insert_or_assign(at, len);
  const auto started = SteadyClock::now();
  // Pages of the heap's reservation; committing a committed page leaves it
  // as it is.
  void* const done = VirtualAlloc(reinterpret_cast<void*>(pages.from), pages.to - pages.from, MEM_COMMIT,
                                  static_cast<DWORD>(g_protect.load(kRelaxed)));
  g_counts[kCommitNs].fetch_add(nanos_since(started), kRelaxed);
  g_counts[kCommits].fetch_add(1, kRelaxed);
  if (done == nullptr) {
    const DWORD error = GetLastError();
    g_counts[kRefused].fetch_add(1, kRelaxed);
    LARP_LOG(Error, "larp_gpu::wcdemand", "write-combined heap: an allocation's pages could not be committed",
             log_arg("at", reinterpret_cast<const void*>(at)), log_arg("len", len),
             log_arg("error", std::system_category().message(static_cast<int>(error))));
    return;
  }
  const u64 bytes = pages.to - pages.from;
  count_max(g_counts[kNow].fetch_add(bytes, kRelaxed) + bytes);
}

void freeing(usize allocator, usize at) {
  if (at == 0 || allocator != g_allocator.load(kRelaxed) || !in_range(at)) return;
  std::lock_guard live(g_live_lock);
  const auto it = g_live.find(at);
  if (it == g_live.end()) return;
  const usize len = it->second;
  const auto next = g_live.erase(it);
  const usize below = next == g_live.begin() ? 0 : [&] {
    const auto prev = std::prev(next);
    return prev->first + prev->second;
  }();
  const usize above = next == g_live.end() ? ~usize{0} : next->first;
  const Pages pages = free_pages(at, len, below, above);
  // What the commit counted and this does not give back stays counted with
  // the neighbours that share it: the figure is pages, not bytes asked for,
  // and a page two allocations share was counted by each.
  g_counts[kNow].fetch_sub(counted(at, len), kRelaxed);
  if (pages.from < pages.to) {
    const auto started = SteadyClock::now();
    // Whole pages of the heap's reservation that no live allocation reaches;
    // the allocator has not freed the range yet, so none is handed it
    // meanwhile.
    VirtualFree(reinterpret_cast<void*>(pages.from), pages.to - pages.from, MEM_DECOMMIT);
    g_counts[kDecommitNs].fetch_add(nanos_since(started), kRelaxed);
    g_counts[kDecommits].fetch_add(1, kRelaxed);
  }
}

std::optional<hostmem::WcDemand> figures() {
  if (g_range[0].load(kRelaxed) == 0) return std::nullopt;
  const u64 now = queue::presented();
  const u64 last = g_figures_frame.exchange(now, kRelaxed);
  const f64 frames = static_cast<f64>(std::max<u64>(now > last ? now - last : 0, 1));
  hostmem::WcDemand out;
  constexpr std::array<usize, 4> kPerFrame{kCommits, kCommitNs, kDecommits, kDecommitNs};
  for (usize i = 0; i < kPerFrame.size(); ++i) {
    const f64 n = static_cast<f64>(g_counts[kPerFrame[i]].exchange(0, kRelaxed)) / frames;
    out.a_frame[i] = kPerFrame[i] == kCommitNs || kPerFrame[i] == kDecommitNs ? n / 1e6 : n;
  }
  for (usize i = 0; i < out.counts.size(); ++i) out.counts[i] = g_counts[i].load(kRelaxed);
  return out;
}

void install() {
  hostmem::HostmemHooks h = hostmem::hostmem_hooks();
  h.wcdemand_figures = [](hostmem::WcDemand* out) {
    const auto f = figures();
    if (!f) return false;
    *out = *f;
    return true;
  };
  hostmem::set_hostmem_hooks(h);
}

bool in_use() noexcept {
  static const bool cpp = [] {
    const std::optional<std::string> v = env::var(L"LARP_WCDEMAND");
    return !(v && *v == "rust");
  }();
  return cpp;
}

void report() {
  constexpr auto kEvery = std::chrono::seconds(30);
  static std::atomic<i64> last{0};
  if (!in_use()) return;
  const i64 now = std::chrono::duration_cast<std::chrono::seconds>(SteadyClock::now().time_since_epoch()).count();
  i64 was = last.load(kRelaxed);
  if (was != 0 && now - was < kEvery.count()) return;
  if (!last.compare_exchange_strong(was, now, kRelaxed)) return;
  // The per-frame counts are per frame where this port counts the frames
  // (queue::presented); under the Rust layer it does not, and they are the
  // counts since the last line.
  const bool frames = queue::presented() != 0;
  const std::optional<hostmem::WcDemand> f = figures();
  if (!f) return;
  const auto mb = [](u64 b) { return static_cast<f64>(b) / f64(1 << 20); };
  log_text(Level::Info, "larp_gpu::wcdemand",
           std::format(
               "write-combined heap (C++ wcdemand): {:.1f} MB committed for live allocations ({:.1f} MB at "
               "most), {} pages committed for accesses outside a live allocation, {} commits refused; {} {:.1f} "
               "commits ({:.2f} ms), {:.1f} decommits ({:.2f} ms)",
               mb(f->counts[0]), mb(f->counts[1]), f->counts[2], f->counts[3],
               frames ? "a frame" : "since the last line", f->a_frame[0], f->a_frame[1], f->a_frame[2], f->a_frame[3]));
}

namespace detail {

void reset() {
  g_allocator.store(0, kRelaxed);
  g_range[0].store(0, kRelaxed);
  g_range[1].store(0, kRelaxed);
  g_protect.store(0, kRelaxed);
  {
    std::lock_guard live(g_live_lock);
    g_live.clear();
  }
  for (auto& c : g_counts) c.store(0, kRelaxed);
  g_figures_frame.store(0, kRelaxed);
}

}  // namespace detail

}  // namespace larp::gpu::wcdemand

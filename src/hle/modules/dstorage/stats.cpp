#include "larp/hle/modules/dstorage/stats.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "larp/core/log.h"

namespace larp::hle::dstorage::stats {

namespace {

std::array<std::atomic<u64>, kKinds> g_requests{};
std::array<std::atomic<u64>, kKinds> g_bytes{};
std::array<std::atomic<u64>, kSizes> g_by_size{};
std::array<std::atomic<u64>, 2> g_sources{};
std::atomic<u64> g_failed{0};
std::array<std::atomic<u64>, kServedTimed> g_served_n{};
std::array<std::atomic<u64>, kServedTimed> g_served_bytes{};
std::array<std::array<std::atomic<u64>, kPhases>, kServedTimed> g_phase_ns{};
std::atomic<u64> g_refused{0};
std::atomic<u64> g_depth{0};

std::mutex g_queue_mu;
std::vector<u32> g_queue_us;
std::mutex g_status_mu;
std::vector<u32> g_status_us;
std::mutex g_since_mu;
std::optional<std::chrono::steady_clock::time_point> g_since;

constexpr u8 kNoPhase = 0xFF;

struct ThreadTiming {
  u8 phase = kNoPhase;
  bool has_since = false;
  std::chrono::steady_clock::time_point since{};
  std::array<u64, kPhases> spent{};
};

thread_local ThreadTiming tl_timing;

u8 boundary(u8 next) noexcept {
  const auto now = std::chrono::steady_clock::now();
  const u8 prev = tl_timing.phase;
  if (prev < kPhases && tl_timing.has_since) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - tl_timing.since).count();
    if (ns > 0) tl_timing.spent[prev] += static_cast<u64>(ns);
  }
  tl_timing.phase = next;
  tl_timing.since = now;
  tl_timing.has_since = true;
  return prev;
}

void push_us(std::mutex& mu, std::vector<u32>& list, std::chrono::steady_clock::time_point from) {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count();
  const u32 clamped = us <= 0 ? 0u
                              : (static_cast<u64>(us) > std::numeric_limits<u32>::max()
                                     ? std::numeric_limits<u32>::max()
                                     : static_cast<u32>(us));
  std::lock_guard lock(mu);
  list.push_back(clamped);
}

u64 take_atomic(std::atomic<u64>& a) noexcept { return a.exchange(0, std::memory_order_relaxed); }

double to_mb(u64 bytes) noexcept { return static_cast<double>(bytes) / 1e6; }

std::string kind_name(usize k) {
  if (k == 0) return "plain";
  if (k == 1) return "zlib";
  if (k < 18) return std::format("BC{}", k - 2);
  return std::format("zlib+BC{}", k - 18);
}

}  // namespace

PhaseScope::PhaseScope(Phase phase) noexcept : outer_(boundary(static_cast<u8>(phase))) {}

PhaseScope::~PhaseScope() noexcept { (void)boundary(outer_); }

usize kind_index(u64 options) noexcept {
  const bool zlib = (options & kOptionZlib) != 0;
  const usize bc = static_cast<usize>((options & kOptionBcpackMask) >> 1);
  if (bc == 0) return zlib ? 1u : 0u;
  return (zlib ? 18u : 2u) + bc;
}

usize size_bucket(u64 destination_bytes) noexcept {
  const u64 v = std::max<u64>(destination_bytes > 0 ? destination_bytes - 1 : 0, 1);
  const u32 log2 = static_cast<u32>(std::bit_width(v) - 1);
  const usize bucket = log2 > 10 ? static_cast<usize>((log2 - 10) / 2) : 0u;
  return std::min(bucket, kSizes - 1);
}

std::string format_spread(std::vector<u32> us) {
  if (us.empty()) return "none";
  std::sort(us.begin(), us.end());
  const auto at = [&](double q) -> double {
    const usize idx = static_cast<usize>(static_cast<double>(us.size() - 1) * q);
    return static_cast<double>(us[idx]) / 1e3;
  };
  return std::format("median {:.2f} ms, 99% {:.1f}, worst {:.1f} ({})", at(0.5), at(0.99), at(1.0), us.size());
}

void started(Stamp queued) {
  push_us(g_queue_mu, g_queue_us, queued.at);
  std::lock_guard lock(g_since_mu);
  if (!g_since) g_since = std::chrono::steady_clock::now();
}

void finished(u64 options, u32 destination_size, Served served) {
  (void)boundary(kNoPhase);
  const auto spent = tl_timing.spent;
  tl_timing.spent.fill(0);

  const usize kind = kind_index(options);
  const u64 bytes = destination_size;
  g_requests[kind].fetch_add(1, std::memory_order_relaxed);
  g_bytes[kind].fetch_add(bytes, std::memory_order_relaxed);
  g_by_size[size_bucket(bytes)].fetch_add(1, std::memory_order_relaxed);
  g_sources[(options & kOptionMemorySource) != 0 ? 1 : 0].fetch_add(1, std::memory_order_relaxed);

  if (served == Served::Failed) {
    g_failed.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const usize s = static_cast<usize>(served);
  g_served_n[s].fetch_add(1, std::memory_order_relaxed);
  g_served_bytes[s].fetch_add(bytes, std::memory_order_relaxed);
  for (usize p = 0; p < kPhases; ++p) {
    g_phase_ns[s][p].fetch_add(spent[p], std::memory_order_relaxed);
  }
}

void status_written(Stamp submitted) { push_us(g_status_mu, g_status_us, submitted.at); }

void depth(usize waiting) noexcept {
  const u64 w = static_cast<u64>(waiting);
  u64 cur = g_depth.load(std::memory_order_relaxed);
  while (w > cur && !g_depth.compare_exchange_weak(cur, w, std::memory_order_relaxed)) {
  }
}

void refused() noexcept { g_refused.fetch_add(1, std::memory_order_relaxed); }

bool take_snapshot(Snapshot& out) {
  std::chrono::steady_clock::time_point since{};
  std::array<u64, kKinds> reqs{};
  u64 req_sum = 0;
  {
    std::lock_guard lock(g_since_mu);
    if (!g_since) return false;
    since = *g_since;
    g_since.reset();
    for (usize k = 0; k < kKinds; ++k) {
      reqs[k] = take_atomic(g_requests[k]);
      req_sum += reqs[k];
    }
    if (req_sum > 0) g_since = std::chrono::steady_clock::now();
  }

  out = Snapshot{};
  out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
  out.requests = reqs;
  for (usize k = 0; k < kKinds; ++k) out.bytes[k] = take_atomic(g_bytes[k]);
  for (usize i = 0; i < kSizes; ++i) out.by_size[i] = take_atomic(g_by_size[i]);
  out.sources[0] = take_atomic(g_sources[0]);
  out.sources[1] = take_atomic(g_sources[1]);
  out.failed = take_atomic(g_failed);
  for (usize s = 0; s < kServedTimed; ++s) {
    out.served_n[s] = take_atomic(g_served_n[s]);
    out.served_bytes[s] = take_atomic(g_served_bytes[s]);
    for (usize p = 0; p < kPhases; ++p) out.phase_ns[s][p] = take_atomic(g_phase_ns[s][p]);
  }
  out.max_depth = take_atomic(g_depth);
  out.refused = take_atomic(g_refused);

  std::vector<u32> q, st;
  {
    std::lock_guard lock(g_queue_mu);
    q.swap(g_queue_us);
  }
  {
    std::lock_guard lock(g_status_mu);
    st.swap(g_status_us);
  }
  out.queue_wait = format_spread(std::move(q));
  out.status_wait = format_spread(std::move(st));
  return true;
}

void report(usize waiting_now, usize running_now) {
  Snapshot s;
  if (!take_snapshot(s)) return;

  u64 total_reqs = 0, total_bytes = 0;
  std::string kinds;
  for (usize k = 0; k < kKinds; ++k) {
    total_reqs += s.requests[k];
    total_bytes += s.bytes[k];
    if (s.requests[k] > 0) {
      if (!kinds.empty()) kinds += ", ";
      kinds += std::format("{} {} ({:.1f} MB)", kind_name(k), s.requests[k], to_mb(s.bytes[k]));
    }
  }
  log_text(Level::Debug, "larp_hle::modules::dstorage::stats",
           std::format("dstorage requests, last {:.1f} s: {} ({:.1f} MB of destination; file sources {}, memory {}), "
                       "failed {}; by kind: {}",
                       s.seconds, total_reqs, to_mb(total_bytes), s.sources[0], s.sources[1], s.failed, kinds));
  log_text(Level::Debug, "larp_hle::modules::dstorage::stats",
           std::format("dstorage destination sizes: to 4 KiB {}, 4-16 KiB {}, 16-64 KiB {}, 64-256 KiB {}, "
                       "256 KiB-1 MiB {}, 1-4 MiB {}, 4-16 MiB {}, over 16 MiB {}",
                       s.by_size[0], s.by_size[1], s.by_size[2], s.by_size[3], s.by_size[4], s.by_size[5],
                       s.by_size[6], s.by_size[7]));

  static constexpr std::array<std::string_view, kServedTimed> kServedNames = {"plain", "decoded", "from the store"};
  u64 busy_ns = 0;
  std::string served_text;
  for (usize i = 0; i < kServedTimed; ++i) {
    u64 sum_ns = 0;
    for (usize p = 0; p < kPhases; ++p) sum_ns += s.phase_ns[i][p];
    busy_ns += sum_ns;
    const double denom = static_cast<double>(std::max<u64>(s.served_n[i], 1));
    if (i > 0) served_text += "; ";
    served_text += std::format("{} {} ({:.1f} MB): read {:.2f}, inflate {:.2f}, unpack {:.2f}, write {:.2f}, "
                               "store {:.2f} ({:.1f} s in all)",
                               kServedNames[i], s.served_n[i], to_mb(s.served_bytes[i]),
                               static_cast<double>(s.phase_ns[i][0]) / 1e6 / denom,
                               static_cast<double>(s.phase_ns[i][1]) / 1e6 / denom,
                               static_cast<double>(s.phase_ns[i][2]) / 1e6 / denom,
                               static_cast<double>(s.phase_ns[i][3]) / 1e6 / denom,
                               static_cast<double>(s.phase_ns[i][4]) / 1e6 / denom,
                               static_cast<double>(sum_ns) / 1e9);
  }
  const double avg_busy = s.seconds > 0.0 ? static_cast<double>(busy_ns) / 1e9 / s.seconds : 0.0;
  log_text(Level::Debug, "larp_hle::modules::dstorage::stats",
           std::format("dstorage time per request, ms by phase (workers busy on average {:.2f}): {}", avg_busy,
                       served_text));
  log_text(Level::Debug, "larp_hle::modules::dstorage::stats",
           std::format("dstorage waits: in the queue {}; Submit to status entry {}; queue now {} waiting, {} running, "
                       "most waiting after a Submit {}; staging refusals {}",
                       s.queue_wait, s.status_wait, waiting_now, running_now, s.max_depth, s.refused));
}

}  // namespace larp::hle::dstorage::stats

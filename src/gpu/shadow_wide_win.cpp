#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/gpu/shadow_wide.h"

namespace larp::gpu::shadow {
namespace {

using SteadyClock = std::chrono::steady_clock;
constexpr auto kRelaxed = std::memory_order_relaxed;
constexpr std::string_view kModule = "larp_gpu::shadow";

// WideHooks' entries, each on its own: the kept threads read them while a
// caller may set them.
std::atomic<void (*)()> g_frame_thread{nullptr};
std::atomic<u64 (*)(StallDoing, u64)> g_stall_doing{nullptr};
std::atomic<void (*)(u64)> g_stall_done{nullptr};

// A wait noted in this thread's stall slot until it goes out of scope.
class Noted {
 public:
  Noted(StallDoing what, u64 arg) noexcept {
    const auto doing = g_stall_doing.load(std::memory_order_acquire);
    done_ = g_stall_done.load(std::memory_order_acquire);
    if (doing != nullptr && done_ != nullptr)
      token_ = doing(what, arg);
    else
      done_ = nullptr;
  }
  ~Noted() {
    if (done_ != nullptr) done_(token_);
  }
  Noted(const Noted&) = delete;
  Noted& operator=(const Noted&) = delete;

 private:
  // The hook the wait was noted with: it is put back with the same one.
  void (*done_)(u64) = nullptr;
  u64 token_ = 0;
};

// The jobs of one call of wide not yet taken: the call's number and the jobs.
struct WideBatch {
  u64 id = 0;
  std::deque<Job> jobs;
};

// Threads kept for wide: what they are to do, a batch to each call of it
// (each behind a pointer: a deque's move may throw, so a vector of them would
// copy them, and the jobs cannot be copied), and the word that there is
// something.
using Batches = std::vector<std::unique_ptr<WideBatch>>;
struct Workers {
  std::mutex lock;
  Batches jobs;
  std::condition_variable more;
};

// This thread's calls of wide are counted apart (wide_behind).
thread_local bool t_behind = false;

// Since the last frame-rate line, of wide calls of more than one job: calls
// of the submitting side and their wall time (microseconds), the time those
// callers waited for the kept threads after their own jobs; the same for
// calls from behind; jobs of another call run by a caller.
std::atomic<u64> g_wide_pool[7]{};
// For the tests: those calls and foreign jobs since the start.
std::atomic<u64> g_wide_all[3]{};

std::atomic<u64> g_races[8]{};
std::atomic<u64> g_said[8]{};
std::atomic<u64> g_back_class[7]{};
std::atomic<u64> g_merged[3]{};

// The snapshots noted while a submission is prepared, taken by
// take_snapshots.
std::mutex g_snaps_lock;
std::vector<SnapPart> g_snaps;

u64 micros(SteadyClock::duration d) noexcept {
  return d.count() <= 0 ? 0 : static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
}

// The next job: the first batch's; empty batches are let go.
const std::unique_ptr<WideBatch>* first_with_jobs(const Batches& batches) {
  const auto pick = std::find_if(batches.begin(), batches.end(), [](const auto& b) { return !b->jobs.empty(); });
  return pick == batches.end() ? nullptr : &*pick;
}

std::optional<Job> next_job(Batches& batches) {
  const auto* pick = first_with_jobs(batches);
  if (pick == nullptr) return std::nullopt;
  Job job = std::move((*pick)->jobs.front());
  (*pick)->jobs.pop_front();
  std::erase_if(batches, [](const auto& b) { return b->jobs.empty(); });
  return job;
}

Workers& workers() {
  // Never destroyed, as the Rust's static: the kept threads wait on it until
  // the process ends (destroying it at exit would wait for them).
  static Workers& workers = *new Workers;
  static std::once_flag started;
  std::call_once(started, [] {
    const unsigned hardware = std::thread::hardware_concurrency();
    const unsigned n = std::clamp(hardware == 0 ? 4u : hardware / 4, 2u, 6u);
    for (unsigned i = 0; i < n; ++i) {
      std::thread([i] {
        thread::set_name(std::format("larp-wide-{}", i));
        if (const auto frame_thread = g_frame_thread.load(std::memory_order_acquire)) frame_thread();
        for (;;) {
          Job job;
          {
            std::unique_lock jobs(workers.lock);
            const Noted noted(StallDoing::Idle, 0);
            for (;;) {
              if (std::optional<Job> next = next_job(workers.jobs)) {
                job = std::move(*next);
                break;
              }
              workers.more.wait(jobs);
            }
          }
          job();
        }
      }).detach();
    }
  });
  return workers;
}

// The jobs of a call left to run, and the word that none is.
struct Left {
  std::mutex lock;
  std::condition_variable done;
  usize n = 0;
};

}  // namespace

void set_wide_hooks(const WideHooks& hooks) noexcept {
  g_frame_thread.store(hooks.host_frame_thread, std::memory_order_release);
  g_stall_doing.store(hooks.stall_doing, std::memory_order_release);
  g_stall_done.store(hooks.stall_done, std::memory_order_release);
}

void wide_behind() noexcept { t_behind = true; }

void wide_run(std::vector<Job> jobs) {
  if (jobs.size() < 2) {
    for (Job& job : jobs) job();
    return;
  }
  static std::atomic<u64> calls{0};
  const u64 id = calls.fetch_add(1, kRelaxed);
  const bool behind = t_behind;
  const auto started = SteadyClock::now();
  Workers& w = workers();
  const auto left = std::make_shared<Left>();
  left->n = jobs.size();
  {
    std::lock_guard queue(w.lock);
    auto batch = std::make_unique<WideBatch>();
    batch->id = id;
    for (Job& job : jobs)
      batch->jobs.emplace_back([job = std::move(job), left]() mutable {
        job();
        std::lock_guard n(left->lock);
        if (--left->n == 0) left->done.notify_all();
      });
    w.jobs.push_back(std::move(batch));
  }
  w.more.notify_all();
  for (;;) {
    std::optional<Job> job;
    {
      std::lock_guard queue(w.lock);
      // Whatever is at the head of the line.
      const auto* head = first_with_jobs(w.jobs);
      const bool foreign = head != nullptr && (*head)->id != id;
      job = next_job(w.jobs);
      if (foreign && job) {
        g_wide_pool[6].fetch_add(1, kRelaxed);
        g_wide_all[2].fetch_add(1, kRelaxed);
      }
    }
    if (!job) break;
    (*job)();
  }
  const auto ran = SteadyClock::now() - started;
  {
    std::unique_lock n(left->lock);
    const Noted noted(StallDoing::WideWait, left->n);
    left->done.wait(n, [&] { return left->n == 0; });
  }
  const auto all = SteadyClock::now() - started;
  const usize at = behind ? 3 : 0;
  g_wide_pool[at].fetch_add(1, kRelaxed);
  g_wide_pool[at + 1].fetch_add(micros(all), kRelaxed);
  g_wide_pool[at + 2].fetch_add(micros(all - ran), kRelaxed);
  g_wide_all[behind ? 1 : 0].fetch_add(1, kRelaxed);
}

// ---- snapshots

void note_snapshots(std::span<const SnapPart> parts) {
  std::lock_guard snaps(g_snaps_lock);
  for (const SnapPart& p : parts)
    if (p.len != 0) g_snaps.push_back(p);
}

usize snapshots_noted_in(usize lo, usize hi) {
  std::lock_guard snaps(g_snaps_lock);
  return static_cast<usize>(
      std::count_if(g_snaps.begin(), g_snaps.end(), [&](const SnapPart& p) { return p.to >= lo && p.to < hi; }));
}

void take_snapshots() {
  std::vector<SnapPart> snaps;
  {
    std::lock_guard lock(g_snaps_lock);
    snaps.swap(g_snaps);
  }
  if (snaps.empty()) return;
  g_races[6].fetch_add(snaps.size(), kRelaxed);
  std::vector<Job> jobs;
  for (std::vector<SnapPart>& group : detail::copy_groups(std::move(snaps)))
    jobs.emplace_back([group = std::move(group)] {
      // The caller's ranges: a host copy's mapping and its snapshot, which
      // do not overlap.
      for (const SnapPart& p : group)
        std::memcpy(reinterpret_cast<void*>(p.to), reinterpret_cast<const void*>(p.from), p.len);
    });
  wide_run(std::move(jobs));
}

// ---- the compares

std::vector<std::vector<Range>> find_pieces(std::vector<Scan> scans) {
  // What a job finds: (which scan, its place among that scan's jobs, the
  // pieces).
  struct Found {
    usize which, place;
    std::vector<Range> pieces;
  };
  struct Shared {
    std::mutex lock;
    std::vector<Found> found;
  };
  const auto shared = std::make_shared<Shared>();
  std::vector<Job> jobs;
  for (std::vector<detail::ScanPart>& group : detail::scan_groups(scans))
    jobs.emplace_back([group = std::move(group), shared] {
      std::vector<Found> mine;
      mine.reserve(group.size());
      for (const detail::ScanPart& part : group)
        mine.push_back(Found{part.which, part.place, detail::differing_pieces(part.scan)});
      std::lock_guard lock(shared->lock);
      for (Found& f : mine) shared->found.push_back(std::move(f));
    });
  wide_run(std::move(jobs));
  std::vector<Found> found;
  {
    std::lock_guard lock(shared->lock);
    found.swap(shared->found);
  }
  std::sort(found.begin(), found.end(),
            [](const Found& a, const Found& b) { return std::pair(a.which, a.place) < std::pair(b.which, b.place); });
  std::vector<std::vector<Range>> out(scans.size());
  for (Found& f : found) out[f.which].insert(out[f.which].end(), f.pieces.begin(), f.pieces.end());
  return out;
}

// ---- counts

std::array<u64, 8> take_races() noexcept {
  std::array<u64, 8> out{};
  for (usize i = 0; i < out.size(); ++i) out[i] = g_races[i].exchange(0, kRelaxed);
  return out;
}

void back_class_add(usize slot, u64 n) noexcept {
  if (slot < std::size(g_back_class)) g_back_class[slot].fetch_add(n, kRelaxed);
}

void back_line(f64 frames) {
  if (std::optional<std::string> text = detail::take_back_text(frames)) log_text(Level::Debug, kModule, *text);
}

void merged_add(usize slot, u64 n) noexcept {
  if (slot < std::size(g_merged)) g_merged[slot].fetch_add(n, kRelaxed);
}

std::array<u64, 3> merged_stats() noexcept {
  return {g_merged[0].exchange(0, kRelaxed), g_merged[1].exchange(0, kRelaxed), g_merged[2].exchange(0, kRelaxed)};
}

namespace detail {

bool race_counted(usize kind) noexcept {
  if (kind >= std::size(g_races)) return false;
  g_races[kind].fetch_add(1, kRelaxed);
  return kind != 6 && g_said[kind].fetch_add(1, kRelaxed) < 8;
}

void race_warn(usize kind, std::string_view what) {
  // The count since the last report's line, as the Rust's `count` field.
  log_text(Level::Warn, kModule,
           std::format("shader-written bytes at risk: {} kind={} count={}", what, kind, g_races[kind].load(kRelaxed)));
}

std::vector<std::vector<SnapPart>> copy_groups(std::vector<SnapPart> parts) {
  std::vector<std::vector<SnapPart>> groups;
  std::vector<SnapPart> group;
  usize bytes = 0;
  const auto flush = [&] {
    if (!group.empty()) groups.push_back(std::exchange(group, {}));
  };
  for (const SnapPart& p : parts) {
    usize at = 0;
    while (at < p.len) {
      const usize n = std::min(kWideJob - bytes, p.len - at);
      group.push_back(SnapPart{p.from + at, p.to + at, n});
      at += n;
      bytes += n;
      if (bytes >= kWideJob) {
        flush();
        bytes = 0;
      }
    }
  }
  flush();
  return groups;
}

std::vector<std::vector<ScanPart>> scan_groups(std::span<const Scan> scans) {
  std::vector<std::vector<ScanPart>> groups;
  std::vector<ScanPart> group;
  usize bytes = 0;
  const auto flush = [&] {
    if (!group.empty()) groups.push_back(std::exchange(group, {}));
  };
  for (usize which = 0; which < scans.size(); ++which) {
    const Scan& s = scans[which];
    usize at = s.from, place = 0;
    while (at < s.to) {
      // Cut where pieces end, so that every job sees whole pieces.
      const usize room = std::max(kWideJob - bytes, kPiece);
      usize next = std::min(at + room, s.to);
      if (next < s.to) {
        next -= (s.start + next) % kPiece;
        if (next <= at) next = std::min(at + kPiece - (s.start + at) % kPiece, s.to);
      }
      group.push_back(ScanPart{Scan{s.data, s.before, s.start, at, next}, which, place});
      bytes += next - at;
      ++place;
      at = next;
      if (bytes >= kWideJob) {
        flush();
        bytes = 0;
      }
    }
  }
  flush();
  return groups;
}

std::vector<Range> differing_pieces(const Scan& s) {
  std::vector<Range> pieces;
  usize at = s.from;
  while (at < s.to) {
    const usize n = std::min(kPiece - (s.start + at) % kPiece, s.to - at);
    // Inside the copy's mapping and its snapshot (which holds the copy's
    // bytes at the copy's offsets); nothing writes either while a
    // submission's results are compared.
    if (std::memcmp(reinterpret_cast<const void*>(s.data + at), reinterpret_cast<const void*>(s.before + at), n) != 0)
      pieces.emplace_back(at, n);
    at += n;
  }
  return pieces;
}

std::optional<std::string> take_back_text(f64 frames) {
  std::array<f64, 7> c{};
  bool any = false;
  for (usize i = 0; i < c.size(); ++i) {
    c[i] = static_cast<f64>(g_back_class[i].exchange(0, kRelaxed)) / frames;
    any = any || c[i] != 0.0;
  }
  if (!any) return std::nullopt;
  const auto mb = [](f64 v) { return v / static_cast<f64>(1 << 20); };
  return std::format(
      "shader writes looked for on the CPU per frame: {:.1f} MB compared in {:.0f} ranges of windows outside buffers "
      "({:.1f} MB snapshotted), {:.1f} MB in {:.0f} ranges of title buffers' copies ({:.1f} MB snapshotted), of them "
      "{:.1f} MB in copies of 1 MiB or more (the card would look there)",
      mb(c[2]), c[5], mb(c[0]), mb(c[3]), c[6], mb(c[1]), mb(c[4]));
}

std::array<u64, 3> wide_counts() noexcept {
  return {g_wide_all[0].load(kRelaxed), g_wide_all[1].load(kRelaxed), g_wide_all[2].load(kRelaxed)};
}

}  // namespace detail

}  // namespace larp::gpu::shadow

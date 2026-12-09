#include "larp/gpu/shadow_back.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "larp/core/log.h"
#include "larp/core/platform.h"

namespace larp::gpu::shadow {
namespace {

std::mutex g_hooks_mu;
BackHooks g_hooks;

BackHooks hooks() {
  const std::lock_guard lock(g_hooks_mu);
  return g_hooks;
}

// ---- the kept threads ------------------------------------------------------

// The jobs of one call of `wide` not yet taken: the call's number and the
// jobs.
struct Batch {
  u64 id = 0;
  std::deque<Job> jobs;
  // Moved only (the jobs are), so that a vector of batches never copies.
  Batch(u64 id_, std::deque<Job> jobs_) : id(id_), jobs(std::move(jobs_)) {}
  Batch(Batch&&) = default;
  Batch& operator=(Batch&&) = default;
  Batch(const Batch&) = delete;
  Batch& operator=(const Batch&) = delete;
};

// Threads kept for `wide`: what they are to do, a batch to each call of it,
// and the word that there is something.
struct Workers {
  std::mutex mu;
  std::condition_variable more;
  std::vector<Batch> batches;
};

// The next job: the first batch's; empty batches are let go.
Job next_job(std::vector<Batch>& batches) {
  const auto pick = std::find_if(batches.begin(), batches.end(), [](const Batch& b) { return !b.jobs.empty(); });
  if (pick == batches.end()) return nullptr;
  Job job = std::move(pick->jobs.front());
  pick->jobs.pop_front();
  std::erase_if(batches, [](const Batch& b) { return b.jobs.empty(); });
  return job;
}

Workers& workers() {
  // Never destroyed, as the Rust's statics are: the detached threads below
  // wait on its mutex and condition variable until the process ends, and a
  // static's destructor at exit would destroy them under those waits.
  static Workers& w = *new Workers;
  static std::once_flag started;
  std::call_once(started, [] {
    const unsigned cores = std::thread::hardware_concurrency();
    const usize n = std::clamp<usize>(cores == 0 ? 4 : cores / 4, 2, 6);
    for (usize i = 0; i < n; ++i) {
      std::thread([i] {
        thread::set_name("larp-wide-" + std::to_string(i));
        if (const auto start = hooks().frame_thread) start();
        for (;;) {
          Job job;
          {
            std::unique_lock lock(w.mu);
            w.more.wait(lock, [&] {
              job = next_job(w.batches);
              return static_cast<bool>(job);
            });
          }
          job();
        }
      }).detach();
    }
  });
  return w;
}

std::atomic<u64> g_wide_calls{0};
thread_local bool t_wide_behind = false;
std::array<std::atomic<u64>, 7> g_wide_pool{};

// ---- snapshots and counts --------------------------------------------------

std::mutex g_snaps_mu;
std::vector<Copy> g_snaps;

std::array<std::atomic<u64>, 8> g_race{};
std::array<std::atomic<u64>, 8> g_said{};

using Clock = std::chrono::steady_clock;
u64 micros(Clock::duration d) {
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
}

}  // namespace

void set_back_hooks(const BackHooks& hooks_) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = hooks_;
}

void wide(std::vector<Job> jobs) {
  if (jobs.size() < 2) {
    for (Job& job : jobs) job();
    return;
  }
  const u64 id = g_wide_calls.fetch_add(1, std::memory_order_relaxed);
  const bool behind = t_wide_behind;
  const Clock::time_point started = Clock::now();
  Workers& w = workers();
  struct Left {
    std::mutex mu;
    std::condition_variable done;
    usize n = 0;
  };
  const auto left = std::make_shared<Left>();
  left->n = jobs.size();
  {
    Batch batch{id, {}};
    for (Job& job : jobs) {
      batch.jobs.emplace_back([job = std::move(job), left]() mutable {
        job();
        const std::lock_guard lock(left->mu);
        if (--left->n == 0) left->done.notify_all();
      });
    }
    const std::lock_guard lock(w.mu);
    w.batches.push_back(std::move(batch));
  }
  w.more.notify_all();
  for (;;) {
    Job job;
    {
      const std::lock_guard lock(w.mu);
      // Whatever is at the head of the line.
      const auto head =
          std::find_if(w.batches.begin(), w.batches.end(), [](const Batch& b) { return !b.jobs.empty(); });
      const bool foreign = head != w.batches.end() && head->id != id;
      job = next_job(w.batches);
      if (foreign && job) g_wide_pool[6].fetch_add(1, std::memory_order_relaxed);
    }
    if (!job) break;
    job();
  }
  const Clock::duration ran = Clock::now() - started;
  {
    std::unique_lock lock(left->mu);
    left->done.wait(lock, [&] { return left->n == 0; });
  }
  const Clock::duration all = Clock::now() - started;
  const usize at = behind ? 3 : 0;
  g_wide_pool[at].fetch_add(1, std::memory_order_relaxed);
  g_wide_pool[at + 1].fetch_add(micros(all), std::memory_order_relaxed);
  g_wide_pool[at + 2].fetch_add(all > ran ? micros(all - ran) : 0, std::memory_order_relaxed);
}

void wide_run(std::vector<Job> jobs) { wide(std::move(jobs)); }

void wide_behind() noexcept { t_wide_behind = true; }

std::array<u64, 7> wide_stats() noexcept {
  std::array<u64, 7> out{};
  for (usize i = 0; i < out.size(); ++i) out[i] = g_wide_pool[i].exchange(0, std::memory_order_relaxed);
  return out;
}

std::vector<std::vector<Copy>> copy_groups(std::span<const Copy> copies) {
  std::vector<std::vector<Copy>> groups;
  std::vector<Copy> group;
  usize bytes = 0;
  const auto flush = [&] {
    if (!group.empty()) groups.push_back(std::exchange(group, {}));
  };
  for (const Copy& c : copies) {
    usize at = 0;
    while (at < c.len) {
      const usize n = std::min(kWideJob - bytes, c.len - at);
      group.push_back(Copy{c.src + at, c.dst + at, n});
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

std::vector<Job> copy_jobs(std::span<const Copy> copies) {
  std::vector<Job> jobs;
  for (std::vector<Copy>& group : copy_groups(copies)) {
    jobs.emplace_back([group = std::move(group)] {
      // The caller's ranges: a host copy's mapping and its snapshot, which
      // do not overlap.
      for (const Copy& c : group)
        std::memcpy(reinterpret_cast<void*>(c.dst), reinterpret_cast<const void*>(c.src), c.len);
    });
  }
  return jobs;
}

void note_snapshots(std::span<const Copy> copies) {
  const std::lock_guard lock(g_snaps_mu);
  g_snaps.insert(g_snaps.end(), copies.begin(), copies.end());
}

void take_snapshots() {
  std::vector<Copy> snaps;
  {
    const std::lock_guard lock(g_snaps_mu);
    snaps.swap(g_snaps);
  }
  if (snaps.empty()) return;
  (void)race_count(RaceKind::SnapshotParts, snaps.size());
  wide(copy_jobs(snaps));
}

usize snapshots_noted_in(usize lo, usize hi) {
  const std::lock_guard lock(g_snaps_mu);
  return static_cast<usize>(
      std::count_if(g_snaps.begin(), g_snaps.end(), [&](const Copy& c) { return c.dst >= lo && c.dst < hi; }));
}

std::vector<std::vector<std::tuple<usize, usize, usize>>> find_cuts(std::span<const Scan> scans) {
  std::vector<std::vector<std::tuple<usize, usize, usize>>> cuts;
  std::vector<std::tuple<usize, usize, usize>> group;
  usize bytes = 0;
  const auto flush = [&] {
    if (!group.empty()) cuts.push_back(std::exchange(group, {}));
  };
  for (usize which = 0; which < scans.size(); ++which) {
    const Scan& s = scans[which];
    usize at = s.from;
    while (at < s.to) {
      // Cut where pieces end, so that every job sees whole pieces.
      const usize room = std::max(kWideJob - bytes, kPiece);
      usize next = std::min(at + room, s.to);
      if (next < s.to) {
        next -= (s.start + next) % kPiece;
        if (next <= at) next = std::min(at + kPiece - (s.start + at) % kPiece, s.to);
      }
      group.emplace_back(which, at, next);
      bytes += next - at;
      at = next;
      if (bytes >= kWideJob) {
        flush();
        bytes = 0;
      }
    }
  }
  flush();
  return cuts;
}

std::vector<std::vector<Range>> find_pieces(std::span<const Scan> scans) {
  // What a job finds: (which scan, its place among that scan's parts, the
  // pieces).
  struct Found {
    usize which = 0;
    usize place = 0;
    std::vector<Range> pieces;
  };
  struct Shared {
    std::mutex mu;
    std::vector<Found> found;
  };
  const auto shared = std::make_shared<Shared>();
  // Each part's place among its scan's parts, in the order cut.
  std::vector<usize> places(scans.size(), 0);
  std::vector<Job> jobs;
  for (const auto& cut : find_cuts(scans)) {
    struct Part {
      Scan scan;
      usize which, place;
    };
    std::vector<Part> parts;
    parts.reserve(cut.size());
    for (const auto& [which, from, to] : cut) {
      Scan s = scans[which];
      s.from = from;
      s.to = to;
      parts.push_back(Part{s, which, places[which]++});
    }
    jobs.emplace_back([parts = std::move(parts), shared] {
      std::vector<Found> mine;
      mine.reserve(parts.size());
      for (const Part& p : parts) {
        std::vector<Range> pieces;
        usize at = p.scan.from;
        while (at < p.scan.to) {
          const usize n = std::min(kPiece - (p.scan.start + at) % kPiece, p.scan.to - at);
          // Inside the copy's mapping and its snapshot (which holds the
          // copy's bytes at the copy's offsets); nothing writes either
          // while a submission's results are compared.
          if (std::memcmp(reinterpret_cast<const void*>(p.scan.data + at),
                          reinterpret_cast<const void*>(p.scan.before + at), n) != 0)
            pieces.emplace_back(at, n);
          at += n;
        }
        mine.push_back(Found{p.which, p.place, std::move(pieces)});
      }
      const std::lock_guard lock(shared->mu);
      for (Found& f : mine) shared->found.push_back(std::move(f));
    });
  }
  wide(std::move(jobs));
  std::vector<Found> found;
  {
    const std::lock_guard lock(shared->mu);
    found.swap(shared->found);
  }
  std::sort(found.begin(), found.end(),
            [](const Found& a, const Found& b) { return std::tie(a.which, a.place) < std::tie(b.which, b.place); });
  std::vector<std::vector<Range>> out(scans.size());
  for (Found& f : found) out[f.which].insert(out[f.which].end(), f.pieces.begin(), f.pieces.end());
  return out;
}

std::optional<usize> back_piece(std::span<u8> host, std::span<const u8> old, std::vector<u8>& title,
                                std::vector<Range>& runs, const std::function<bool(usize, std::span<u8>)>& read) {
  // From the first byte that differs to the last: title memory is read
  // there only.
  const auto first = detail::first_difference(host, old);
  if (!first) return std::nullopt;
  const usize last = detail::last_difference(host, old).value_or(*first);
  const usize n = last + 1 - *first;
  const std::span<u8> here = host.subspan(*first, n);
  const std::span<const u8> was = old.subspan(*first, n);
  title.assign(n, 0);
  if (!read(*first, title)) return std::nullopt;
  // Title memory with the card's bytes put in; the copy takes the title's
  // bytes in turn (a title write after the read marks its page written, and
  // the copy's next refresh takes it).
  runs.clear();
  detail::merge_piece(here, was, title, 0, runs);
  std::memcpy(here.data(), title.data(), n);
  if (runs.empty()) return std::nullopt;
  return first;
}

usize store_runs(usize start, std::span<const u8> bytes, std::span<const Range> runs) {
  if (runs.empty()) return 0;
  const BackHooks h = hooks();
  const usize first = runs.front().first;
  const auto [last, last_n] = runs.back();
  struct Context {
    const BackHooks* h;
    usize start;
    std::span<const u8> bytes;
    std::span<const Range> runs;
  } context{&h, start, bytes, runs};
  const auto write = [](void* p) {
    const Context& c = *static_cast<const Context*>(p);
    for (const auto& [a, n] : c.runs) {
      u8* const dst = reinterpret_cast<u8*>(c.start + a);
      if (c.h->write_mapped)
        c.h->write_mapped(dst, c.bytes.data() + a, n);
      else
        std::memcpy(dst, c.bytes.data() + a, n);
    }
  };
  if (h.our_write)
    h.our_write(start + first, last + last_n - first, write, &context);
  else
    write(&context);
  usize stored = 0;
  for (const auto& run : runs) stored += run.second;
  return stored;
}

u64 race_count(RaceKind kind, u64 by) noexcept {
  const usize k = static_cast<usize>(kind);
  const u64 n = g_race[k].fetch_add(by, std::memory_order_relaxed);
  if (kind != RaceKind::SnapshotParts && g_said[k].fetch_add(1, std::memory_order_relaxed) < 8) return n + by;
  return 0;
}

void race_say(RaceKind kind, u64 count, const std::string& what) {
  const u64 kind_number = static_cast<u64>(kind);
  LARP_LOG(Warn, "gpu", "shader-written bytes at risk", LARP_KV(kind_number), LARP_KV(count), LARP_KV(what));
}

std::array<u64, 8> race_stats() noexcept {
  std::array<u64, 8> out{};
  for (usize i = 0; i < out.size(); ++i) out[i] = g_race[i].exchange(0, std::memory_order_relaxed);
  return out;
}

namespace detail {

void back_reset() {
  {
    const std::lock_guard lock(g_snaps_mu);
    g_snaps.clear();
  }
  for (auto& c : g_race) c.store(0, std::memory_order_relaxed);
  for (auto& c : g_said) c.store(0, std::memory_order_relaxed);
  for (auto& c : g_wide_pool) c.store(0, std::memory_order_relaxed);
  set_back_hooks(BackHooks{});
}

}  // namespace detail

}  // namespace larp::gpu::shadow

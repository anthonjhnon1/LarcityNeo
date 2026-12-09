// DirectStorage request statistics and exclusive per-phase timing (port of
// larp-hle modules/dstorage/stats.rs, synced to 06c7b857).
//
// Tracks requests by compression kind (plain, zlib, BCPack by BC format,
// zlib+BCPack), destination size buckets, source type (file vs memory),
// exclusive per-phase nanoseconds per worker thread, queue/status wait
// spreads, queue depth high-water mark, and staging refusals.
#pragma once

#include <array>
#include <chrono>
#include <string>
#include <vector>

#include "larp/core/base.h"

namespace larp::hle::dstorage::stats {

// Where a worker's time goes while it runs a request.
enum class Phase : u8 {
  Read = 0,
  Inflate = 1,
  Unpack = 2,
  Write = 3,
  Store = 4,
};
inline constexpr usize kPhases = 5;

// How a request was served.
enum class Served : u8 {
  Plain = 0,
  Decoded = 1,
  Stored = 2,
  Failed = 3,
};
inline constexpr usize kServedTimed = 3;

// Kinds: plain (0), zlib (1), BCPack by BC format (2 + format), zlib+BCPack (18 + format).
inline constexpr usize kKinds = 34;
// Destination size buckets: <=4 KiB, 4-16 KiB, 16-64 KiB, 64-256 KiB, 256 KiB-1 MiB, 1-4 MiB, 4-16 MiB, >16 MiB.
inline constexpr usize kSizes = 8;

// Compression / source option bits (matching `dstorage_win.cpp` / `dstorage.rs`).
inline constexpr u64 kOptionZlib = 0x1;
inline constexpr u64 kOptionBcpackMask = 0x1E;
inline constexpr u64 kOptionMemorySource = 1ULL << 22;

struct Stamp {
  std::chrono::steady_clock::time_point at;
  [[nodiscard]] static Stamp now() noexcept { return Stamp{std::chrono::steady_clock::now()}; }
};

// RAII guard charging its lifetime (exclusively) to `phase`.
class PhaseScope {
 public:
  explicit PhaseScope(Phase phase) noexcept;
  ~PhaseScope() noexcept;
  PhaseScope(const PhaseScope&) = delete;
  PhaseScope& operator=(const PhaseScope&) = delete;

 private:
  u8 outer_ = 0xFF;
};

template <class F>
decltype(auto) timed(Phase phase, F&& f) {
  PhaseScope scope(phase);
  return std::forward<F>(f)();
}

// Records a worker picking up a request submitted at `queued`.
void started(Stamp queued);
// Records completion of a request with `options`, `destination_size`, and `served`.
void finished(u64 options, u32 destination_size, Served served);
// Records a status entry written for a submission stamped at `submitted`.
void status_written(Stamp submitted);
// Records the queue depth after a submission.
void depth(usize waiting) noexcept;
// Records a staging refusal.
void refused() noexcept;

// Snapshot taken and reset by `take_snapshot()`.
struct Snapshot {
  double seconds = 0.0;
  std::array<u64, kKinds> requests{};
  std::array<u64, kKinds> bytes{};
  std::array<u64, kSizes> by_size{};
  std::array<u64, 2> sources{};
  u64 failed = 0;
  std::array<u64, kServedTimed> served_n{};
  std::array<u64, kServedTimed> served_bytes{};
  std::array<std::array<u64, kPhases>, kServedTimed> phase_ns{};
  u64 max_depth = 0;
  u64 refused = 0;
  std::string queue_wait;
  std::string status_wait;
};

// Takes and resets the current interval counters; returns false if idle since
// the last take.
[[nodiscard]] bool take_snapshot(Snapshot& out);

// Logs the formatted four-line report via `LARP_LOG(Debug, ...)` when active.
void report(usize waiting_now = 0, usize running_now = 0);

// Pure helpers (also unit-tested directly).
[[nodiscard]] usize kind_index(u64 options) noexcept;
[[nodiscard]] usize size_bucket(u64 destination_bytes) noexcept;
[[nodiscard]] std::string format_spread(std::vector<u32> samples_us);

}  // namespace larp::hle::dstorage::stats

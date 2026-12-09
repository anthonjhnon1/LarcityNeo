// shadow.rs's work spread over threads, and the CPU's search for what
// shaders wrote (port of larp-gpu shadow.rs, the part from `Workers` to
// `merged_stats`, with `race`).
//
// The snapshots of a submission's shader-written ranges, and the compare
// that finds what the shaders wrote, run on several threads across ranges.
// Both ran range by range on the submitting thread, a range on several
// threads only if it was 16 MiB or more. The ranges left on the CPU's side
// since the big buffers went to the card are small and many: in one run,
// 7,024 declared ranges a frame, 375 MB of them compared after the card ran
// in 563 pieces of work, none of 16 MiB: 51 ms a frame of snapshots and 35 ms
// of comparing, one thread, bound by one core's memory speed.
//
// So a submission's snapshots are noted as it is prepared (`note_snapshots`,
// by Shadow::writing) and taken together when its refreshes are done, just
// before it goes to the card (`take_snapshots`), and the compares of
// everything declared run together after the card (`find_pieces`, which
// find_all feeds), both cut into pieces of work of about 1 MiB for a few
// threads that are kept (`wide_run`). The bytes taken and the bytes compared
// are the same ones: a range's bytes cannot change between the moment it is
// declared and the end of the preparing.
//
// What this asks of host.rs (each kept thread is a frame thread) and of
// stall.rs (the waits noted in a thread's slot) goes through WideHooks; with
// none set, nothing is noted. The Rust's profiler zones (larp_tracy) are not
// here: Tracy is not vendored. Its diagnostics (`wide_stats`, `SNAP_STATS`,
// `GAPS`, `Timed`, `STORED`'s line) are not ported.
#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"
#include "larp/gpu/shadow.h"

namespace larp::gpu::shadow {

// About this many bytes to a piece of work for wide_run.
inline constexpr usize kWideJob = usize{1} << 20;

// A piece of work: copies and compares memory; returns normally.
using Job = std::move_only_function<void()>;

// stall::Doing's values for the two waits noted here.
enum class StallDoing : u32 { Idle = 1, WideWait = 9 };

struct WideHooks {
  // host::frame_thread: called first on each kept thread.
  void (*host_frame_thread)() = nullptr;
  // stall::doing(what, arg): notes the wait in this thread's slot; the token
  // goes to stall_done when the wait ends (the Rust's Noted dropped).
  u64 (*stall_doing)(StallDoing what, u64 arg) = nullptr;
  void (*stall_done)(u64 token) = nullptr;
};
// Set before the first wide_run of more than one job (the kept threads start
// then).
void set_wide_hooks(const WideHooks& hooks) noexcept;

// The calling thread's calls of wide_run are counted apart from the
// submitting side's (the thread that lands flights).
void wide_behind() noexcept;

// Runs `jobs` on the kept threads (between 2 and 6 of them, a quarter of the
// processors) and on this one, and returns when all of them are done. Fewer
// than two run here, in order. A caller with nothing left of its own takes
// the jobs at the head of the line, another call's too.
void wide_run(std::vector<Job> jobs);

// ---- the snapshots of ranges shaders may write

// A copy of `len` bytes from `from` to `to` (a host copy's mapping and its
// snapshot, which do not overlap).
struct SnapPart {
  usize from = 0;
  usize to = 0;
  usize len = 0;
  bool operator==(const SnapPart&) const = default;
};
// Notes parts of a snapshot, taken by take_snapshots (empty ones are
// dropped).
void note_snapshots(std::span<const SnapPart> parts);
// The parts noted and not yet taken whose destination lies in [lo, hi): a
// snapshot given back with some is a race (kind 2).
[[nodiscard]] usize snapshots_noted_in(usize lo, usize hi);
// When a submission's refreshes are done and before its lists go to the
// card: takes the snapshots noted, on several threads.
void take_snapshots();

// ---- what shaders wrote, found on the CPU

// A compare: where a copy's bytes are, where its snapshot's are, the title
// address the copy starts at, offsets [from, to). An all-zero scan (no
// snapshot) finds nothing.
struct Scan {
  usize data = 0;
  usize before = 0;
  usize start = 0;
  usize from = 0;
  usize to = 0;
};
// For each of `scans`: the 64 KiB pieces (cut at multiples of 64 KiB of
// title memory) of [from, to) whose bytes differ, as (offset, bytes) in
// order. On several threads, in pieces of work of about kWideJob bytes that
// hold whole pieces.
[[nodiscard]] std::vector<std::vector<Range>> find_pieces(std::vector<Scan> scans);

// What Shadow::copy_back_with does with a piece that differs from the
// snapshot: `host` is the copy's bytes there, `old` the snapshot's. From the
// first byte that differs to the last, title memory is read into `title`
// (scratch, sized to that stretch) by `read(offset in the piece, where to)`,
// the GPU's bytes are put in (merge_piece) and `host` takes the result. The
// stretch's offset in the piece, with `runs` (scratch) holding the runs to
// store, as offsets in the stretch (the bytes are `title`'s); none if nothing
// differs, nothing is left to store, or title memory is not there.
template <typename Read>
[[nodiscard]] std::optional<usize> back_piece(std::span<u8> host, std::span<const u8> old, std::vector<u8>& title,
                                              std::vector<Range>& runs, Read&& read) {
  // From the first byte that differs to the last: title memory is read there
  // only (a shader that sets a few words of a piece cost a read, a walk and a
  // write of all 64 KiB of it).
  const std::optional<usize> first = detail::first_difference(host, old);
  if (!first) return std::nullopt;
  const usize last = detail::last_difference(host, old).value_or(*first);
  const usize n = last + 1 - *first;
  const std::span<u8> stretch = host.subspan(*first, n);
  title.assign(n, 0);
  if (!read(*first, std::span<u8>(title))) return std::nullopt;
  // Title memory with the GPU's bytes put in; the copy takes the title's
  // bytes in turn (a title write after the read marks its page written, and
  // the copy's next refresh takes it).
  runs.clear();
  detail::merge_piece(stretch, old.subspan(*first, n), title, 0, runs);
  std::copy(title.begin(), title.end(), stretch.begin());
  if (runs.empty()) return std::nullopt;
  return first;
}

// ---- counts

// Shader-written bytes at risk, by kind (shadow.rs RACE): 0 declared ranges
// released while a flight in the air still declared them, 1 released twice
// by one landing, 2 snapshots given back with parts not yet taken, 3 unused,
// 4 compares or merges that found no snapshot, 5 merges left with title
// memory not there, 6 snapshot parts taken (for scale), 7 4 KiB pieces of our
// writes into title memory that failed. Counts one of kind `kind` and, the
// first eight times of each kind but 6, warns with `what()`.
namespace detail {
[[nodiscard]] bool race_counted(usize kind) noexcept;  // whether to warn
void race_warn(usize kind, std::string_view what);
}  // namespace detail
template <typename What>
void race(usize kind, What&& what) {
  if (detail::race_counted(kind)) detail::race_warn(kind, what());
}
// The counts of each kind since the last call (the report's line).
[[nodiscard]] std::array<u64, 8> take_races() noexcept;

// Of the shader-written ranges looked for on the CPU (copies not in the
// card's memory), since the last frame-rate line: 0 bytes snapshotted in
// windows outside buffers, 1 in title buffers' copies; 2 bytes compared in
// windows, 3 in buffers' copies, 4 of those in copies of 1 MiB or more; 5
// ranges compared in windows, 6 in buffers' copies.
void back_class_add(usize slot, u64 n) noexcept;
// For the frame-rate line: where the CPU's search for shader writes goes
// (per frame); nothing when nothing was looked for.
void back_line(f64 frames);

// Of Shadow::merge_under_writes: 0 pages compared, 1 changed runs put in, 2
// their bytes.
void merged_add(usize slot, u64 n) noexcept;
// Those counts since the last call.
[[nodiscard]] std::array<u64, 3> merged_stats() noexcept;

namespace detail {
// The groups `take_snapshots` runs as jobs: each part cut so that a group
// holds about kWideJob bytes; long ones cut, short ones together.
[[nodiscard]] std::vector<std::vector<SnapPart>> copy_groups(std::vector<SnapPart> parts);
// A job's part of a scan for find_pieces: the stretch [from, to) of scan
// `which`, its `place` among that scan's stretches.
struct ScanPart {
  Scan scan;
  usize which = 0;
  usize place = 0;
};
// The groups find_pieces runs as jobs: stretches cut where 64 KiB pieces of
// title memory end, about kWideJob bytes to a group.
[[nodiscard]] std::vector<std::vector<ScanPart>> scan_groups(std::span<const Scan> scans);
// The pieces of one stretch whose bytes differ.
[[nodiscard]] std::vector<Range> differing_pieces(const Scan& stretch);
// back_line's text, taking the counts; none when all are zero.
[[nodiscard]] std::optional<std::string> take_back_text(f64 frames);
// Tests: wide_run calls of more than one job (the submitting side's, then
// from behind) and jobs of another call run by a caller, since the start.
[[nodiscard]] std::array<u64, 3> wide_counts() noexcept;
}  // namespace detail

}  // namespace larp::gpu::shadow

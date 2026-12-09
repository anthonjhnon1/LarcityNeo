// What shaders wrote into host copies, found on the CPU and put back into
// title memory (port of larp-gpu shadow.rs at 06c7b857, in parts;
// `gpu/shadow.h` has the arithmetic, `gpu/shadow_table.h` the table).
//
// A submission's shaders may write ranges of copies in the PC's memory. Each
// such range's bytes are taken before the submission goes to the card (a
// snapshot), and after it ran the 64 KiB pieces whose bytes differ from the
// snapshot are what the shaders wrote. Of those, only the runs of bytes the
// card changed are stored into title memory: the title's threads may be
// writing the bytes between them.
//
// Here, the parts that need no `Shadow`:
//
// - the kept threads a submission's snapshots and compares are spread over
//   (`wide`, `wide_run`, `wide_behind`), in jobs of about kWideJob bytes
//   (`copy_jobs`);
// - the snapshots noted while a submission is prepared and taken together
//   once its refreshes are done (`note_snapshots`, `take_snapshots`,
//   `snapshots_noted_in`);
// - the compare that finds the differing pieces (`find_pieces`), the merge
//   of one piece (`back_piece`) and the store of its runs into title memory
//   (`store_runs`);
// - what can lose or spoil bytes shaders wrote (`race`, `RaceKind`).
//
// Not here yet: `Shadow` and its `writing`, `copy_back_with`,
// `relay_merge` and `copy_back_done`, which call these, and `find_all`,
// which reads a `Shadow`'s snapshot and calls `find_pieces`. Until host.rs
// and watch.rs are ported, the frame threads' start and the layer's writes
// into title memory go through `BackHooks`.
#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "larp/core/base.h"
#include "larp/gpu/shadow.h"

namespace larp::gpu::shadow {

// About this many bytes to a piece of work for `wide`.
inline constexpr usize kWideJob = usize{1} << 20;

// What the CPU's search for shader writes takes from host.rs and watch.rs.
struct BackHooks {
  // host::frame_thread: a kept thread of `wide` starts.
  void (*frame_thread)() = nullptr;
  // watch::our_write: the layer writes `[at, at + len)` of title memory;
  // `write(context)` does it, inside (the notices of a layer write and the
  // opening of the guarded blocks are made around it). None: `write` alone.
  void (*our_write)(usize at, usize len, void (*write)(void* context), void* context) = nullptr;
  // host::write_mapped: `len` bytes from `src` to title memory at `dst`.
  // None: a plain copy.
  void (*write_mapped)(u8* dst, const u8* src, usize len) = nullptr;
};
void set_back_hooks(const BackHooks& hooks) noexcept;

// A piece of work for `wide`.
using Job = std::move_only_function<void()>;

// Runs `jobs` on the kept threads and on this one, and returns when all of
// them are done. Fewer than two run here, one after the other. The jobs copy
// and compare memory; they do not throw.
void wide(std::vector<Job> jobs);
// `wide`, for the host's own work on host copies (a submission's refreshes,
// the merge of what shaders wrote to card copies).
void wide_run(std::vector<Job> jobs);
// The calling thread's calls of `wide` are counted apart from the submitting
// side's (the thread that lands flights).
void wide_behind() noexcept;
// Since the last call, of `wide` calls of more than one job: calls of the
// submitting side, their wall time and the time they waited for the kept
// threads after their own jobs (microseconds); the same for calls from
// behind; jobs of another call run by a caller.
[[nodiscard]] std::array<u64, 7> wide_stats() noexcept;

// A copy of `len` bytes from `src` to `dst` (addresses; the ranges do not
// overlap).
struct Copy {
  usize src = 0;
  usize dst = 0;
  usize len = 0;
  friend constexpr bool operator==(const Copy&, const Copy&) = default;
};
// `copies` as pieces of work of about kWideJob bytes each: long ones cut,
// short ones together, in order.
[[nodiscard]] std::vector<std::vector<Copy>> copy_groups(std::span<const Copy> copies);
// `copy_groups`, each group a job that makes its copies.
[[nodiscard]] std::vector<Job> copy_jobs(std::span<const Copy> copies);

// While a submission is prepared: its snapshots, noted to be taken with the
// others (shadow.rs's `writing` notes them). The memory of each stays where
// it is until its range is done with.
void note_snapshots(std::span<const Copy> copies);
// When a submission's refreshes are done and before its lists go to the
// card: takes the snapshots noted (on the kept threads).
void take_snapshots();
// How many snapshots noted and not yet taken have their destination in
// `[lo, hi)` (a snapshot given back with parts still noted: RaceKind::GivenBack).
[[nodiscard]] usize snapshots_noted_in(usize lo, usize hi);

// One range of a copy to look through: where the copy's bytes are, where its
// snapshot's are (holding the copy's bytes at the copy's offsets), the title
// address the copy starts at, and the offsets `[from, to)`. All zero: none.
struct Scan {
  usize data = 0;
  usize before = 0;
  usize start = 0;
  usize from = 0;
  usize to = 0;
};
// For each of `scans`, the 64 KiB pieces (cut at multiples of 64 KiB of title
// memory) of `[from, to)` whose bytes differ from the snapshot, as (offset,
// bytes) in order. On the kept threads, in jobs of about kWideJob bytes that
// hold whole pieces.
[[nodiscard]] std::vector<std::vector<Range>> find_pieces(std::span<const Scan> scans);
// The jobs' cuts `find_pieces` makes of `scans`: per job, (which scan,
// offsets `[from, to)`), in order.
[[nodiscard]] std::vector<std::vector<std::tuple<usize, usize, usize>>> find_cuts(std::span<const Scan> scans);

// What shadow.rs's `copy_back_with` does with a piece that differs from the
// snapshot: `host` is the copy's bytes there, `old` the snapshot's. From the
// first byte that differs to the last, title memory is read into `title`
// (scratch, sized to that stretch) by `read(offset of the stretch in the
// piece, into)`, the card's bytes are put in (`detail::merge_piece`) and
// `host` takes the result. The stretch's offset in the piece, with `runs`
// (scratch) holding the runs to store as offsets in the stretch (the bytes
// are `title`'s); none if nothing differs, nothing differs from title
// memory, or title memory is not there.
[[nodiscard]] std::optional<usize> back_piece(std::span<u8> host, std::span<const u8> old,
                                              std::vector<u8>& title, std::vector<Range>& runs,
                                              const std::function<bool(usize, std::span<u8>)>& read);

// Stores the runs of a merge into title memory: `runs` are (offset, bytes)
// in `bytes`, whose offset 0 is title address `start`, in order. One
// `BackHooks::our_write` over the runs' cover, from the first run's first
// byte to the last run's last, and inside it one `write_mapped` per run; the
// bytes between runs are not written. The bytes stored.
usize store_runs(usize start, std::span<const u8> bytes, std::span<const Range> runs);

// What can lose or spoil bytes shaders wrote between their submission and its
// landing (shadow.rs's RACE).
enum class RaceKind : u8 {
  // A declared range released by a landing flight while another flight
  // still in the air declared it too.
  ReleasedEarly = 0,
  // A range a landing flight would have released twice.
  ReleasedTwice = 1,
  // A snapshot given back with parts still noted for `take_snapshots`.
  GivenBack = 2,
  Unused = 3,
  // A landing's compare or merge of a declared range that found no snapshot.
  NoSnapshot = 4,
  // Pieces a landing's merge left because title memory was not there.
  TitleGone = 5,
  // Snapshot parts taken by `take_snapshots` (for scale; never said).
  SnapshotParts = 6,
  // 4 KiB pieces of the layer's writes into title memory that failed.
  WriteFailed = 7,
};
// Counts `by` of one of the kinds. The first eight times of each (but
// SnapshotParts), the count with this one, to be said; otherwise 0.
[[nodiscard]] u64 race_count(RaceKind kind, u64 by = 1) noexcept;
// Warns of one: its kind, its count and `what`.
void race_say(RaceKind kind, u64 count, const std::string& what);
// Counts one and, the first eight times of its kind, says it with `what()`.
template <typename What>
void race(RaceKind kind, What&& what) {
  if (const u64 count = race_count(kind)) race_say(kind, count, std::forward<What>(what)());
}
// Since the last call: each kind's count.
[[nodiscard]] std::array<u64, 8> race_stats() noexcept;

namespace detail {
// Tests: the noted snapshots dropped, the counts zeroed, no hooks. The kept
// threads stay.
void back_reset();
}  // namespace detail

}  // namespace larp::gpu::shadow

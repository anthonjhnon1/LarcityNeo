// Reads of title memory in place, without a call into the system, where we
// know the pages are readable before touching them (port of larp-gpu
// safecopy.rs at 06c7b857).
//
// A refresh reads title memory through the kernel (host's copy_mapped,
// ReadProcessMemory of our own process) so that a page that is not there (the
// runtime remapping it, a streamed texture's missing mips) makes the read fail
// instead of faulting. That is a system call per range: 19,592 a frame in the
// refresh phase of one run, and under Wine each one also takes the lock over
// the process's memory map.
//
// Here the bytes are copied by one `rep movsb` (src/gpu/safecopy_read.asm),
// only where the source is known readable, decided before the copy:
// - a range that lies whole in one of the title's heaps committed at their
//   reservation (regions::in_committed_heap), with nothing asked at all;
// - a range that views the runtime mapped show whole (titleviews::shown),
//   asked while the mapping holds still;
// - every 64 KiB block of the range view memory the write guards made
//   read-only themselves and the runtime has not remapped since
//   (watch's read_only_why), asked while the mapping holds still.
// Anything else goes through the kernel, as before.
//
// A vectored handler stays as a backstop: an access violation or in-page
// error at the routine's one copy instruction sends the thread to the failure
// return, and the kernel then reads the range. Guard pages and stack
// overflows are not taken.
//
// watch.rs (the guards, the mapping held still) is reached through
// SafecopyHooks until it is ported. Not ported: the diagnostics-only steps'
// counts by producer and their line; vmcalls' timing, which is the call alone
// without the `diagnostics` feature.
#pragma once

#include <array>

#include "larp/core/base.h"

namespace larp::gpu::safecopy {

// How a copy or fill step's first read of title memory went (`step`).
namespace how {
// In place: views the runtime mapped show every byte.
inline constexpr u8 kViews = 0;
// In place by the guards' rule (blocks read-only by our hand).
inline constexpr u8 kGuards = 1;
// Through the kernel: the destination is title memory (a title buffer copy
// on the CPU), which is only written through it.
inline constexpr u8 kTitleDst = 3;
// Through the kernel: views do not show every byte and the guards' rule
// says no.
inline constexpr u8 kNotShown = 4;
// Through the kernel: the runtime was changing the range's mapping.
inline constexpr u8 kChanging = 5;
// Through the kernel: the copy in place faulted (expected never).
inline constexpr u8 kFaulted = 6;
// In place: the source lies whole in a heap of the title's committed at its
// reservation, for the run.
inline constexpr u8 kHeaps = 7;
// No read of title memory (nothing to copy, or a diagnostics copy mode).
inline constexpr u8 kNone = 8;
}  // namespace how

// What safecopy takes from watch.rs.
struct SafecopyHooks {
  // watch::title_memory_reading_now(at, len): a hold on the mapping of the
  // range, which the runtime does not change until it is let go (null: the
  // runtime is changing it now, or waits to). Null hook: no hold can be had.
  void* (*watch_reading_now)(usize at, usize len) = nullptr;
  // The hold let go.
  void (*watch_reading_done)(void* held) = nullptr;
  // watch::read_only_why(at, len): 0 if every block is read-only by the
  // guards' hand; else why not (1 the guards' lock is held, 2 view memory
  // the guards know but not read-only now, 3 memory the guards do not
  // keep). Null hook: 3.
  u8 (*watch_read_only_why)(usize at, usize len) = nullptr;
};
void set_safecopy_hooks(const SafecopyHooks& hooks) noexcept;

// Copies `len` bytes of title memory at `src` to `dst` with the routine's one
// instruction and nothing asked first: for a source the caller knows
// committed (the fed heap's memory), or one that may be gone, where a failed
// read is the answer. False if a page faulted (part of `dst` may be
// written). `dst` is mapped writable memory of ours of `len` bytes.
[[nodiscard]] bool copy_known(const u8* src, u8* dst, usize len);
// Copies `len` bytes of title memory at `src` to `dst` in place; false if it
// did not (the source is not known readable, the runtime is changing the
// range's mapping): the caller then reads through the kernel.
[[nodiscard]] bool read(const u8* src, u8* dst, usize len);

// While it lives, reads of title memory on this thread are a copy or fill
// step's.
class Step {
 public:
  Step() noexcept;
  ~Step();
  Step(const Step&) = delete;
  Step& operator=(const Step&) = delete;
  // How the step's first read went (how::); how::kNone if none yet.
  [[nodiscard]] u8 how() const noexcept;
};
// Notes how a read went, if it is a step's first.
void step_read(u8 how) noexcept;

// Counts a read the kernel does: why 0 into title memory (a title buffer
// copy), 1 unused, 2 the runtime was changing the range's mapping, 3 the
// guards' lock was held, 4 view memory the guards know but do not hold
// read-only now, 5 memory the guards do not keep.
void not_in_place(usize why, usize len) noexcept;
// Since the last call: those reads by why, as (reads, bytes).
[[nodiscard]] std::array<std::array<u64, 2>, 6> take_not_in_place() noexcept;

// Fills the hooks of the modules that call into this one: HeapfeedHooks'
// safecopy_copy_known.
void install();

}  // namespace larp::gpu::safecopy

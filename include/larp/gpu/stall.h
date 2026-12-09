// What our threads are waiting for when the title stops making frames (port
// of larp-gpu stall.rs at 06c7b857).
//
// Each thread that waits at one of our locks or conditions notes what it
// waits for in a slot of its own (`doing`: a word, an address or number, and
// since when), and puts back what it noted before when the wait ends. The
// noting is a few atomic stores, made only where a thread is about to block,
// so it costs nothing on the paths that do not wait.
//
// A thread of ours (`start`) looks at the frame count every tenth of a
// second. When no frame has begun for LARP_STALL_S seconds (20 by default; 0
// turns it off) it says, once per stall and once more at three times that,
// every slot that is not idle: the thread (its id and name), what it waits
// for, where, and for how long; and the state of the locks it can look at
// without waiting (the guards' and the journal's: held or free, and the
// thread that last took each). At the second report every thread's stack is
// printed, once per run.
//
// host.rs and watch.rs are still the Rust's: host::tick, host::submitting_now
// and watch::locks_state go through StallHooks. Not ported: the profiler's
// zone of each note (the C++ Tracy layer is not vendored), and the
// diagnostics-only counts of notes and locks taken.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"

namespace larp::gpu::stall {

// What a thread is doing, as noted in its slot.
enum class Doing : u32 {
  Nothing = 0,   // nothing noted (running, or never waited)
  Idle,          // a kept thread with nothing to do (shadow's wide refresh)
  GuardsLock,    // waiting for the guards' lock (watch)
  JournalLock,   // waiting for the write-watch journal's lock
  ReadingWait,   // reading title memory in place while its mapping changes (the address)
  ChangeWait,    // the runtime waiting to change the mapping until reads in place end (the address)
  Handler,       // our handler of a write to a guarded block (the address)
  CardWait,      // waiting for the card (a fence)
  LineWait,      // waiting for the line of submissions sent ahead to move
  WideWait,      // waiting for the other threads' jobs of a wide refresh
  PipelineWait,  // waiting for a pipeline another thread makes
  PipelineMake,  // making a pipeline on this thread
};
// Its name as the report says it (the Rust's Debug).
[[nodiscard]] std::string_view name(Doing what) noexcept;

// What `doing` returns: puts the slot back as it was when it goes. Kept on
// the thread that made it.
class [[nodiscard]] Noted {
 public:
  Noted() = default;
  Noted(Noted&& other) noexcept;
  Noted& operator=(Noted&& other) noexcept;
  Noted(const Noted&) = delete;
  Noted& operator=(const Noted&) = delete;
  ~Noted();

 private:
  friend Noted doing(Doing what, u64 arg) noexcept;
  struct Before {
    u32 what;
    u64 arg, since;
  };
  void restore() noexcept;
  std::optional<Before> before_;
};

// Notes in this thread's slot that it is doing `what` (at `arg`) until what
// this returns goes. Threads past the 256th note nothing.
Noted doing(Doing what, u64 arg) noexcept;
// This thread took the guards' lock (0) or the journal's (1).
void took(usize which) noexcept;
// Starts the thread that watches for stalls, once (not at all with
// LARP_STALL_S=0).
void start();
// Keeps `dump` (the loader's dump_stacks) for the second report of a stall;
// the first one kept stays.
void stacks_with(void (*dump)()) noexcept;
// Says what every thread with a slot is waiting for, and the locks' state,
// under `why`: into stalls.log in LARP_DATA_DIR first, then the log.
void say(std::string_view why);

// watch.rs's locks_state: whether the guards' lock and the journal's are
// held, and what else it says.
struct LocksState {
  bool guards = false;
  bool journal = false;
  std::string text;
};

// What stall takes from host.rs and watch.rs.
struct StallHooks {
  void (*host_tick)() = nullptr;                 // host::tick
  std::string (*host_submitting_now)() = nullptr;  // host::submitting_now
  LocksState (*watch_locks_state)() = nullptr;   // watch::locks_state
};
void set_stall_hooks(const StallHooks& hooks) noexcept;

// Fills the hooks of the modules that call into this one: FrameHooks'
// stall_start, PipelineHooks' stall_doing and QueueHooks' stall_idle.
void install();

namespace detail {
// LARP_STALL_S's value in seconds: 20 when unset or not a number; blanks
// around it ignored.
[[nodiscard]] u64 parse_stall_s(std::optional<std::string_view> value) noexcept;
[[nodiscard]] Doing from(u32 n) noexcept;
// This thread's slot (its thread, what, arg, since), none if it has none.
struct Slot {
  u32 thread, what;
  u64 arg, since;
};
[[nodiscard]] std::optional<Slot> mine() noexcept;
// The thread that last took lock `which`, and when.
[[nodiscard]] std::array<u64, 2> taker(usize which) noexcept;
// The watcher's state between looks, and one look: 0 nothing, 1 say, 2 say
// and print the stacks.
struct Watch {
  u64 frame = 0;
  u64 since_ms = 0;
  u32 said = 0;
};
[[nodiscard]] u32 look(Watch& w, u64 frame, u64 now_ms, u64 after_s) noexcept;
// What `say` writes: the head, then a line for each waiting thread and
// queue.
[[nodiscard]] std::vector<std::string> report(std::string_view why);
}  // namespace detail

}  // namespace larp::gpu::stall

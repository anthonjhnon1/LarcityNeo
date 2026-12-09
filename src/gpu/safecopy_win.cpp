#include "larp/gpu/safecopy.h"

#include <windows.h>

#include <atomic>
#include <mutex>

#include "larp/gpu/heapfeed.h"
#include "larp/gpu/regions.h"
#include "larp/gpu/titleviews.h"

extern "C" {
// src/gpu/safecopy_read.asm.
larp::u32 larp_gpu_safecopy_read(larp::u8* dst, const larp::u8* src, larp::usize len);
extern const larp::u8 larp_gpu_safecopy_at;
extern const larp::u8 larp_gpu_safecopy_fault;
}

namespace larp::gpu::safecopy {

namespace {

std::mutex g_hooks_mu;
SafecopyHooks g_hooks;

SafecopyHooks hooks() {
  const std::lock_guard lock(g_hooks_mu);
  return g_hooks;
}

// The system passes the exception being dispatched and the faulting thread's
// context; only a thread that faulted on our copy instruction is moved, to
// the routine's failure return.
LONG CALLBACK on_fault(EXCEPTION_POINTERS* info) {
  const DWORD code = info->ExceptionRecord->ExceptionCode;
  if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
  CONTEXT* const context = info->ContextRecord;
  if (context->Rip != reinterpret_cast<DWORD64>(&larp_gpu_safecopy_at)) return EXCEPTION_CONTINUE_SEARCH;
  // Not expected (the source is known readable, the destination is ours):
  // the kernel reads the range, as it would have.
  context->Rip = reinterpret_cast<DWORD64>(&larp_gpu_safecopy_fault);
  return EXCEPTION_CONTINUE_EXECUTION;
}

void install_handler() {
  static std::once_flag once;
  std::call_once(once, [] { AddVectoredExceptionHandler(1, &on_fault); });
}

bool in_place(const u8* src, u8* dst, usize len) { return larp_gpu_safecopy_read(dst, src, len) == 0; }

// Outside a step.
constexpr u8 kNotStep = 0xFF;
// In a copy or fill step: how::kNone until its first read says how it went;
// kNotStep outside one.
thread_local u8 t_step = kNotStep;

std::array<std::array<std::atomic<u64>, 2>, 6> g_not_in_place{};

// A hold on the mapping of a range, let go with the object.
class Held {
 public:
  Held(void* held, void (*done)(void*)) noexcept : held_(held), done_(done) {}
  ~Held() {
    if (held_ != nullptr && done_ != nullptr) done_(held_);
  }
  Held(const Held&) = delete;
  Held& operator=(const Held&) = delete;
  [[nodiscard]] bool held() const noexcept { return held_ != nullptr; }

 private:
  void* held_;
  void (*done_)(void*);
};

}  // namespace

void set_safecopy_hooks(const SafecopyHooks& hooks_) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = hooks_;
}

Step::Step() noexcept { t_step = how::kNone; }
Step::~Step() { t_step = kNotStep; }
u8 Step::how() const noexcept { return t_step; }

void step_read(u8 how_) noexcept {
  if (t_step == how::kNone) t_step = how_;
}

void not_in_place(usize why, usize len) noexcept {
  g_not_in_place[why][0].fetch_add(1, std::memory_order_relaxed);
  g_not_in_place[why][1].fetch_add(len, std::memory_order_relaxed);
}

std::array<std::array<u64, 2>, 6> take_not_in_place() noexcept {
  std::array<std::array<u64, 2>, 6> out{};
  for (usize i = 0; i < 6; ++i)
    for (usize j = 0; j < 2; ++j) out[i][j] = g_not_in_place[i][j].exchange(0, std::memory_order_relaxed);
  return out;
}

bool copy_known(const u8* src, u8* dst, usize len) {
  install_handler();
  // `dst` is the caller's mapped writable memory of `len` bytes; a fault
  // reading the source goes to the failure return.
  return in_place(src, dst, len);
}

bool read(const u8* src, u8* dst, usize len) {
  install_handler();
  const usize at = reinterpret_cast<usize>(src);
  // A heap the title committed at its reservation: no view of the runtime's,
  // so nothing there is remapped or guarded and neither is asked.
  if (regions::in_committed_heap(at, len)) {
    const bool done = in_place(src, dst, len);
    step_read(done ? how::kHeaps : how::kFaulted);
    return done;
  }
  const SafecopyHooks h = hooks();
  // While the runtime cannot change what the range shows; if it is changing
  // it now, the kernel reads it (and waits for it there).
  const Held held(h.watch_reading_now != nullptr ? h.watch_reading_now(at, len) : nullptr, h.watch_reading_done);
  if (!held.held()) {
    not_in_place(2, len);
    step_read(how::kChanging);
    return false;
  }
  // A source that views the runtime mapped show whole, asked while the
  // mapping holds still: a step's or any other reader's.
  u8 taken = how::kViews;
  if (!titleviews::shown(at, len)) {
    // Known readable, asked while the mapping holds still.
    const u8 why = h.watch_read_only_why != nullptr ? h.watch_read_only_why(at, len) : 3;
    if (why != 0) {
      not_in_place(2 + usize{why}, len);
      step_read(how::kNotShown);
      return false;
    }
    taken = how::kGuards;
  }
  // The source's pages are committed and read-only by our hand, or shown by
  // views the runtime mapped committed, and stay committed while `held` is
  // held.
  const bool done = in_place(src, dst, len);
  step_read(done ? taken : how::kFaulted);
  return done;
}

void install() {
  heapfeed::HeapfeedHooks h = heapfeed::heapfeed_hooks();
  h.safecopy_copy_known = [](const u8* src, u8* dst, usize len) { return copy_known(src, dst, len); };
  heapfeed::set_heapfeed_hooks(h);
}

}  // namespace larp::gpu::safecopy

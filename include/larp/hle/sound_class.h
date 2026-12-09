// The sound threads in Windows' multimedia class for them ("Pro Audio",
// MMCSS), behind LARP_SOUND_THREADS (larp/hle/perf_switch.h; off by
// default). After upstream larp #2022, for the threads this runtime can
// name: its XMA decoder, the title's mixer thread (where it first advances
// an XMA read) and the thread that queues APU commands.
//
// Why: on a CPU whose cores are all busy the title's mixer, a few ordinary
// threads among dozens (the title puts a dozen of its own at
// THREAD_PRIORITY_HIGHEST), waits its turn for a core and hands the host its
// sound late: upstream counted 130 to 190 output gaps of 10 ms or more in
// 10 s on a 6-core PC. The class schedules its threads ahead of ordinary
// ones for the short runs a mixer makes.
//
// Pacing-thread detection from #2022: a title thread that sleeps 1-2 ms
// 600 consecutive times while under 30% busy joins the Pro Audio class
// automatically when LARP_SOUND_THREADS is on. Note that a thread whose
// priority the title sets after joining keeps the class but takes that priority.
#pragma once

#include <windows.h>

#include <format>

#include "larp/core/base.h"
#include "larp/core/log.h"
#include "larp/hle/perf_switch.h"

namespace larp::hle::sound_class {

// Puts the calling thread in the class, once a thread; a no-op with the
// switch off. `who` is for the log. Returns whether the thread is in it.
inline bool join(const char* who) noexcept {
  // 0 not asked, 1 not in the class, 2 in it.
  thread_local u8 state = 0;
  if (state != 0) return state == 2;
  state = 1;
  if (!perfsw::sound_threads.on()) return false;
  using Set = HANDLE(WINAPI*)(const wchar_t*, DWORD*);
  static const Set set = [] {
    const HMODULE avrt = ::LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return avrt == nullptr ? Set{nullptr} : reinterpret_cast<Set>(::GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"));
  }();
  DWORD task = 0;
  const HANDLE joined = set != nullptr ? set(L"Pro Audio", &task) : nullptr;
  if (joined != nullptr) state = 2;
  // The handle is the thread's for its life (the class ends with the thread).
  log_text(joined != nullptr ? Level::Info : Level::Warn, "larp_hle::sound",
           joined != nullptr
               ? std::format("sound threads: {} (thread {}) is in the Pro Audio class, at priority {} "
                             "(LARP_SOUND_THREADS)",
                             who, ::GetCurrentThreadId(), ::GetThreadPriority(::GetCurrentThread()))
               : std::format("sound threads: {} (thread {}) could not join the Pro Audio class (error {}); it runs "
                             "as before",
                             who, ::GetCurrentThreadId(), ::GetLastError()));
  return joined != nullptr;
}

inline constexpr u32 kPacingMaxSleepMs = 2;
inline constexpr u32 kPacingThreshold = 600;
inline constexpr u64 kPacingMaxBusyPermille = 300;  // < 30% CPU busy

/// Per-thread state machine detecting a short-sleep audio/pacing loop
/// (600 consecutive 1-2 ms sleeps while spending < 30% of wall time running).
struct PacingDetector {
  u32 short_sleeps = 0;
  u64 total_sleep_ns = 0;
  u64 total_work_ns = 0;
  u64 last_wake_ns = 0;
  bool decided = false;

  [[nodiscard]] bool observe(u32 requested_ms, u64 before_sleep_ns, u64 after_sleep_ns) noexcept {
    if (decided) return false;
    if (requested_ms == 0 || requested_ms > kPacingMaxSleepMs) {
      short_sleeps = 0;
      total_sleep_ns = 0;
      total_work_ns = 0;
      last_wake_ns = after_sleep_ns;
      return false;
    }
    if (last_wake_ns != 0 && before_sleep_ns >= last_wake_ns) {
      total_work_ns += (before_sleep_ns - last_wake_ns);
    }
    if (after_sleep_ns >= before_sleep_ns) {
      total_sleep_ns += (after_sleep_ns - before_sleep_ns);
    }
    last_wake_ns = after_sleep_ns;
    ++short_sleeps;
    if (short_sleeps < kPacingThreshold) return false;

    const u64 total_ns = total_work_ns + total_sleep_ns;
    if (total_ns > 0 && total_work_ns * 1000ULL < total_ns * kPacingMaxBusyPermille) {
      decided = true;
      return true;
    }
    short_sleeps = 0;
    total_sleep_ns = 0;
    total_work_ns = 0;
    return false;
  }
};

/// Records a title `Sleep(ms)` on the calling thread; joins the Pro Audio class
/// once the thread matches the pacing-thread heuristic (no-op when
/// `LARP_SOUND_THREADS` is off).
inline bool observe_sleep(u32 ms, u64 before_sleep_ns, u64 after_sleep_ns) noexcept {
  if (!perfsw::sound_threads.on()) return false;
  thread_local PacingDetector detector;
  if (detector.observe(ms, before_sleep_ns, after_sleep_ns)) {
    return join("pacing thread");
  }
  return false;
}

}  // namespace larp::hle::sound_class

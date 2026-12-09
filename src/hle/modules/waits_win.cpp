// The title's `Sleep` (port of larp-hle modules/waits.rs).
#include "larp/hle/modules/waits.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/runtime.h"
#include "larp/hle/sound_class.h"

#if defined(_MSC_VER)
#define LARP_HLE_NOINLINE __declspec(noinline)
#define LARP_HLE_RETURN_ADDRESS() reinterpret_cast<::larp::uptr>(_ReturnAddress())
#else
#define LARP_HLE_NOINLINE [[gnu::noinline]]
#define LARP_HLE_RETURN_ADDRESS() reinterpret_cast<::larp::uptr>(__builtin_return_address(0))
#endif

namespace larp::hle::waits {

namespace {

void host_sleep(u32 ms) { ::Sleep(ms); }

// `Sleep(ms)` called from `caller`.
void sleep_from(u32 ms, uptr caller) {
  // An offset past the image's end is a caller above the title, and reads
  // as one.
  uptr place = 0;
  if (const std::optional<uptr> base = runtime::main_image(); base && caller >= *base) place = caller - *base;
  const bool track_pacing = perfsw::sound_threads.on();
  const u64 before_ns = track_pacing ? thread::now_ns() : 0;
  title_sleep(place, ms, &host_sleep);
  if (track_pacing) {
    (void)sound_class::observe_sleep(ms, before_ns, thread::now_ns());
  }
}

// A decimal `u32` as Rust's `str::parse`: digits with an optional `+`, no
// overflow.
std::optional<u32> parse_u32(std::string_view text) noexcept {
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; };
  while (!text.empty() && space(text.front())) text.remove_prefix(1);
  while (!text.empty() && space(text.back())) text.remove_suffix(1);
  if (!text.empty() && text.front() == '+') text.remove_prefix(1);
  if (text.empty()) return std::nullopt;
  u64 value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    value = value * 10 + static_cast<u64>(c - '0');
    if (value > 0xFFFF'FFFFull) return std::nullopt;
  }
  return static_cast<u32>(value);
}

// The spin window: fixed the first time it is asked for, before the title's
// imports are resolved.
u32 wait_spin_us() {
  static const u32 spin_us = [] {
    const char* const value = std::getenv("LARP_WAIT_SPIN_US");
    const std::optional<std::string> raw = value != nullptr ? std::optional<std::string>(value) : std::nullopt;
    const std::optional<u32> requested = raw ? parse_u32(*raw) : std::nullopt;
    const u32 spin = parse_wait_spin_us(raw ? std::optional<std::string_view>(*raw) : std::nullopt);
    if (requested) {
      if (*requested > kMaxWaitSpinUs) {
        LARP_LOG(Warn, "hle.waits", "LARP_WAIT_SPIN_US was clamped", log_arg("requested_us", *requested),
                 log_arg("max_us", kMaxWaitSpinUs));
      }
    } else if (raw) {
      LARP_LOG(Warn, "hle.waits", "invalid LARP_WAIT_SPIN_US; wait polling remains disabled");
    }
    if (spin != 0) {
      LARP_LOG(Info, "hle.waits", "opt-in title wait polling enabled (non-alertable single-object waits)",
               log_arg("spin_us", spin));
    }
    return spin;
  }();
  return spin_us;
}

}  // namespace

namespace detail {

u64 now_ns() noexcept {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void spin_pause() noexcept {
#if defined(_MSC_VER)
  _mm_pause();
#else
  __builtin_ia32_pause();
#endif
}

}  // namespace detail

u32 parse_wait_spin_us(std::optional<std::string_view> raw) noexcept {
  const std::optional<u32> value = raw ? parse_u32(*raw) : std::nullopt;
  return std::min(value.value_or(0), kMaxWaitSpinUs);
}

u32 WaitForSingleObject(void* handle, u32 timeout_ms) {
  return wait_with_spin(timeout_ms, wait_spin_us(),
                        [&](u32 timeout) -> u32 { return ::WaitForSingleObject(handle, timeout); });
}

u32 WaitForSingleObjectEx(void* handle, u32 timeout_ms, i32 alertable) {
  return wait_ex_with_spin(timeout_ms, wait_spin_us(), alertable, [&](u32 timeout, i32 alert) -> u32 {
    return ::WaitForSingleObjectEx(handle, timeout, alert);
  });
}

// The Rust is a naked function that reads the return address off the stack
// before any frame of ours; here the compiler hands it over. Never inlined,
// so the address is always the title's call site.
LARP_HLE_NOINLINE void Sleep(u32 ms) { sleep_from(ms, LARP_HLE_RETURN_ADDRESS()); }

HleModule module_with(u32 spin_us) {
  static constexpr std::string_view kDlls[] = {"kernel32.dll", "kernelbase.dll", "api-ms-win-core-synch-*"};
  HleModule module{"waits", kDlls, {LARP_HLE_EXPORT(Sleep)}};
  // The waits are not hooked at all unless asked for: by default no wait
  // gains a branch or a read.
  if (spin_us != 0) {
    module.exports.push_back(LARP_HLE_EXPORT(WaitForSingleObject));
    module.exports.push_back(LARP_HLE_EXPORT(WaitForSingleObjectEx));
  }
  return module;
}

HleModule module() { return module_with(wait_spin_us()); }

}  // namespace larp::hle::waits

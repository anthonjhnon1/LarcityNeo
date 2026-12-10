// Port of larp-hle mousehook.rs at 06c7b857 (see mousehook.h). Log lines keep
// the Rust's text; what it wrote into the sentence is a field here.
#include "larp/hle/mousehook.h"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/log.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "larp/loader/callhook.h"

#include <windows.h>

namespace larp::hle::mousehook {

namespace {

namespace mouse = gameinput::mouse;
using callhook::Regs;
using detail::ptr_ok;

constexpr usize PREFERRED = 0x1'4000'0000;
constexpr usize LOOK_PULL = 0x00e4'e3d0;
constexpr std::array<u8, 8> LOOK_PULL_PROLOGUE = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53};

constexpr usize ENGINE_TIME_MS = 0x0abb'ef40;
constexpr usize UI_FRONTEND_ACTIVE = 0x0984'8c01;
constexpr usize USER_PAUSE = 0x0abb'e2e0;
constexpr usize MENU_PAUSE = 0x0abb'e2e1;
constexpr usize SYS_PAUSE = 0x0744'6278;
constexpr usize LOCAL_PLAYER = 0x0ab5'6e38;
constexpr usize UI_HUD_MGR = 0x0999'abd8;

constexpr u32 HUD_QUICK_SELECT = 0x2c79'0e9c;  // joaat("hud_quick_select"): weapon / equipment / radio wheel
constexpr u32 HUD_PAUSE_MENU = 0x01c4'6ad2;    // joaat("pause_menu")
constexpr u32 HUD_SHOP_MENU = 0x4ce0'2008;     // joaat("shop_menu")

/// Radians per mouse count at `sensitivity = 1.0` (Darner's default).
constexpr float DEFAULT_CAMERA_SENS = 0.0015f;
/// The camera counts as live while the title asked for it this recently.
constexpr u64 LIVE_US = 100'000;
/// A second look camera that asks within this time gets the same motion.
constexpr u64 BLEND_US = 1'500;
/// Maximum age of the cached radial-wheel hint before a live HUD check.
constexpr u64 RADIAL_HINT_MAX_AGE_US = 50'000;

/// The image, once the look hook is in (0: not hooked).
std::atomic<uptr> g_base{0};
std::atomic<uptr> g_after{0};
/// The radial-wheel flag as the 8 ms poll last saw it, so `look_returned`
/// does not walk the HUD table on the camera's thread.
std::atomic<bool> g_radial_cached{false};
std::atomic<u64> g_radial_cached_us{0};
/// Mouse counts not yet given to the camera.
std::atomic<i32> g_cam_dx{0};
std::atomic<i32> g_cam_dy{0};
/// When the title last asked for the camera (µs since the start; 0: never).
std::atomic<u64> g_last_look_us{0};
/// (block, when, dx, dy) of the last hand-out, for the second camera.
struct Latch {
  uptr block = 0;
  u64 us = 0;
  i32 dx = 0;
  i32 dy = 0;
};
std::mutex g_latch_mutex;
Latch g_latch;

/// Calls of `look_pull` under way on this thread: (real return, block).
thread_local std::vector<std::pair<u64, u64>> t_look_calls;

constexpr u64 sat_sub(u64 a, u64 b) noexcept { return a > b ? a - b : 0; }

u64 now_us() noexcept {
  static const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  return static_cast<u64>(
             std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()) +
         1;
}

template <class T>
T rd(u64 at) noexcept {
  T v;
  std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uptr>(at)), sizeof v);
  return v;
}

template <class T>
void wr(u64 at, T v) noexcept {
  std::memcpy(reinterpret_cast<void*>(static_cast<uptr>(at)), &v, sizeof v);
}

/// An environment variable's text; nullopt when unset.
std::optional<std::string> env_text(const char* name) {
  char buffer[256];
  const DWORD n = GetEnvironmentVariableA(name, buffer, sizeof buffer);
  if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
  if (n >= sizeof buffer) return std::nullopt;
  return std::string(buffer, n);
}

/// The direct camera is on by default while mouse and keyboard is on, unless
/// `LARP_MOUSE_CAMERA` opts out.
bool wanted() {
  static const bool on = [] {
    const auto v = env_text("LARP_MOUSE_CAMERA");
    return mouse::mnk_enabled() &&
           detail::parse_direct_camera(v ? std::optional<std::string_view>(*v) : std::nullopt);
  }();
  return on;
}

/// Radians per count at `sensitivity = 1.0` (`LARP_MOUSE_CAMERA_SENS`).
float camera_sens() {
  static const float sens = [] {
    const auto v = env_text("LARP_MOUSE_CAMERA_SENS");
    return detail::camera_sens(v ? std::optional<std::string_view>(*v) : std::nullopt);
  }();
  return sens;
}

/// The mapped image's size, from its headers.
usize image_size(uptr base) noexcept {
  const uptr nt = base + rd<u32>(base + 0x3c);
  return rd<u32>(nt + 0x50);
}

bool cached_radial_wheel_active() {
  const u64 last = g_radial_cached_us.load(std::memory_order_acquire);
  if (last != 0 && sat_sub(now_us(), last) <= RADIAL_HINT_MAX_AGE_US) {
    return g_radial_cached.load(std::memory_order_relaxed);
  }
  return is_radial_wheel_active();
}

/// The motion since the last hand-out; repeated for the second camera that
/// asks within BLEND_US. Motion gathered while the camera was not asked for
/// (menus, the map) is dropped, so the view does not jump afterwards.
std::pair<i32, i32> take_motion(uptr block) {
  const u64 now = now_us();
  const u64 last = g_last_look_us.exchange(now, std::memory_order_relaxed);
  const std::lock_guard lock(g_latch_mutex);
  if (block != g_latch.block && g_latch.block != 0 && sat_sub(now, g_latch.us) < BLEND_US) {
    return {g_latch.dx, g_latch.dy};
  }
  i32 dx = g_cam_dx.exchange(0, std::memory_order_acq_rel);
  i32 dy = g_cam_dy.exchange(0, std::memory_order_acq_rel);
  if (last == 0 || sat_sub(now, last) >= LIVE_US) {
    dx = 0;
    dy = 0;
  }
  g_latch = Latch{block, now, dx, dy};
  return {dx, dy};
}

void look_entered(Regs* regs) {
  const u64 block = regs->rcx;
  if (!ptr_ok(block)) return;
  t_look_calls.emplace_back(regs->ret, block);
  regs->ret = g_after.load(std::memory_order_relaxed);
}

void look_returned(u64, u64* slot) {
  if (t_look_calls.empty()) {
    // The Rust's `hook_return_lost`: the real return address is gone.
    LARP_LOG(Error, "mousehook", "the return of a hooked call was lost: the mouse look hook (mousehook)");
    std::abort();
  }
  const auto [ret, block] = t_look_calls.back();
  t_look_calls.pop_back();
  *slot = ret;

  if (!mouse::mouse_captured()) {
    clear_motion();
    g_last_look_us.store(now_us(), std::memory_order_relaxed);
    return;
  }
  if (cached_radial_wheel_active() || mouse::right_stick_mouse_active()) {
    clear_motion();
    // Kept fresh while the title calls the look, so letting go of Alt, a drag
    // or the radial wheel hands back to camera_live() at once, without a poll
    // through the stick filter first (upstream 9112afa7).
    g_last_look_us.store(now_us(), std::memory_order_relaxed);
    return;
  }
  const auto [dx, dy] = take_motion(static_cast<uptr>(block));
  if (dx == 0 && dy == 0) return;
  const uptr base = g_base.load(std::memory_order_relaxed);
  const float sens = camera_sens() * mouse::camera_look_sensitivity();
  const bool invert_y = mouse::look_invert_y();
  // `block` is the live `LookInputBlock` whose callee just filled
  // +0x00..+0x38; `base + ENGINE_TIME_MS` lies inside mapped `.data`.
  const float zoom_x = rd<float>(block + 0x30);
  const float zoom_y = rd<float>(block + 0x34);
  const float sx = std::isfinite(zoom_x) && zoom_x >= 0.02f && zoom_x <= 2.0f ? zoom_x : 1.0f;
  const float sy = std::isfinite(zoom_y) && zoom_y >= 0.02f && zoom_y <= 2.0f ? zoom_y : 1.0f;
  // Z up, right handed: the mouse right (+dx) turns clockwise (-heading),
  // the mouse up (-dy) raises the pitch.
  const float dh = -static_cast<float>(dx) * sens * sx;
  const float dp = (invert_y ? static_cast<float>(dy) : -static_cast<float>(dy)) * sens * sy;
  const float cur_h = rd<float>(block);
  const float cur_p = rd<float>(block + 0x04);
  wr<float>(block, std::isfinite(cur_h) ? cur_h + dh : dh);
  wr<float>(block + 0x04, std::isfinite(cur_p) ? cur_p + dp : dp);
  // The block's "looked lately" fields, as a stick that moved.
  const u32 now_ms = rd<u32>(base + ENGINE_TIME_MS);
  wr<float>(block + 0x8c, 1.0f);
  wr<u32>(block + 0x90, now_ms);
  wr<u8>(block + 0x94, 1);
}

/// The HUD table, when it is there: (entries, count).
std::optional<std::pair<u64, usize>> hud_table(uptr base) noexcept {
  // `base + UI_HUD_MGR` lies in the known build's `.data`; the manager is
  // checked before it is read through.
  const u64 mgr = rd<u64>(base + UI_HUD_MGR);
  if (!ptr_ok(mgr)) return std::nullopt;
  const u64 entries = rd<u64>(mgr + 0x20);
  const usize count = rd<u16>(mgr + 0x28);
  if (count >= 1 && count <= 4096 && ptr_ok(entries)) return std::pair{entries, count};
  return std::nullopt;
}

}  // namespace

namespace detail {

bool parse_direct_camera(std::optional<std::string_view> value) {
  if (!value) return true;
  std::string v;
  for (const char c : *value) v.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; };
  while (!v.empty() && space(v.back())) v.pop_back();
  usize start = 0;
  while (start < v.size() && space(v[start])) ++start;
  const std::string_view t = std::string_view(v).substr(start);
  if (t.empty()) return true;
  return !(t == "0" || t == "off" || t == "false" || t == "no" || t == "stick" || t == "emulated");
}

float camera_sens(std::optional<std::string_view> value) noexcept {
  if (!value) return DEFAULT_CAMERA_SENS;
  std::string_view t = *value;
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; };
  while (!t.empty() && space(t.back())) t.remove_suffix(1);
  while (!t.empty() && space(t.front())) t.remove_prefix(1);
  if (!t.empty() && t.front() == '+') t.remove_prefix(1);
  float v = 0.0f;
  const auto r = std::from_chars(t.data(), t.data() + t.size(), v);
  if (r.ec != std::errc{} || r.ptr != t.data() + t.size()) return DEFAULT_CAMERA_SENS;
  if (std::isfinite(v) && v >= 0.00005f && v <= 0.05f) return v;
  return DEFAULT_CAMERA_SENS;
}

bool hud_comp_visible(uptr base, u64 entries, usize count, u32 hash) noexcept {
  usize lo = 0;
  usize hi = count;
  while (lo < hi) {
    const usize mid = lo + (hi - lo) / 2;
    const u64 entry = entries + mid * 16;
    const u32 entry_hash = rd<u32>(entry);
    if (entry_hash < hash) {
      lo = mid + 1;
    } else if (entry_hash > hash) {
      hi = mid;
    } else {
      // Each pointer is checked before it is read through.
      const u64 comp = rd<u64>(entry + 8);
      if (!ptr_ok(comp)) return false;
      const u64 vtbl = rd<u64>(comp);
      if (!ptr_ok(vtbl) || rd<u64>(vtbl + 0x28) != static_cast<u64>(base + HUD_STD_STATE_VFN)) return false;
      if (rd<u8>(comp + 0x3a) != 2 || rd<u16>(comp + 0x38) != 0) return false;
      const u32 vis = rd<u32>(comp + 0x34);
      return (vis & 2) != 0 || (vis & 1) == 0;
    }
  }
  return false;
}

}  // namespace detail

bool active() noexcept { return g_base.load(std::memory_order_acquire) != 0; }

bool refresh_radial_wheel_cache() {
  const bool open = is_radial_wheel_active();
  g_radial_cached.store(open, std::memory_order_relaxed);
  g_radial_cached_us.store(now_us(), std::memory_order_release);
  return open;
}

void add_motion(i32 dx, i32 dy) noexcept {
  if (g_base.load(std::memory_order_relaxed) != 0) {
    g_cam_dx.fetch_add(dx, std::memory_order_relaxed);
    g_cam_dy.fetch_add(dy, std::memory_order_relaxed);
  }
}

void clear_motion() noexcept {
  g_cam_dx.store(0, std::memory_order_relaxed);
  g_cam_dy.store(0, std::memory_order_relaxed);
}

bool camera_live() {
  if (g_base.load(std::memory_order_relaxed) == 0 || mouse::right_stick_mouse_active()) return false;
  const u64 last = g_last_look_us.load(std::memory_order_relaxed);
  return last != 0 && sat_sub(now_us(), last) < LIVE_US && !cached_radial_wheel_active();
}

bool is_radial_wheel_active() {
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0) return false;
  // The base is set only for the known build; the RVAs lie in its `.data`.
  if (rd<u8>(base + UI_FRONTEND_ACTIVE) != 0 || rd<u8>(base + USER_PAUSE) != 0 || rd<u8>(base + MENU_PAUSE) != 0 ||
      rd<u8>(base + SYS_PAUSE) != 0 || rd<u64>(base + LOCAL_PLAYER) == 0) {
    return false;
  }
  if (const auto table = hud_table(base)) {
    const auto [entries, count] = *table;
    if (detail::hud_comp_visible(base, entries, count, HUD_PAUSE_MENU) ||
        detail::hud_comp_visible(base, entries, count, HUD_SHOP_MENU)) {
      return false;
    }
    return detail::hud_comp_visible(base, entries, count, HUD_QUICK_SELECT);
  }
  return false;
}

void install(uptr base) {
  if (!wanted()) return;
  std::array<u8, 8> found{};
  const bool inside = LOOK_PULL + found.size() <= image_size(base);
  if (inside) std::memcpy(found.data(), reinterpret_cast<const void*>(base + LOOK_PULL), found.size());
  if (!inside || found != LOOK_PULL_PROLOGUE) {
    std::string bytes;
    if (inside) {
      for (const u8 b : found) bytes += std::format("{}{}", bytes.empty() ? "" : ", ", b);
    }
    LARP_LOG(Warn, "mousehook",
             "mouse camera: the title's look function differs (another build?): the mouse stays on the right stick",
             log_arg("found", "[" + bytes + "]"));
    return;
  }
  const Result<uptr> stub = callhook::after_stub(look_returned);
  if (!stub) {
    LARP_LOG(Warn, "mousehook", "mouse camera: no direct camera (after_stub failed)",
             log_arg("error", errc_text(stub.error().code)));
    return;
  }
  g_after.store(*stub, std::memory_order_relaxed);
  g_base.store(base, std::memory_order_release);
  // The caller's promise; `hook_entry` checks the 8-byte prologue again.
  const Result<void> hooked = callhook::hook_entry(base + LOOK_PULL, LOOK_PULL_PROLOGUE, look_entered);
  if (hooked) {
    LARP_LOG(Info, "mousehook", "mouse camera: direct 1:1 camera hook installed (LARP_MOUSE_CAMERA=direct)",
             log_arg("at", std::format("{:#x}", PREFERRED + LOOK_PULL)), log_arg("radians_per_count", camera_sens()));
  } else {
    g_base.store(0, std::memory_order_release);
    LARP_LOG(Warn, "mousehook", "mouse camera: hook not placed; the mouse stays on the right stick",
             log_arg("error", errc_text(hooked.error().code)));
  }
}

}  // namespace larp::hle::mousehook

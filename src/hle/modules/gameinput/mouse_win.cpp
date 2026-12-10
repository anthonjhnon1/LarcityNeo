// Mouse and keyboard as a pad: the engine half of the port of larp-hle
// modules/gameinput/mouse.rs at 06c7b857 (see the header). Log lines keep
// the Rust's text and target; its fields are written into the line as the
// Rust's log shows them.
#include "larp/hle/modules/gameinput/mouse.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/hle/mapmouse.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/mousehook.h"
#include "larp/hle/runtime.h"
#include "larp/hle/vehicle.h"

#include <windows.h>

namespace larp::hle::gameinput::mouse {

namespace {

using detail::BUTTON_LEFT;
using detail::BUTTON_MIDDLE;
using detail::BUTTON_RIGHT;
using detail::BUTTON_X1;
using detail::BUTTON_X2;
using detail::OsCall;
using detail::OsOp;

/// The released build's log target for these lines.
constexpr char kModule[] = "larp_hle::modules::gameinput::mouse";

constexpr bool is_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

/// An environment variable's text (UTF-8); nullopt when unset.
std::optional<std::string> env_text(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need == 0) return std::nullopt;
  std::wstring value(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
  if (got >= need) return std::nullopt;
  value.resize(got);
  return path_text(Path(value));
}

/// `first`, else `second` (the variable's older name).
std::optional<std::string> env_either(const wchar_t* first, const wchar_t* second) {
  if (auto v = env_text(first)) return v;
  return env_text(second);
}

/// A file's bytes; nullopt when it cannot be read.
std::optional<std::vector<u8>> read_bytes(const Path& path) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::nullopt;
  std::vector<u8> out;
  std::array<u8, 4096> buf{};
  for (;;) {
    DWORD n = 0;
    if (ReadFile(file, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == 0) {
      CloseHandle(file);
      return std::nullopt;
    }
    if (n == 0) break;
    out.insert(out.end(), buf.data(), buf.data() + n);
  }
  CloseHandle(file);
  return out;
}

constexpr u64 sat_sub(u64 a, u64 b) noexcept { return a > b ? a - b : 0; }

// ---------------------------------------------------------------------------
// State.
// ---------------------------------------------------------------------------

std::atomic<i32> g_raw_dx{0};
std::atomic<i32> g_raw_dy{0};
std::atomic<i32> g_wheel_accum{0};
// The mouse buttons from the window's messages. The bits under
// kPressedShift are the buttons held now; the same bits above it are the
// buttons that went down since the last poll, so a click whose up message
// came before the poll (the window's messages handled in a burst after a
// stall) still shows down to it once. One word, so a down message and a poll
// can't interleave (upstream 7b047157, 0d490f4b).
std::atomic<u32> g_mouse_buttons{0};
constexpr u32 kPressedShift = 16;
constexpr u32 kHeld = (1u << kPressedShift) - 1;
// The poll after a wheel notch's press shows none (wheel_press).
std::atomic<bool> g_wheel_gap{false};
// Wheel notches kept for later presses: a quick spin's, not a long scroll's.
constexpr i32 kWheelBacklog = 8;

// The mouse buttons a poll sees: held now, or pressed since the last poll.
// Reading them and taking the presses is one step, so a press the poll sees
// held is taken with it and can't show again after its up.
u32 polled_mouse_buttons(bool captured) noexcept {
  const u32 state = g_mouse_buttons.fetch_and(kHeld, std::memory_order_relaxed);
  return captured ? (state | (state >> kPressedShift)) & kHeld : 0;
}

// One wheel notch (WHEEL_DELTA, 120) a press, and a poll with none between
// two, so quick notches stay presses of their own (taps keeps them for the
// title) instead of merging into one long press. At most kWheelBacklog
// notches wait. Up / away from the player is positive.
i32 wheel_press() noexcept {
  constexpr i32 kNotch = 120;
  if (g_wheel_gap.exchange(false, std::memory_order_relaxed)) return 0;
  i32 acc = g_wheel_accum.load(std::memory_order_relaxed);
  i32 notch = 0;
  for (;;) {
    notch = std::clamp(acc, -kNotch, kNotch);
    const i32 most = kWheelBacklog * kNotch;
    if (g_wheel_accum.compare_exchange_weak(acc, std::clamp(acc - notch, -most, most), std::memory_order_relaxed)) {
      break;
    }
  }
  g_wheel_gap.store(notch != 0, std::memory_order_relaxed);
  return notch;
}
std::atomic<bool> g_captured{false};
std::mutex g_raw_input_mutex;
uptr g_raw_input_hwnd = 0;
std::atomic<uptr> g_capture_hwnd{0};
std::mutex g_capture_state_mutex;
std::atomic<bool> g_store_init{false};
std::atomic<bool> g_live_enabled{true};
std::atomic<bool> g_rebind_capturing{false};
std::atomic<u8> g_rebind_mouse_vk{0};
std::atomic<u64> g_config_rev{0};
std::atomic<u32> g_sens_bits{0};
std::atomic<bool> g_invert_y{false};
std::atomic<bool> g_wheel_invert{false};
/// `lmb_melee`: on foot and unarmed, the left button also presses X.
std::atomic<bool> g_lmb_melee{false};
/// `ads_sensitivity` (0: 1.0, no change).
std::atomic<u32> g_ads_sens_bits{0};
/// Aiming a weapon on foot now (set by mnk_pad).
std::atomic<bool> g_armed_aiming{false};
/// `walk_scale` (0: the default).
std::atomic<u32> g_walk_scale_bits{0};
std::atomic<u8> g_vehicle_auto_center{static_cast<u8>(AutoCenterMode::On)};
std::atomic<bool> g_keyboard_driving{false};
/// The capture was let go because the world map opened; taken back when it
/// closes.
std::atomic<bool> g_map_released{false};
/// The capture across the F10 settings menu: 0 idle, 1 F10 let the capture go
/// before the poll saw the menu open, 2 the menu was seen open (capture again
/// once it closes).
constexpr u8 MENU_CAP_IDLE = 0;
constexpr u8 MENU_CAP_F10_PENDING = 1;
constexpr u8 MENU_CAP_OPEN = 2;
std::atomic<u8> g_menu_capture{MENU_CAP_IDLE};
std::atomic<bool> g_right_stick_mouse_active{false};
/// The map-open flag as the 8 ms poll last saw it, so `WM_INPUT` packets do
/// not ask the map themselves (good for 50 ms).
std::atomic<bool> g_map_open_hint{false};
std::atomic<u64> g_last_map_poll_us{0};
constexpr u64 MAP_HINT_MAX_AGE_US = 50'000;
/// `stick_drag_range` (0: the default).
std::atomic<u32> g_drag_range_bits{0};
/// `flight_mouse`.
std::atomic<bool> g_flight_mouse{false};
/// F5: on-foot bindings in a vehicle's seat too.
std::atomic<bool> g_force_on_foot{false};

struct DragSticks {
  std::optional<std::pair<float, float>> left;
  std::optional<std::pair<float, float>> right;
};
std::mutex g_drag_mutex;
DragSticks g_drag;

std::mutex g_look_mutex;
detail::LookFilter g_look_filter;

/// The window this thread hid the cursor for (`ShowCursor` counts per
/// thread).
thread_local uptr t_hidden_by_hwnd = 0;

// ---------------------------------------------------------------------------
// The store: what controls.ini and the environment gave.
// ---------------------------------------------------------------------------

struct LiveStore {
  controls::Controls controls;
  std::shared_ptr<const Bindings> bindings;
};

std::mutex g_store_mutex;
std::unique_ptr<LiveStore> g_store;

void sync_atomics(const LiveStore& s) {
  const controls::Controls& c = s.controls;
  g_sens_bits.store(std::bit_cast<u32>(c.sensitivity), std::memory_order_relaxed);
  g_invert_y.store(c.invert_y, std::memory_order_relaxed);
  g_wheel_invert.store(c.wheel_invert, std::memory_order_relaxed);
  g_vehicle_auto_center.store(static_cast<u8>(c.vehicle_auto_center), std::memory_order_relaxed);
  vehicle::set_auto_center_mode(c.vehicle_auto_center);
  g_keyboard_driving.store(c.keyboard_driving, std::memory_order_relaxed);
  g_live_enabled.store(c.enabled, std::memory_order_relaxed);
  g_flight_mouse.store(c.flight_mouse, std::memory_order_relaxed);
  g_drag_range_bits.store(std::bit_cast<u32>(c.drag_range), std::memory_order_relaxed);
  g_lmb_melee.store(c.lmb_melee, std::memory_order_relaxed);
  g_ads_sens_bits.store(std::bit_cast<u32>(c.ads_sensitivity), std::memory_order_relaxed);
  g_walk_scale_bits.store(std::bit_cast<u32>(c.walk_scale), std::memory_order_relaxed);
  g_config_rev.fetch_add(1, std::memory_order_release);
  g_store_init.store(true, std::memory_order_release);
}

std::string names_of(std::span<const u8> vks) {
  std::string out = "[";
  for (const u8 vk : vks) {
    if (out.size() > 1) out += ", ";
    out += std::format("\"{}\"", controls::vk_name(vk));
  }
  return out + "]";
}

/// `controls.ini`, looked for and read as the released build does, and the
/// environment's part.
controls::Controls read_controls() {
  std::optional<Path> exe;
  {
    std::wstring name(1024, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
    if (n != 0 && n < name.size()) {
      name.resize(n);
      exe = Path(name);
    }
  }
  std::error_code ec;
  std::optional<Path> cwd = std::filesystem::current_path(ec);
  if (ec) cwd.reset();
  std::optional<Path> asked;
  if (const auto text = env_text(L"LARP_CONTROLS_INI")) {
    // Trimmed, as the variable is read there.
    const std::string_view t = trim(*text);
    if (!t.empty()) asked = Path(std::u8string(t.begin(), t.end()));
  }
  const std::vector<Path> places = controls::candidates(asked, exe, cwd, runtime::title().settings_file());
  controls::Entries entries;
  std::string tried;
  bool found = false;
  for (const Path& place : places) {
    if (!tried.empty()) tried += "; ";
    tried += path_text(place);
    // An empty file counts: it is the user's, and says "no custom keys".
    if (const auto bytes = read_bytes(place)) {
      entries = controls::parse_ini(controls::decode(*bytes));
      log_text(Level::Info, kModule,
               std::format("loaded custom controls.ini path={} entries={}", path_text(place), entries.size()));
      found = true;
      break;
    }
  }
  if (!found) {
    log_text(Level::Warn, kModule,
             std::format("no controls.ini found (default keybinds in use). To customise keys, copy "
                         "controls.example.ini to controls.ini in your Larp folder (next to options.ini), or set "
                         "LARP_CONTROLS_INI to its full path searched={}",
                         tried));
  }
  controls::Env env;
  env.controls = env_either(L"LARP_CONTROLS", L"DARNER_CONTROLS");
  env.mouse_sens = env_either(L"LARP_MOUSE_SENS", L"DARNER_MOUSE_SENS");
  env.mouse_invert_y = env_either(L"LARP_MOUSE_INVERT_Y", L"DARNER_MOUSE_INVERT_Y");
  env.wheel_invert = env_either(L"LARP_WHEEL_SCROLL_INVERT", L"DARNER_WHEEL_SCROLL_INVERT");
  env.vehicle_auto_center = env_either(L"LARP_VEHICLE_AUTO_CENTER", L"DARNER_VEHICLE_AUTO_CENTER");
  env.walk_key = env_text(L"LARP_WALK_KEY");
  env.keyboard_driving = env_text(L"LARP_KEYBOARD_DRIVING");
  env.lmb_melee = env_text(L"LARP_LMB_MELEE");
  env.ads_sens = env_text(L"LARP_ADS_SENS");
  env.walk_scale = env_text(L"LARP_WALK_SCALE");
  env.flight_mouse = env_text(L"LARP_FLIGHT_MOUSE");
  env.stick_drag_range = env_text(L"LARP_STICK_DRAG_RANGE");
  controls::Controls c = controls::resolve(std::move(entries), env);
  const Bindings& b = c.keys;
  if (c.lmb_melee || c.ads_sensitivity != 1.0f || !b.walk.empty()) {
    log_text(Level::Info, kModule,
             std::format("mouse & keyboard extras on lmb_melee={} ads_sensitivity={} walk_keys={} walk_scale={}",
                         c.lmb_melee, c.ads_sensitivity, names_of(b.walk), c.walk_scale));
  }
  if (b.flight.any() || !b.left_drag.empty() || !b.right_drag.empty()) {
    log_text(Level::Info, kModule,
             std::format("mouse & keyboard: puzzle drag / pilot-seat flight keys left_stick_drag={} "
                         "right_stick_drag={} stick_drag_range={} flight_keys={} flight_mouse={}",
                         names_of(b.left_drag), names_of(b.right_drag), c.drag_range, b.flight.any(),
                         c.flight_mouse));
  }
  if (!c.not_applied.empty()) {
    std::string what;
    for (const std::string& name : c.not_applied) {
      if (!what.empty()) what += "; ";
      what += name;
    }
    log_text(Level::Warn, kModule,
             std::format("controls.ini: read but without effect in this build (the seat and weapon reads of the "
                         "released build are not ported): {}",
                         what));
  }
  log_text(Level::Info, kModule,
           std::format("mouse & keyboard config ready sensitivity={} invert_y={} wheel_invert={} binds={} "
                       "profile=\"{}\"",
                       c.sensitivity, c.invert_y, c.wheel_invert, c.keys.buttons.size(),
                       controls::profile_name(c.profile)));
  return c;
}

/// The store, read at the first call.
LiveStore& store_locked() {
  if (!g_store) {
    auto s = std::make_unique<LiveStore>();
    s->controls = read_controls();
    s->bindings = std::make_shared<const Bindings>(s->controls.keys);
    sync_atomics(*s);
    g_store = std::move(s);
  }
  return *g_store;
}

void init_store() {
  if (!g_store_init.load(std::memory_order_acquire)) {
    const std::lock_guard lock(g_store_mutex);
    (void)store_locked();
  }
}

/// The bindings in use (kept per thread by the store's revision, so the 8 ms
/// poll does not take the store's lock unless the settings changed).
std::shared_ptr<const Bindings> load_config() {
  init_store();
  thread_local u64 cached_rev = 0;
  thread_local std::shared_ptr<const Bindings> cached;
  const u64 rev = g_config_rev.load(std::memory_order_acquire);
  if (cached && cached_rev == rev) return cached;
  const std::lock_guard lock(g_store_mutex);
  cached = store_locked().bindings;
  cached_rev = g_config_rev.load(std::memory_order_acquire);
  return cached;
}

float ads_multiplier() noexcept {
  const u32 bits = g_ads_sens_bits.load(std::memory_order_relaxed);
  if (bits == 0) return 1.0f;
  return std::clamp(std::bit_cast<float>(bits), 0.1f, 2.0f);
}

float drag_range() noexcept {
  const u32 bits = g_drag_range_bits.load(std::memory_order_relaxed);
  return bits == 0 ? controls::DEFAULT_DRAG_RANGE : std::bit_cast<float>(bits);
}

// ---------------------------------------------------------------------------
// The system's side, or the tests' mock.
// ---------------------------------------------------------------------------

struct MockOs {
  bool on = false;
  bool register_result = true;
  std::optional<std::pair<i32, i32>> raw_delta;
  std::vector<OsCall> ops;
};
std::mutex g_mock_mutex;
MockOs g_mock;

/// Notes `op` in the mock; false when there is none (the system is asked).
bool mocked(OsOp op, uptr hwnd) {
  const std::lock_guard lock(g_mock_mutex);
  if (!g_mock.on) return false;
  g_mock.ops.push_back(OsCall{op, hwnd});
  return true;
}

bool os_register_raw_mouse(uptr hwnd) {
  {
    const std::lock_guard lock(g_mock_mutex);
    if (g_mock.on) {
      g_mock.ops.push_back(OsCall{OsOp::RegisterRaw, hwnd});
      return g_mock.register_result;
    }
  }
  RAWINPUTDEVICE rid{};
  rid.usUsagePage = 0x01;  // HID_USAGE_PAGE_GENERIC
  rid.usUsage = 0x02;      // HID_USAGE_GENERIC_MOUSE
  rid.dwFlags = 0;
  rid.hwndTarget = reinterpret_cast<HWND>(hwnd);
  return RegisterRawInputDevices(&rid, 1, sizeof rid) != 0;
}

/// Pins the cursor to a 1x1 clip at the client area's centre while captured.
/// A clip of the whole client area lets the pointer ride the edges and
/// stalls the relative raw input deltas.
void clip_cursor_to_client_center(HWND hwnd) {
  RECT rc{};
  if (GetClientRect(hwnd, &rc) == 0) return;
  POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
  ClientToScreen(hwnd, &center);
  (void)SetCursorPos(center.x, center.y);
  const RECT clip{center.x, center.y, center.x + 1, center.y + 1};
  ClipCursor(&clip);
}

void os_clip_center(uptr hwnd) {
  if (mocked(OsOp::ClipCenter, hwnd)) return;
  clip_cursor_to_client_center(reinterpret_cast<HWND>(hwnd));
}

void os_hide_cursor() {
  if (mocked(OsOp::HideCursor, 0)) return;
  while (ShowCursor(FALSE) >= 0) {
  }
}

void os_show_cursor() {
  if (mocked(OsOp::ShowCursor, 0)) return;
  while (ShowCursor(TRUE) < 0) {
  }
}

void os_unclip() {
  if (mocked(OsOp::Unclip, 0)) return;
  ClipCursor(nullptr);
}

void os_post_cursor_sync(uptr hwnd) {
  if (hwnd == 0) return;
  if (mocked(OsOp::PostCursorSync, hwnd)) return;
  (void)PostMessageW(reinterpret_cast<HWND>(hwnd), WM_NULL, 0, 0);
}

std::optional<std::pair<i32, i32>> os_raw_mouse_delta(iptr lparam) {
  {
    const std::lock_guard lock(g_mock_mutex);
    if (g_mock.on) return g_mock.raw_delta;
  }
  RAWINPUT raw{};
  UINT size = sizeof raw;
  const UINT got =
      GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER));
  if (got == static_cast<UINT>(-1)) return std::nullopt;
  if (raw.header.dwType != RIM_TYPEMOUSE) return std::nullopt;
  // Absolute positions (a tablet, a remote session) are not motion.
  if ((raw.data.mouse.usFlags & 1) != 0) return std::nullopt;
  return std::pair<i32, i32>{raw.data.mouse.lLastX, raw.data.mouse.lLastY};
}

bool os_is_foreground(uptr hwnd) {
  {
    const std::lock_guard lock(g_mock_mutex);
    if (g_mock.on) return false;
  }
  return hwnd != 0 && GetForegroundWindow() == reinterpret_cast<HWND>(hwnd);
}

// ---------------------------------------------------------------------------
// The capture.
// ---------------------------------------------------------------------------

bool is_captured() noexcept { return g_captured.load(std::memory_order_acquire); }
uptr capture_hwnd() noexcept { return g_capture_hwnd.load(std::memory_order_acquire); }
uptr raw_input_hwnd() {
  const std::lock_guard lock(g_raw_input_mutex);
  return g_raw_input_hwnd;
}
bool owns_capture(uptr hwnd) noexcept { return detail::active_capture_matches(is_captured(), capture_hwnd(), hwnd); }

void hide_cursor_on_this_thread(uptr hwnd) {
  if (hwnd == 0) return;
  const uptr prev = t_hidden_by_hwnd;
  t_hidden_by_hwnd = hwnd;
  if (prev == 0) os_hide_cursor();
}

void show_cursor_on_this_thread() {
  const uptr prev = t_hidden_by_hwnd;
  t_hidden_by_hwnd = 0;
  if (prev != 0) os_show_cursor();
}

void reconcile_thread_cursor() {
  const uptr hidden_for = t_hidden_by_hwnd;
  if (hidden_for != 0 && !owns_capture(hidden_for)) show_cursor_on_this_thread();
}

bool register_raw_mouse_inner(uptr hwnd, bool force_retarget) {
  if (hwnd == 0 || !mnk_enabled()) return false;
  (void)load_config();
  uptr previous = 0;
  bool ok = false;
  {
    const std::lock_guard lock(g_raw_input_mutex);
    const uptr current = g_raw_input_hwnd;
    if (current == hwnd) return true;
    if (!detail::needs_raw_input_registration(current, hwnd, force_retarget)) return false;
    if (os_register_raw_mouse(hwnd)) {
      g_raw_input_hwnd = hwnd;
      previous = current;
      ok = true;
    }
  }
  if (!ok) {
    log_text(Level::Warn, kModule, std::format("mouse: RegisterRawInputDevices failed hwnd={:#x}", hwnd));
    return false;
  }
  if (previous == 0) {
    log_text(Level::Info, kModule,
             std::format("mouse: Raw Input registered for KB+M camera control hwnd={:#x}", hwnd));
  } else {
    log_text(Level::Info, kModule,
             std::format("mouse: Raw Input retargeted to foreground window from={:#x} to={:#x}", previous, hwnd));
  }
  return true;
}

bool register_raw_mouse_if_unset(uptr hwnd) { return register_raw_mouse_inner(hwnd, false); }
bool register_raw_mouse_for(uptr hwnd) { return register_raw_mouse_inner(hwnd, true); }

bool clear_raw_input_hwnd(uptr hwnd) {
  if (hwnd == 0) return false;
  const std::lock_guard lock(g_raw_input_mutex);
  if (g_raw_input_hwnd == hwnd) {
    g_raw_input_hwnd = 0;
    return true;
  }
  return false;
}

bool set_capture_of(uptr target, bool capture) {
  if (capture) {
    if (target == 0) return false;
    const std::lock_guard state(g_capture_state_mutex);
    if (!register_raw_mouse_for(target)) return false;
    const uptr hidden_here = t_hidden_by_hwnd;
    const uptr prev_hwnd = g_capture_hwnd.exchange(target, std::memory_order_acq_rel);
    const bool prev = g_captured.exchange(true, std::memory_order_acq_rel);
    if (!prev) {
      os_clip_center(target);
      hide_cursor_on_this_thread(target);
      if (prev_hwnd != 0 && prev_hwnd != target && hidden_here != prev_hwnd) os_post_cursor_sync(prev_hwnd);
      log_text(Level::Debug, kModule,
               std::format("mouse: captured for camera look (centre-locked) hwnd={:#x}", target));
    } else if (prev_hwnd != target) {
      os_clip_center(target);
      // `ShowCursor` keeps a display count per thread: hide once on this
      // thread (or hand the ownership over on the same thread without a
      // second hide) and post WM_NULL to the window before when it ran on
      // another thread.
      hide_cursor_on_this_thread(target);
      if (prev_hwnd != 0 && hidden_here != prev_hwnd) os_post_cursor_sync(prev_hwnd);
      log_text(Level::Debug, kModule,
               std::format("mouse: capture transferred to foreground window from={:#x} to={:#x}", prev_hwnd, target));
    } else {
      hide_cursor_on_this_thread(target);
    }
    return true;
  }
  std::unique_lock state(g_capture_state_mutex);
  const uptr current_hwnd = g_capture_hwnd.load(std::memory_order_acquire);
  if (target != 0 && current_hwnd != 0 && current_hwnd != target) {
    state.unlock();
    reconcile_thread_cursor();
    return false;
  }
  const uptr hidden_here = t_hidden_by_hwnd;
  const uptr prev_hwnd = g_capture_hwnd.exchange(0, std::memory_order_acq_rel);
  const bool prev = g_captured.exchange(false, std::memory_order_acq_rel);
  if (prev) {
    os_unclip();
    if (hidden_here != 0) show_cursor_on_this_thread();
    if (prev_hwnd != 0 && hidden_here != prev_hwnd) os_post_cursor_sync(prev_hwnd);
    g_mouse_buttons.store(0, std::memory_order_relaxed);
    g_right_stick_mouse_active.store(false, std::memory_order_relaxed);
    discard_motion();
    log_text(Level::Debug, kModule, "mouse: released");
  } else if (hidden_here != 0) {
    show_cursor_on_this_thread();
  }
  return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// The pure parts.
// ---------------------------------------------------------------------------

namespace detail {

bool key_held(std::span<const KeyState> keys, u8 vk) noexcept {
  // The poll leaves out the generic Shift / Ctrl / Alt (0x10..0x12) and
  // reports the left and right keys (0xA0..0xA5).
  const auto any = [&](u8 a, u8 b, u8 c) {
    for (const KeyState& k : keys) {
      if (k.virtual_key == a || k.virtual_key == b || k.virtual_key == c) return true;
    }
    return false;
  };
  switch (vk) {
    case 0x10: return any(0x10, 0xA0, 0xA1);
    case 0x11: return any(0x11, 0xA2, 0xA3);
    case 0x12: return any(0x12, 0xA4, 0xA5);
    default: return any(vk, vk, vk);
  }
}

bool bound_vk_held(std::span<const KeyState> keys, u32 mb, u8 vk) noexcept {
  switch (vk) {
    case 0x01: return (mb & BUTTON_LEFT) != 0;
    case 0x02: return (mb & BUTTON_RIGHT) != 0;
    case 0x04: return (mb & BUTTON_MIDDLE) != 0;
    case 0x05: return (mb & BUTTON_X1) != 0;
    case 0x06: return (mb & BUTTON_X2) != 0;
    default: return key_held(keys, vk);
  }
}

bool any_bound_vk_held(std::span<const KeyState> keys, u32 mb, std::span<const u8> vks) noexcept {
  for (const u8 vk : vks) {
    if (bound_vk_held(keys, mb, vk)) return true;
  }
  return false;
}

float effective_look_sensitivity(float base, float ads_mult, bool armed_aiming) noexcept {
  return armed_aiming ? std::max(base * ads_mult, 0.01f) : std::max(base, 0.01f);
}

void apply_lmb_melee(bool on_foot, bool wheel_open, u32 mb, bool enabled, std::optional<bool> unarmed,
                     u32& buttons) noexcept {
  if (enabled && on_foot && !wheel_open && (mb & BUTTON_LEFT) != 0 && unarmed == std::optional<bool>(true)) buttons |= X;
}

std::pair<float, float> walk_stick(float x, float y, float scale) noexcept {
  const float len = std::hypot(x, y);
  if (len <= 0.001f) return {x, y};
  return {x / len * scale, y / len * scale};
}

bool needs_raw_input_registration(uptr current_target, uptr hwnd, bool force_retarget) noexcept {
  if (hwnd == 0 || current_target == hwnd) return false;
  return force_retarget || current_target == 0;
}

bool active_capture_matches(bool captured, uptr capture_hwnd, uptr hwnd) noexcept {
  return captured && hwnd != 0 && capture_hwnd == hwnd;
}

bool owns_window_focus(uptr capture_hwnd, uptr raw_input_hwnd, uptr hwnd) noexcept {
  if (hwnd == 0) return false;
  if (capture_hwnd != 0) return capture_hwnd == hwnd;
  return raw_input_hwnd == 0 || raw_input_hwnd == hwnd;
}

MapRoute map_route(bool wheel_only, u32 message) noexcept {
  if (wheel_only) return MapRoute{false, message == WM_MOUSEWHEEL};
  const bool to_map = message == WM_MOUSEMOVE || message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ||
                      message == WM_RBUTTONDOWN || message == WM_RBUTTONUP || message == WM_MBUTTONDOWN ||
                      message == WM_MBUTTONUP || message == WM_XBUTTONDOWN || message == WM_MOUSEWHEEL;
  return MapRoute{true, to_map};
}

bool should_hide_pad_cursor(u32 message, iptr lparam, bool foreground) noexcept {
  return message == WM_SETCURSOR && foreground && static_cast<u16>(lparam) == static_cast<u16>(HTCLIENT);
}

std::pair<float, float> LookFilter::step(float dx, float dy, float sens, bool invert_y, Instant now) noexcept {
  const float elapsed = last ? std::chrono::duration<float>(now - *last).count() : 0.004f;
  last = now;
  const float dt = std::clamp(elapsed, 0.001f, 0.05f);
  if (dx != 0.0f || dy != 0.0f) last_motion = now;
  if (!last_motion || now - *last_motion >= std::chrono::milliseconds(40)) {
    vx = 0.0f;
    vy = 0.0f;
    return {0.0f, 0.0f};
  }
  // Exponential smoothing (about 20 ms).
  const float weight = 1.0f - std::exp(-dt / 0.020f);
  // `sensitivity = 1.0` maps about 800 counts a second to a full stick.
  const float scale = sens * 0.00125f / dt;
  const float y_sign = invert_y ? 1.0f : -1.0f;
  const float target_x = dx * scale;
  const float target_y = dy * y_sign * scale;
  vx += weight * (target_x - vx);
  vy += weight * (target_y - vy);
  const float length = std::hypot(vx, vy);
  if (length <= 0.001f) return {0.0f, 0.0f};
  // The dead zone cleared radially (0.24 floor, linear to 1.0), the angle kept.
  const float gain = (0.24f + 0.76f * std::min(length, 1.0f)) / length;
  return {std::clamp(vx * gain, -1.0f, 1.0f), std::clamp(vy * gain, -1.0f, 1.0f)};
}

void LookFilter::rest() noexcept {
  vx = 0.0f;
  vy = 0.0f;
  last.reset();
  last_motion.reset();
}

std::pair<float, float> normalize_unit_circle(float x, float y) noexcept {
  const float len = std::hypot(x, y);
  if (len > 1.0f) return {x / len, y / len};
  return {x, y};
}

namespace {

bool contains(const std::vector<u8>& vks, u8 vk) noexcept { return std::find(vks.begin(), vks.end(), vk) != vks.end(); }

}  // namespace

u32 eval_buttons(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, bool driving, bool cinematic,
                 bool direct_active) noexcept {
  // Horn / radio / headlights keys act only at the wheel; their on-foot
  // action stays on foot.
  const bool in_vehicle = driving;
  // At the wheel Shift / Ctrl lean, and the handbrake key (Space by default)
  // is A instead of its on-foot binding; with the cinematic camera it keeps
  // the on-foot one (X), which the prompt there asks for.
  const auto lean_key = [](u8 vk) { return vk == 0x10 || vk == 0x11 || (vk >= 0xA0 && vk <= 0xA3); };
  const bool handbrake_active = driving && !cinematic && cfg.handbrake != 0;
  const auto vehicle_key = [&](u8 vk) {
    return contains(cfg.horn, vk) || contains(cfg.radio, vk) || contains(cfg.headlights, vk);
  };
  u32 buttons = 0;
  for (const auto& [vk, bit] : cfg.buttons) {
    if (!(driving && lean_key(vk)) && !(handbrake_active && vk == cfg.handbrake) &&
        !(in_vehicle && vehicle_key(vk)) && bound_vk_held(keys, mb, vk)) {
      buttons |= bit;
    }
  }
  if (in_vehicle) {
    if (any_bound_vk_held(keys, mb, cfg.horn)) buttons |= LEFT_STICK;
    // D-pad left is the radio on foot and the vehicle menu at the wheel.
    if (any_bound_vk_held(keys, mb, cfg.radio)) buttons |= LEFT;
    if (any_bound_vk_held(keys, mb, cfg.headlights)) buttons |= X;
  }
  if (handbrake_active && bound_vk_held(keys, mb, cfg.handbrake)) buttons |= A;
  if (any_bound_vk_held(keys, mb, cfg.focus)) buttons |= LEFT_STICK | RIGHT_STICK;
  const auto mouse_claimed = [&](u8 vk) {
    for (const auto& [k, bit] : cfg.buttons) {
      (void)bit;
      if (k == vk) return true;
    }
    return contains(cfg.focus, vk) || (handbrake_active && cfg.handbrake == vk) ||
           (direct_active && cfg.right_stick_mouse == vk) || cfg.left_trigger == vk || cfg.right_trigger == vk ||
           contains(cfg.walk, vk) || contains(cfg.left_drag, vk) || contains(cfg.right_drag, vk) ||
           (in_vehicle && vehicle_key(vk));
  };
  if ((mb & BUTTON_MIDDLE) != 0 && !mouse_claimed(0x04)) buttons |= RIGHT_STICK;
  if ((mb & BUTTON_X1) != 0 && !mouse_claimed(0x05)) buttons |= LEFT_SHOULDER;
  if ((mb & BUTTON_X2) != 0 && !mouse_claimed(0x06)) buttons |= RIGHT_SHOULDER;
  return buttons;
}

void apply_driving_overrides(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, bool radial_wheel_active,
                             bool cinematic, u32& buttons, float& left_trigger, float& right_trigger,
                             float& left_y) noexcept {
  const auto on = [&](u8 vk) { return key_held(keys, vk) ? 1.0f : 0.0f; };
  const auto on_any = [&](const std::vector<u8>& vks) { return any_bound_vk_held(keys, mb, vks) ? 1.0f : 0.0f; };
  // Move up / down are gas / brake, Shift / Ctrl lean, and the handbrake key
  // sends A (in eval_buttons). In normal driving the left button fires (RB)
  // without the right one strobing the LB wheel; with the cinematic camera
  // the buttons stay the triggers, as its speed prompts name them.
  if (cinematic) {
    left_trigger = std::max(left_trigger, on_any(cfg.move_down));
    right_trigger = std::max(right_trigger, on_any(cfg.move_up));
  } else {
    left_trigger = std::max(on(cfg.left_trigger), on_any(cfg.move_down));
    right_trigger = std::max(on(cfg.right_trigger), on_any(cfg.move_up));
    if (!radial_wheel_active && (mb & BUTTON_LEFT) != 0) buttons |= RIGHT_SHOULDER;
  }
  left_y = on(0x10) - on(0x11);
}

std::pair<float, float> drag_step(std::pair<float, float> pos, float dx, float dy, float range,
                                  bool invert_y) noexcept {
  const float y_sign = invert_y ? 1.0f : -1.0f;
  return normalize_unit_circle(pos.first + dx / range, pos.second + dy * y_sign / range);
}

std::pair<float, float> drag_output(std::pair<float, float> pos) noexcept {
  const float len = std::hypot(pos.first, pos.second);
  if (len < DRAG_REST) return {0.0f, 0.0f};
  const float out = DRAG_DEAD_ZONE + (1.0f - DRAG_DEAD_ZONE) * std::min(len, 1.0f);
  return {pos.first / len * out, pos.second / len * out};
}

std::optional<std::pair<float, float>> advance_drag(std::optional<std::pair<float, float>>& slot, bool held, float dx,
                                                    float dy, float range, bool invert_y) noexcept {
  if (!held) {
    slot.reset();
    return std::nullopt;
  }
  const std::pair<float, float> pos = drag_step(slot.value_or(std::pair<float, float>{0.0f, 0.0f}), dx, dy, range,
                                                invert_y);
  slot = pos;
  return drag_output(pos);
}

u32 eval_flight_buttons(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, bool direct_active) {
  Bindings rest = cfg;
  std::erase_if(rest.buttons, [&](const std::pair<u8, u32>& b) { return cfg.flight.claims(b.first); });
  std::erase_if(rest.focus, [&](u8 vk) { return cfg.flight.claims(vk); });
  // A mouse button bound to flying does not also press its stand-in pad
  // button.
  u32 mb_free = mb;
  if (cfg.flight.claims(0x04)) mb_free &= ~BUTTON_MIDDLE;
  if (cfg.flight.claims(0x05)) mb_free &= ~BUTTON_X1;
  if (cfg.flight.claims(0x06)) mb_free &= ~BUTTON_X2;
  rest.walk.clear();
  return eval_buttons(rest, keys, mb_free, false, false, direct_active);
}

void apply_flight_overrides(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, u32& buttons,
                            float& left_trigger, float& right_trigger, float& left_x, float& left_y) noexcept {
  const FlightBinds& f = cfg.flight;
  const auto held = [&](const std::vector<u8>& vks) { return any_bound_vk_held(keys, mb, vks) ? 1.0f : 0.0f; };
  const auto unclaimed = [&](const std::vector<u8>& vks) {
    for (const u8 vk : vks) {
      if (!f.claims(vk) && bound_vk_held(keys, mb, vk)) return 1.0f;
    }
    return 0.0f;
  };
  left_x = std::clamp(held(f.roll_right) - held(f.roll_left) + unclaimed(cfg.move_right) - unclaimed(cfg.move_left), -1.0f, 1.0f);
  left_y = std::clamp(held(f.pitch_down) - held(f.pitch_up) + unclaimed(cfg.move_up) - unclaimed(cfg.move_down), -1.0f, 1.0f);
  right_trigger = std::max(right_trigger, held(f.throttle_up));
  left_trigger = std::max(left_trigger, held(f.throttle_down));
  // The title's aircraft scheme: yaw left / right are X / B, fire is RB, the
  // landing gear is L3.
  if (held(f.yaw_left) > 0.0f) buttons |= X;
  if (held(f.yaw_right) > 0.0f) buttons |= B;
  if (held(f.fire) > 0.0f) buttons |= RIGHT_SHOULDER;
  if (held(f.gear) > 0.0f) buttons |= LEFT_STICK;
}

float stronger(float key, float mouse) noexcept { return std::fabs(mouse) > std::fabs(key) ? mouse : key; }

float trigger_for_seat(std::span<const KeyState> keys, u32 mb, u8 vk, u32 hard_bit, u8 hard_vk, bool flying,
                       const FlightBinds& flight) noexcept {
  if (!(flying && flight.claims(vk)) && bound_vk_held(keys, mb, vk)) return 1.0f;
  if (!is_mouse_vk(vk) && !(flying && flight.claims(hard_vk)) && (mb & hard_bit) != 0) return 1.0f;
  return 0.0f;
}

std::pair<float, float> ijkl_right_stick(std::span<const KeyState> keys, bool flying,
                                         const FlightBinds& flight) noexcept {
  const auto axis = [&](u8 vk) { return !(flying && flight.claims(vk)) && key_held(keys, vk) ? 1.0f : 0.0f; };
  return normalize_unit_circle(axis('L') - axis('J'), axis('I') - axis('K'));
}

void mock_os(bool on, bool register_result, std::optional<std::pair<i32, i32>> raw_delta) {
  const std::lock_guard lock(g_mock_mutex);
  g_mock = MockOs{on, register_result, raw_delta, {}};
}

std::vector<OsCall> take_mock_ops() {
  const std::lock_guard lock(g_mock_mutex);
  std::vector<OsCall> ops = std::move(g_mock.ops);
  g_mock.ops.clear();
  return ops;
}

void reset_for_test(const controls::Controls& controls) {
  {
    const std::lock_guard lock(g_store_mutex);
    auto s = std::make_unique<LiveStore>();
    s->controls = controls;
    s->bindings = std::make_shared<const Bindings>(controls.keys);
    sync_atomics(*s);
    g_store = std::move(s);
  }
  g_raw_dx.store(0);
  g_raw_dy.store(0);
  g_wheel_accum.store(0);
  g_mouse_buttons.store(0);
  g_captured.store(false);
  g_capture_hwnd.store(0);
  {
    const std::lock_guard lock(g_raw_input_mutex);
    g_raw_input_hwnd = 0;
  }
  g_rebind_capturing.store(false);
  g_rebind_mouse_vk.store(0);
  g_armed_aiming.store(false);
  g_map_released.store(false);
  g_menu_capture.store(MENU_CAP_IDLE);
  g_right_stick_mouse_active.store(false);
  g_map_open_hint.store(false);
  g_last_map_poll_us.store(0);
  g_force_on_foot.store(false);
  {
    const std::lock_guard lock(g_drag_mutex);
    g_drag = DragSticks{};
  }
  {
    const std::lock_guard lock(g_look_mutex);
    g_look_filter.rest();
  }
  t_hidden_by_hwnd = 0;
}

bool force_on_foot() noexcept { return g_force_on_foot.load(std::memory_order_relaxed); }

u8 menu_capture() noexcept { return g_menu_capture.load(std::memory_order_relaxed); }

const controls::Controls* active_controls() {
  const std::lock_guard lock(g_store_mutex);
  return &store_locked().controls;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// The engine.
// ---------------------------------------------------------------------------

ControlsMode controls_mode() {
  static const ControlsMode mode =
      controls::parse_mode(env_either(L"LARP_CONTROLS", L"DARNER_CONTROLS").value_or(std::string()));
  return mode;
}

bool mnk_enabled() {
  // `LARP_CONTROLS=pad` is in the store's `enabled` (controls::resolve).
  init_store();
  return g_live_enabled.load(std::memory_order_relaxed);
}

bool right_stick_mouse_active() noexcept { return g_right_stick_mouse_active.load(std::memory_order_relaxed); }

void set_capturing_rebind(bool capturing) noexcept {
  g_rebind_capturing.store(capturing, std::memory_order_relaxed);
  g_rebind_mouse_vk.store(0, std::memory_order_relaxed);
}

std::optional<u8> take_rebind_mouse_vk() noexcept {
  const u8 vk = g_rebind_mouse_vk.exchange(0, std::memory_order_relaxed);
  if (vk == 0) return std::nullopt;
  return vk;
}

bool live_enabled() { return mnk_enabled(); }

bool wheel_invert() {
  (void)load_config();
  return g_wheel_invert.load(std::memory_order_relaxed);
}

float adjust_sensitivity(float factor) {
  const float cur = look_sensitivity();
  const float next = std::clamp(cur * factor, MIN_SENS, MAX_SENS);
  // The Rust's `set_sensitivity` also writes controls.ini (not ported).
  const std::lock_guard lock(g_store_mutex);
  LiveStore& s = store_locked();
  s.controls.sensitivity = next;
  sync_atomics(s);
  return next;
}

bool mouse_captured() noexcept { return g_captured.load(std::memory_order_relaxed); }

void discard_motion() {
  g_raw_dx.store(0, std::memory_order_relaxed);
  g_raw_dy.store(0, std::memory_order_relaxed);
  g_wheel_accum.store(0, std::memory_order_relaxed);
  g_wheel_gap.store(false, std::memory_order_relaxed);
  g_mouse_buttons.fetch_and(kHeld, std::memory_order_relaxed);
  // F10 and other blocked input stop the calls of mnk_pad, which otherwise
  // clears this; left set, the sensitivity shown and adjusted would be the
  // aiming one.
  g_armed_aiming.store(false, std::memory_order_relaxed);
  mousehook::clear_motion();
  const std::lock_guard lock(g_look_mutex);
  g_look_filter.rest();
}

float look_sensitivity() {
  (void)load_config();
  return std::max(std::bit_cast<float>(g_sens_bits.load(std::memory_order_relaxed)), 0.01f);
}

float camera_look_sensitivity() {
  return detail::effective_look_sensitivity(look_sensitivity(), ads_multiplier(),
                                            g_armed_aiming.load(std::memory_order_relaxed));
}

bool weapon_read_wanted() {
  (void)load_config();
  return g_lmb_melee.load(std::memory_order_relaxed) || ads_multiplier() != 1.0f;
}

AutoCenterMode vehicle_auto_center_mode() {
  (void)load_config();
  switch (g_vehicle_auto_center.load(std::memory_order_relaxed)) {
    case 1: return AutoCenterMode::Auto;
    case 2: return AutoCenterMode::Off;
    default: return AutoCenterMode::On;
  }
}

bool vehicle_auto_center() { return vehicle_auto_center_mode() != AutoCenterMode::Off; }

bool keyboard_driving_wanted() {
  (void)load_config();
  return g_keyboard_driving.load(std::memory_order_relaxed);
}

bool flight_keys_wanted() { return mnk_enabled() && load_config()->flight.any(); }

bool look_invert_y() {
  (void)load_config();
  return g_invert_y.load(std::memory_order_relaxed);
}

void register_raw_mouse(void* hwnd) { (void)register_raw_mouse_if_unset(reinterpret_cast<uptr>(hwnd)); }

bool set_capture(void* hwnd, bool capture) { return set_capture_of(reinterpret_cast<uptr>(hwnd), capture); }

bool handle_window_message(void* hwnd, u32 message, uptr wparam, iptr lparam) {
  reconcile_thread_cursor();
  const uptr target = reinterpret_cast<uptr>(hwnd);
  const bool destroying = message == WM_DESTROY || message == WM_NCDESTROY;
  const bool cleared_raw_target = destroying ? clear_raw_input_hwnd(target) : false;
  const auto idle = [] {
    g_map_released.store(false, std::memory_order_relaxed);
    g_menu_capture.store(MENU_CAP_IDLE, std::memory_order_relaxed);
  };
  if (!mnk_enabled()) {
    if (owns_capture(target)) {
      idle();
      set_capture_of(target, false);
    }
    if (detail::should_hide_pad_cursor(message, lparam, os_is_foreground(target))) {
      SetCursor(nullptr);
      return true;
    }
    return false;
  }
  if (target != 0 && message != WM_INPUT && !destroying && raw_input_hwnd() == 0) {
    (void)register_raw_mouse_if_unset(target);
  }
  // Captured `WM_INPUT` packets come at a high rate: they do not ask the map
  // while the 8 ms poll lately saw it closed.
  const u64 last_poll = g_last_map_poll_us.load(std::memory_order_acquire);
  const bool hint_fresh = last_poll != 0 && sat_sub(now(), last_poll) <= MAP_HINT_MAX_AGE_US;
  const bool on_map = message == WM_INPUT && owns_capture(target) &&
                              !g_map_released.load(std::memory_order_relaxed) && hint_fresh &&
                              !g_map_open_hint.load(std::memory_order_relaxed)
                          ? false
                          : mapmouse::is_map_active();
  const bool menu_open = f10_open();
  if (menu_open) {
    if (owns_capture(target)) {
      set_capture_of(target, false);
      g_menu_capture.store(MENU_CAP_OPEN, std::memory_order_relaxed);
    } else if (g_menu_capture.load(std::memory_order_relaxed) == MENU_CAP_F10_PENDING &&
               detail::owns_window_focus(capture_hwnd(), raw_input_hwnd(), target)) {
      g_menu_capture.store(MENU_CAP_OPEN, std::memory_order_relaxed);
    }
  }
  if (on_map) {
    const detail::MapRoute route = detail::map_route(mapmouse::wheel_only(), message);
    if (route.let_go && owns_capture(target)) {
      set_capture_of(target, false);
      g_map_released.store(true, std::memory_order_relaxed);
    }
    if (route.to_map && detail::owns_window_focus(capture_hwnd(), raw_input_hwnd(), target)) {
      mapmouse::on_message(hwnd, message, wparam, lparam);
      return false;
    }
  } else if ((g_map_released.load(std::memory_order_relaxed) ||
              g_menu_capture.load(std::memory_order_relaxed) == MENU_CAP_OPEN) &&
             (message == WM_MOUSEMOVE || message == WM_INPUT) && !menu_open &&
             detail::owns_window_focus(capture_hwnd(), raw_input_hwnd(), target) && set_capture_of(target, true)) {
    idle();
  }
  // A button went down: held, and pressed since the last poll, in one step.
  const auto buttons_or = [](u32 bit) {
    g_mouse_buttons.fetch_or(bit | (bit << kPressedShift), std::memory_order_relaxed);
  };
  const auto buttons_clear = [](u32 bit) { g_mouse_buttons.fetch_and(~bit, std::memory_order_relaxed); };
  const auto focus_lost = [&] {
    idle();
    mapmouse::on_focus_lost();
    set_capture_of(target, false);
  };
  switch (message) {
    case WM_SIZE:
    case WM_MOVE:
      if (owns_capture(target)) os_clip_center(target);
      return false;
    case WM_SETFOCUS:
      if (target != 0) (void)register_raw_mouse_for(target);
      if (owns_capture(target)) os_clip_center(target);
      return false;
    case WM_KILLFOCUS:
      if (detail::owns_window_focus(capture_hwnd(), raw_input_hwnd(), target)) focus_lost();
      return false;
    case WM_ACTIVATE:
      if ((wparam & 0xFFFF) == 0) {
        if (detail::owns_window_focus(capture_hwnd(), raw_input_hwnd(), target)) focus_lost();
      } else {
        if (target != 0) (void)register_raw_mouse_for(target);
        if (owns_capture(target)) os_clip_center(target);
      }
      return false;
    case WM_DESTROY:
    case WM_NCDESTROY: {
      const uptr cap = capture_hwnd();
      const bool owns_focus =
          cap != 0 ? cap == target : cleared_raw_target || detail::owns_window_focus(0, raw_input_hwnd(), target);
      if (target != 0 && owns_focus) focus_lost();
      return false;
    }
    case WM_LBUTTONDOWN:
      if (menu_open || g_rebind_capturing.load(std::memory_order_relaxed)) return false;
      if (!owns_capture(target)) {
        if (maps_keys() && set_capture_of(target, true)) {
          g_menu_capture.store(MENU_CAP_IDLE, std::memory_order_relaxed);
          return true;
        }
        return false;
      }
      buttons_or(BUTTON_LEFT);
      return false;
    case WM_LBUTTONUP:
      if (!is_captured() || owns_capture(target)) buttons_clear(BUTTON_LEFT);
      return false;
    case WM_RBUTTONDOWN:
      if (owns_capture(target)) buttons_or(BUTTON_RIGHT);
      return false;
    case WM_RBUTTONUP:
      if (!is_captured() || owns_capture(target)) buttons_clear(BUTTON_RIGHT);
      return false;
    case WM_MBUTTONDOWN:
      if (g_rebind_capturing.load(std::memory_order_relaxed)) {
        g_rebind_mouse_vk.store(0x04, std::memory_order_relaxed);
        return true;
      }
      if (owns_capture(target)) buttons_or(BUTTON_MIDDLE);
      return false;
    case WM_MBUTTONUP:
      if (!is_captured() || owns_capture(target)) buttons_clear(BUTTON_MIDDLE);
      return false;
    case WM_XBUTTONDOWN: {
      const u16 hi = static_cast<u16>(wparam >> 16);
      if (g_rebind_capturing.load(std::memory_order_relaxed)) {
        if (hi == 1) {
          g_rebind_mouse_vk.store(0x05, std::memory_order_relaxed);
          return true;
        }
        if (hi == 2) {
          g_rebind_mouse_vk.store(0x06, std::memory_order_relaxed);
          return true;
        }
      }
      if (owns_capture(target)) {
        if (hi == 1) buttons_or(BUTTON_X1);
        else if (hi == 2) buttons_or(BUTTON_X2);
      }
      return false;
    }
    case WM_XBUTTONUP: {
      const u16 hi = static_cast<u16>(wparam >> 16);
      if (!is_captured() || owns_capture(target)) {
        if (hi == 1) buttons_clear(BUTTON_X1);
        else if (hi == 2) buttons_clear(BUTTON_X2);
      }
      return false;
    }
    case WM_MOUSEWHEEL:
      if (owns_capture(target)) {
        const i32 delta = static_cast<i16>(static_cast<u16>(wparam >> 16));
        g_wheel_accum.fetch_add(g_wheel_invert.load(std::memory_order_relaxed) ? -delta : delta,
                                std::memory_order_relaxed);
      }
      return false;
    case WM_SYSKEYDOWN:
      // F10 comes as WM_SYSKEYDOWN, not WM_KEYDOWN. The capture is let go as
      // the menu opens, and marked to be taken again when it closes.
      if (wparam == 0x79 /* VK_F10 */ && owns_capture(target) && !menu_open) {
        set_capture_of(target, false);
        g_menu_capture.store(MENU_CAP_F10_PENDING, std::memory_order_relaxed);
      }
      return false;
    case WM_KEYDOWN: {
      // F10 lets the capture go (and takes it again on close); F5 switches
      // the force on-foot mode, F6 the capture, F8 the vehicle camera's
      // auto-centre when hooked, and `[` / `]` change the look sensitivity.
      const bool is_repeat = (lparam & (iptr{1} << 30)) != 0;
      if (wparam == 0x79 /* VK_F10 */) {
        if (owns_capture(target) && !menu_open) {
          set_capture_of(target, false);
          g_menu_capture.store(MENU_CAP_F10_PENDING, std::memory_order_relaxed);
        }
      } else if (!is_repeat && !menu_open && !g_rebind_capturing.load(std::memory_order_relaxed)) {
        if (wparam == 0x74 /* VK_F5 */) {
          // The window's thread alone switches it.
          const bool next = !g_force_on_foot.load(std::memory_order_relaxed);
          g_force_on_foot.store(next, std::memory_order_relaxed);
          log_text(Level::Info, kModule, std::format("mouse: force on-foot mode toggled (F5) active={}", next));
          return true;
        }
        if (wparam == 0x75 /* VK_F6 */) {
          if (is_captured()) {
            if (owns_capture(target)) {
              g_menu_capture.store(MENU_CAP_IDLE, std::memory_order_relaxed);
              set_capture_of(target, false);
              return true;
            }
          } else if (set_capture_of(target, true)) {
            g_menu_capture.store(MENU_CAP_IDLE, std::memory_order_relaxed);
            return true;
          }
        } else if (wparam == 0x77 /* VK_F8 */ && vehicle::auto_center_hook_active()) {
          // The Rust's `set_vehicle_auto_center_mode` also writes
          // controls.ini (not ported).
          const AutoCenterMode next = vehicle::cycle_auto_center();
          const std::lock_guard lock(g_store_mutex);
          LiveStore& s = store_locked();
          s.controls.vehicle_auto_center = next;
          sync_atomics(s);
          return true;
        } else if (owns_capture(target)) {
          if (wparam == 0xDB /* '[' */) {
            const float next = adjust_sensitivity(1.0f / 1.15f);
            log_text(Level::Info, kModule, std::format("mouse sensitivity decreased sensitivity={}", next));
            return true;
          }
          if (wparam == 0xDD /* ']' */) {
            const float next = adjust_sensitivity(1.15f);
            log_text(Level::Info, kModule, std::format("mouse sensitivity increased sensitivity={}", next));
            return true;
          }
        }
      }
      return false;
    }
    case WM_INPUT:
      if (!owns_capture(target)) return false;
      if (const auto delta = os_raw_mouse_delta(lparam)) {
        const auto [dx, dy] = *delta;
        // Relative motion.
        g_raw_dx.fetch_add(dx, std::memory_order_relaxed);
        g_raw_dy.fetch_add(dy, std::memory_order_relaxed);
        if (dx != 0 || dy != 0) vehicle::note_mouse_motion();
        // The direct camera's share (nothing without its hook).
        if (!g_right_stick_mouse_active.load(std::memory_order_relaxed)) mousehook::add_motion(dx, dy);
      }
      return false;
    default: return false;
  }
}

PadState mnk_pad(std::span<const KeyState> keys) {
  using namespace detail;
  const std::shared_ptr<const Bindings> config = load_config();
  const Bindings& cfg = *config;
  const bool direct_active = mousehook::active();
  const bool captured = g_captured.load(std::memory_order_relaxed);
  const bool map_open = mapmouse::is_map_active();
  g_map_open_hint.store(map_open, std::memory_order_relaxed);
  g_last_map_poll_us.store(now(), std::memory_order_release);
  const bool wheel_open = mousehook::refresh_radial_wheel_cache();
  const u32 mb = polled_mouse_buttons(captured);
  const auto on_any = [&](const std::vector<u8>& vks) { return any_bound_vk_held(keys, mb, vks) ? 1.0f : 0.0f; };
  // Where the player sits, read only when a seat feature is on.
  const bool force_foot = g_force_on_foot.load(std::memory_order_relaxed);
  const vehicle::Seat seat =
      !force_foot && (vehicle::keyboard_driving() || cfg.flight.any()) ? vehicle::seat() : vehicle::Seat::None;
  const bool driving = vehicle::keyboard_driving() && seat == vehicle::Seat::Driver;
  const bool flying = cfg.flight.any() && seat == vehicle::Seat::AircraftPilot;
  const bool flight_mouse = flying && captured && !map_open && g_flight_mouse.load(std::memory_order_relaxed);
  // The right-stick mouse hold (Alt by default) under the direct camera: the
  // camera look pauses and the mouse steers the right stick.
  const bool rs_mouse_held = direct_active && captured && cfg.right_stick_mouse != 0 &&
                             bound_vk_held(keys, mb, cfg.right_stick_mouse) && !key_held(keys, 0x0D) &&  // Alt+Enter
                             !key_held(keys, 0x09);                                                       // Alt+Tab
  // Puzzle drag: while held the mouse places that stick, and it stays where
  // the mouse leaves it.
  const bool drag_ok = captured && !map_open;
  const bool left_drag_held = drag_ok && any_bound_vk_held(keys, mb, cfg.left_drag);
  const bool right_drag_held = drag_ok && any_bound_vk_held(keys, mb, cfg.right_drag);
  // The mouse is on a stick now, not the direct camera.
  const bool mouse_on_pad = rs_mouse_held || left_drag_held || right_drag_held || flight_mouse;
  const bool was_on_pad = g_right_stick_mouse_active.exchange(mouse_on_pad, std::memory_order_relaxed);
  if (mouse_on_pad && !was_on_pad) mousehook::clear_motion();
  const bool cinematic = driving && vehicle::is_cinematic_camera_active();
  u32 buttons = flying ? eval_flight_buttons(cfg, keys, mb, direct_active)
                       : eval_buttons(cfg, keys, mb, driving, cinematic, direct_active);
  const i32 wheel = wheel_press();
  if (wheel > 0) buttons |= LEFT;
  else if (wheel < 0) buttons |= RIGHT;
  // Triggers: a mouse-button bind is read from the mouse buttons; the hard
  // left / right button claims stand only while that trigger is not itself
  // bound to a mouse button and, in the pilot's seat, while no flight binding
  // claims that key or button.
  float left_trigger = trigger_for_seat(keys, mb, cfg.left_trigger, BUTTON_RIGHT, 0x02, flying, cfg.flight);
  float right_trigger = trigger_for_seat(keys, mb, cfg.right_trigger, BUTTON_LEFT, 0x01, flying, cfg.flight);
  float left_y = on_any(cfg.move_up) - on_any(cfg.move_down);
  float left_x = on_any(cfg.move_right) - on_any(cfg.move_left);
  if (driving) {
    apply_driving_overrides(cfg, keys, mb, wheel_open, cinematic, buttons, left_trigger, right_trigger, left_y);
  } else if (flying) {
    apply_flight_overrides(cfg, keys, mb, buttons, left_trigger, right_trigger, left_x, left_y);
  }
  // The world map's clicks: short presses of A, B, X, LB, RB and the triggers.
  const mapmouse::MapPad map = mapmouse::pad();
  if (map.a) buttons |= A;
  if (map.b) buttons |= B;
  if (map.x) buttons |= X;
  if (map.left_shoulder) buttons |= LEFT_SHOULDER;
  if (map.right_shoulder) buttons |= RIGHT_SHOULDER;
  if (map.left_trigger) left_trigger = 1.0f;
  if (map.right_trigger) right_trigger = 1.0f;
  // Weapon-aware extras (off unless asked): unarmed left-button melee, and
  // the aiming sensitivity. The weapon is read only when one of them is on.
  const bool lmb_melee = g_lmb_melee.load(std::memory_order_relaxed);
  const bool weapon_extras = lmb_melee || ads_multiplier() != 1.0f;
  const bool on_foot = weapon_extras && vehicle::seat() == vehicle::Seat::None;
  const std::optional<bool> unarmed = weapon_extras && on_foot ? vehicle::is_unarmed() : std::nullopt;
  apply_lmb_melee(on_foot, wheel_open, mb, lmb_melee, unarmed, buttons);
  g_armed_aiming.store(on_foot && !wheel_open && unarmed == std::optional<bool>(false) && left_trigger > 0.5f,
                       std::memory_order_relaxed);
  const float dx = static_cast<float>(g_raw_dx.exchange(0, std::memory_order_relaxed));
  const float dy = static_cast<float>(g_raw_dy.exchange(0, std::memory_order_relaxed));
  const float sens = camera_look_sensitivity();
  const bool invert_y = g_invert_y.load(std::memory_order_relaxed);
  std::optional<std::pair<float, float>> left_drag;
  std::optional<std::pair<float, float>> right_drag;
  {
    const std::lock_guard lock(g_drag_mutex);
    const float range = drag_range();
    left_drag = advance_drag(g_drag.left, left_drag_held, dx, dy, range, invert_y);
    right_drag = advance_drag(g_drag.right, right_drag_held, dx, dy, range, invert_y);
  }
  const auto smooth = [&] {
    const std::lock_guard lock(g_look_mutex);
    return g_look_filter.step(dx, dy, sens, invert_y, std::chrono::steady_clock::now());
  };
  // With the direct camera live, the mouse turns the camera itself, not the
  // stick; on menus, the map, the weapon wheel, and while `right_stick_mouse`
  // is held it stays here.
  float rx = 0.0f;
  float ry = 0.0f;
  if (right_drag) {
    rx = right_drag->first;
    ry = right_drag->second;
  } else if (left_drag) {
    // The mouse is the left stick's.
  } else if (flight_mouse) {
    const auto [mx, my] = smooth();
    left_x = stronger(left_x, mx);
    left_y = stronger(left_y, my);
  } else if (!rs_mouse_held && mousehook::camera_live()) {
    // The camera has the mouse.
  } else if (mapmouse::wheel_only() && g_map_open_hint.load(std::memory_order_relaxed)) {
    // On the map with `LARP_MAP_MOUSE=wheel` the mouse moves nothing.
  } else {
    const auto [sx, sy] = smooth();
    rx = sx;
    ry = sy;
  }
  // I / J / K / L as the right stick, inside the unit circle so diagonals do
  // not reach its corners.
  if (rx == 0.0f && ry == 0.0f) {
    const auto [kx, ky] = ijkl_right_stick(keys, flying, cfg.flight);
    rx = kx;
    ry = ky;
  }
  if (!driving && !flying && any_bound_vk_held(keys, mb, cfg.walk)) {
    const u32 bits = g_walk_scale_bits.load(std::memory_order_relaxed);
    const float scale = bits == 0 ? controls::DEFAULT_WALK_SCALE : std::bit_cast<float>(bits);
    const auto [wx, wy] = walk_stick(left_x, left_y, scale);
    left_x = wx;
    left_y = wy;
  }
  if (left_drag) {
    left_x = left_drag->first;
    left_y = left_drag->second;
  }
  PadState out;
  out.buttons = buttons;
  out.left_trigger = left_trigger;
  out.right_trigger = right_trigger;
  out.left_x = left_x;
  out.left_y = left_y;
  out.right_x = rx;
  out.right_y = ry;
  return out;
}

}  // namespace larp::hle::gameinput::mouse

namespace larp::hle::gameinput::controls {

const Controls* active() { return mouse::detail::active_controls(); }

}  // namespace larp::hle::gameinput::controls

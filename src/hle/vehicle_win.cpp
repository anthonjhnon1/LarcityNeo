// Opt-in vehicle controls for mouse and keyboard, build 1.0.2.1 only
// (port of larp-hle vehicle.rs at 06c7b857).
#include "larp/hle/vehicle.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/log.h"
#include "larp/hle/mapmouse.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "larp/hle/mousehook.h"
#include "larp/hle/runtime.h"
#include "larp/loader/callhook.h"

namespace larp::hle::vehicle {
namespace {

/// The first 16 hex digits of build 1.0.2.1's BLAKE3 hash.
constexpr std::string_view BUILD_1_0_2_1 = "b99f876b74d4a77f";

constexpr usize UI_FRONTEND_ACTIVE = 0x0984'8c01;
constexpr usize USER_PAUSE = 0x0abb'e2e0;
constexpr usize MENU_PAUSE = 0x0abb'e2e1;
constexpr usize SYS_PAUSE = 0x0744'6278;

/// The follow camera's call to its auto-center update
/// (`0x1407c5ee1: call 0x140b69900`).
constexpr usize AUTO_CENTER_CALL_SITE = 0x007c'5ee1;
constexpr usize AUTO_CENTER_UPDATE = 0x00b6'9900;

constexpr u64 CAM_DIR_PAUSED_OFF = 0x25e;

/// In `auto` mode, hold the vehicle camera free for 1.5 s after mouse motion,
/// then let the title smoothly auto-center behind the vehicle.
constexpr u64 AUTO_CENTER_IDLE_DELAY_US = 1'500'000;

constexpr u8 ENTITY_TYPE_VEHICLE = 2;
constexpr u32 INVALID_HANDLE_IDX = 0x0001'ffffu;
/// The vehicle's model info (`[veh + 0x20]`): `(u8 [+0x99] & 7) == 5` is a
/// vehicle's; `u32 [+0x1dc]` its type (1 plane, 5 helicopter, 6 blimp).
constexpr u8 MODEL_TYPE_MASK = 0x07;
constexpr u8 MODEL_TYPE_VEHICLE = 5;
constexpr u64 VEH_MODEL_TYPE_OFF = 0x1dc;
constexpr u32 VEH_TYPE_AIRCRAFT_MASK = 0x62;

constexpr usize PED_COMP_VEH_ALT = 0x46;
constexpr usize PED_COMP_VEHICLE = 0x47;
constexpr u32 PED_IN_VEHICLE_BIT = 0x20;

/// The ped pool, and the entity pools' ped entry.
constexpr usize PED_POOL = 0x0abb'6918;
constexpr usize ENTITY_POOL_PED = 0x0abb'e7d8;
/// The per-entity-type component registry; `+0x77` the seat component's slot.
constexpr usize GLOBAL_COMP_REGISTRY = 0x0abb'f3b0;
constexpr usize GLOBAL_COMP_REG_STRIDE = 0x238;
constexpr usize VEH_SEAT_COMP_SLOT_OFF = 0x77;

std::atomic<uptr> g_base{0};
std::atomic<uptr> g_ac_after{0};
std::atomic<bool> g_ac_hooked{false};
std::atomic<bool> g_keyboard_driving{false};
std::atomic<u8> g_auto_center_mode{static_cast<u8>(AutoCenterMode::On)};
std::atomic<u64> g_last_mouse_move_us{0};

struct AcCall {
  u64 real_ret;
  u64 auto_center;
  float heading;
  float pitch;
};

thread_local std::vector<AcCall> tl_ac_calls;

[[nodiscard]] AutoCenterMode mode_from_u8(u8 v) noexcept {
  switch (v) {
    case 1:
      return AutoCenterMode::Auto;
    case 2:
      return AutoCenterMode::Off;
    default:
      return AutoCenterMode::On;
  }
}

[[nodiscard]] std::string_view mode_str(AutoCenterMode m) noexcept {
  switch (m) {
    case AutoCenterMode::On:
      return "on";
    case AutoCenterMode::Auto:
      return "auto";
    case AutoCenterMode::Off:
      return "off";
  }
  return "on";
}

[[nodiscard]] std::string_view seat_str(Seat s) noexcept {
  switch (s) {
    case Seat::None:
      return "None";
    case Seat::Driver:
      return "Driver";
    case Seat::AircraftPilot:
      return "AircraftPilot";
    case Seat::Passenger:
      return "Passenger";
  }
  return "None";
}

[[nodiscard]] u64 now_us() noexcept {
  static const auto kStart = std::chrono::steady_clock::now();
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - kStart)
          .count();
  return static_cast<u64>(elapsed >= 0 ? elapsed : 0) + 1;
}

template <typename T>
[[nodiscard]] T read_unaligned(uptr addr) noexcept {
  T v{};
  std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(T));
  return v;
}

template <typename T>
void write_unaligned(uptr addr, const T& v) noexcept {
  std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(T));
}

[[nodiscard]] bool ptr_ok(u64 at) noexcept {
  return at >= 0x1'0000ULL && (at >> 47) == 0 && (at & 3ULL) == 0;
}

[[nodiscard]] bool ptr_ok_u16(u64 at) noexcept {
  return at >= 0x1'0000ULL && (at >> 47) == 0 && (at & 1ULL) == 0;
}

[[nodiscard]] bool starts_with_ignore_ascii_case(std::string_view s,
                                                 std::string_view prefix) noexcept {
  if (s.size() < prefix.size()) return false;
  for (usize i = 0; i < prefix.size(); ++i) {
    auto cs = static_cast<unsigned char>(s[i]);
    auto cp = static_cast<unsigned char>(prefix[i]);
    if (cs >= 'A' && cs <= 'Z') cs = static_cast<unsigned char>(cs - 'A' + 'a');
    if (cp >= 'A' && cp <= 'Z') cp = static_cast<unsigned char>(cp - 'A' + 'a');
    if (cs != cp) return false;
  }
  return true;
}

[[nodiscard]] bool should_bypass_auto_center() noexcept {
  const AutoCenterMode mode = mode_from_u8(g_auto_center_mode.load(std::memory_order_relaxed));
  return detail::should_bypass_auto_center_at(
      mode, g_last_mouse_move_us.load(std::memory_order_relaxed), now_us());
}

[[nodiscard]] std::optional<std::pair<float, float>> auto_center_state(u64 ac, u64 flag) noexcept {
  if (!should_bypass_auto_center() || (flag & 0xffULL) != 0 || !ptr_ok(ac) ||
      seat() == Seat::None) {
    return std::nullopt;
  }
  const u64 h_ptr = read_unaligned<u64>(static_cast<uptr>(ac + 0xd8));
  const u64 p_ptr = read_unaligned<u64>(static_cast<uptr>(ac + 0xe0));
  if (!ptr_ok(h_ptr) || !ptr_ok(p_ptr)) {
    return std::nullopt;
  }
  const float h = read_unaligned<float>(static_cast<uptr>(h_ptr));
  const float p = read_unaligned<float>(static_cast<uptr>(p_ptr));
  if (std::isfinite(h) && std::isfinite(p)) {
    return std::pair<float, float>{h, p};
  }
  return std::nullopt;
}

void reset_spring(uptr spring, float val) noexcept {
  write_unaligned<float>(spring, val);
  write_unaligned<float>(spring + 0x04, 0.0f);
  write_unaligned<float>(spring + 0x10, val);
  write_unaligned<float>(spring + 0x18, 1.0f);
}

void hold(u64 ac, float h, float p) noexcept {
  const std::array<float, 4> out = {h, p, 0.0f, 0.0f};
  const u64 out_ptr = read_unaligned<u64>(static_cast<uptr>(ac + 0xe8));
  if (ptr_ok(out_ptr)) {
    write_unaligned(static_cast<uptr>(out_ptr), out);
  }
  const uptr a = static_cast<uptr>(ac);
  write_unaligned(a + 0xf0, out);
  reset_spring(a + 0x48, 0.0f);
  reset_spring(a + 0x64, 0.0f);
  reset_spring(a + 0x80, h);
  reset_spring(a + 0x9c, p);
  write_unaligned<float>(a + 0x178, 0.0f);
}

void ac_entered(callhook::Regs* regs) {
  if (regs == nullptr) return;
  const auto state = auto_center_state(regs->rcx, regs->rdx);
  if (!state.has_value()) return;
  tl_ac_calls.push_back(AcCall{
      .real_ret = regs->ret,
      .auto_center = regs->rcx,
      .heading = state->first,
      .pitch = state->second,
  });
  regs->ret = static_cast<u64>(g_ac_after.load(std::memory_order_relaxed));
}

void ac_returned(u64 /*rax*/, u64* slot) {
  if (tl_ac_calls.empty()) {
    runtime::hook_return_lost("the vehicle camera auto-center hook (vehicle)");
  }
  const AcCall call = tl_ac_calls.back();
  tl_ac_calls.pop_back();
  *slot = call.real_ret;
  hold(call.auto_center, call.heading, call.pitch);
}

void install_auto_center(uptr base, AutoCenterMode mode) {
  auto stub = callhook::after_stub(&ac_returned);
  if (!stub) {
    LARP_LOG(Warn, "hle.vehicle", "auto-center not hooked (after_stub failed)");
    return;
  }
  g_ac_after.store(*stub, std::memory_order_relaxed);
  auto res = callhook::redirect_call(base + AUTO_CENTER_CALL_SITE, base + AUTO_CENTER_UPDATE,
                                     &ac_entered);
  if (res) {
    g_ac_hooked.store(true, std::memory_order_release);
    LARP_LOG(Info, "hle.vehicle",
             "camera auto-center hook installed (F8 cycles auto/off/on)",
             ::larp::log_arg("mode", mode_str(mode)));
  } else {
    LARP_LOG(Warn, "hle.vehicle",
             "auto-center call not hooked, the title's auto-center stays");
  }
}

[[nodiscard]] bool in_play(uptr base) noexcept {
  if (mapmouse::is_map_active()) return false;
  return read_unaligned<u8>(base + UI_FRONTEND_ACTIVE) == 0 &&
         read_unaligned<u8>(base + USER_PAUSE) == 0 &&
         read_unaligned<u8>(base + MENU_PAUSE) == 0 &&
         read_unaligned<u8>(base + SYS_PAUSE) == 0 &&
         read_unaligned<u64>(base + detail::LOCAL_PLAYER) != 0;
}

[[nodiscard]] bool director_rendering(u64 dir, u64 dominant) noexcept {
  if (!ptr_ok(dir)) return false;
  if (dir == dominant) return true;
  const u32 render_state =
      read_unaligned<u32>(static_cast<uptr>(dir + detail::CAM_DIR_RENDER_STATE_OFF));
  const u8 paused = read_unaligned<u8>(static_cast<uptr>(dir + CAM_DIR_PAUSED_OFF));
  return paused == 0 && render_state < 3;
}

[[nodiscard]] std::optional<std::pair<u64, u64>> ecs_slot_ptr_with_size(
    usize ent_idx, usize stride, u64 map, u64 pools, usize comp_id) noexcept {
  if (ent_idx == static_cast<usize>(INVALID_HANDLE_IDX) || stride < 1 || stride > 512 ||
      comp_id >= stride || !ptr_ok_u16(map) || !ptr_ok(pools)) {
    return std::nullopt;
  }
  const u16 slot = read_unaligned<u16>(static_cast<uptr>(map) + (ent_idx * stride + comp_id) * 2);
  if (slot == 0xffffu) return std::nullopt;
  const u64 pool_base = read_unaligned<u64>(static_cast<uptr>(pools + static_cast<u64>(comp_id) * 16));
  const u64 elem_size =
      read_unaligned<u64>(static_cast<uptr>(pools + static_cast<u64>(comp_id) * 16 + 8));
  if (!ptr_ok(pool_base) || elem_size < 1 || elem_size > 0x4'0000ULL) {
    return std::nullopt;
  }
  const u64 offset = static_cast<u64>(slot) * elem_size;
  if (pool_base > std::numeric_limits<u64>::max() - offset) return std::nullopt;
  const u64 comp = pool_base + offset;
  if (!ptr_ok(comp)) return std::nullopt;
  return std::pair<u64, u64>{comp, elem_size};
}

[[nodiscard]] std::optional<u64> ecs_slot_ptr(usize ent_idx, usize stride, u64 map, u64 pools,
                                              usize comp_id) noexcept {
  auto r = ecs_slot_ptr_with_size(ent_idx, stride, map, pools, comp_id);
  return r.has_value() ? std::optional<u64>(r->first) : std::nullopt;
}

[[nodiscard]] std::optional<std::pair<u64, u64>> ped_comp_with_size(uptr base, u32 ped_handle,
                                                                    usize comp_id) noexcept {
  if ((ped_handle & 0x003e'0000u) != 0x0006'0000u) return std::nullopt;
  const usize stride = read_unaligned<u32>(base + detail::PED_COMP_STRIDE);
  const u64 map = read_unaligned<u64>(base + detail::PED_COMP_MAP);
  const u64 pools = read_unaligned<u64>(base + detail::PED_COMP_POOLS);
  return ecs_slot_ptr_with_size(static_cast<usize>(ped_handle & INVALID_HANDLE_IDX), stride, map,
                                pools, comp_id);
}

[[nodiscard]] std::optional<u64> ped_comp(uptr base, u32 ped_handle, usize comp_id) noexcept {
  auto r = ped_comp_with_size(base, ped_handle, comp_id);
  return r.has_value() ? std::optional<u64>(r->first) : std::nullopt;
}

[[nodiscard]] std::optional<u64> ped_from_pool_ref(uptr base, u32 ped_ref) noexcept {
  const u32 idx = ped_ref & INVALID_HANDLE_IDX;
  if (idx == INVALID_HANDLE_IDX) return std::nullopt;
  u64 pool = read_unaligned<u64>(base + PED_POOL);
  if (!ptr_ok(pool)) {
    pool = read_unaligned<u64>(base + ENTITY_POOL_PED);
  }
  if (!ptr_ok(pool)) return std::nullopt;
  const u64 storage = read_unaligned<u64>(static_cast<uptr>(pool));
  const u64 elem_size = read_unaligned<u32>(static_cast<uptr>(pool + 0x08));
  const u64 flags_ptr = read_unaligned<u64>(static_cast<uptr>(pool + 0x28));
  const u32 occ_mask = read_unaligned<u32>(static_cast<uptr>(pool + 0x30));
  if (!ptr_ok(storage) || !ptr_ok(flags_ptr) || occ_mask == 0 || elem_size < 1 ||
      elem_size > 0x4'0000ULL) {
    return std::nullopt;
  }
  const u32 flag = read_unaligned<u32>(static_cast<uptr>(flags_ptr + static_cast<u64>(idx) * 4));
  if ((flag & occ_mask) != occ_mask || (flag & 0x07fe'0000u) != (ped_ref & 0xfffe'0000u)) {
    return std::nullopt;
  }
  const u64 offset = static_cast<u64>(idx) * elem_size;
  if (storage > std::numeric_limits<u64>::max() - offset) return std::nullopt;
  const u64 ped = storage + offset;
  if (ptr_ok(ped) && read_unaligned<u8>(static_cast<uptr>(ped + 0x30)) == detail::ENTITY_TYPE_PED) {
    return ped;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<u64> vehicle_ped_is_in(uptr base, u64 player, u32 ped_handle) noexcept {
  if (read_unaligned<u8>(static_cast<uptr>(player + 0x30)) != detail::ENTITY_TYPE_PED) {
    return std::nullopt;
  }
  if (const auto comp = ped_comp(base, ped_handle, PED_COMP_VEHICLE); comp.has_value()) {
    const u32 flags = read_unaligned<u32>(static_cast<uptr>(*comp + 0x10));
    const u64 veh = read_unaligned<u64>(static_cast<uptr>(*comp + 0x898));
    if ((flags & PED_IN_VEHICLE_BIT) != 0 && ptr_ok(veh) &&
        read_unaligned<u8>(static_cast<uptr>(veh + 0x30)) == ENTITY_TYPE_VEHICLE) {
      return veh;
    }
  }
  if (const auto comp = ped_comp(base, ped_handle, PED_COMP_VEH_ALT); comp.has_value()) {
    if ((read_unaligned<u8>(static_cast<uptr>(*comp + 0xdb2)) & 1u) != 0) {
      const u64 veh = read_unaligned<u64>(static_cast<uptr>(*comp + 0xda0));
      if (ptr_ok(veh) &&
          read_unaligned<u8>(static_cast<uptr>(veh + 0x30)) == ENTITY_TYPE_VEHICLE) {
        return veh;
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<u64> veh_seat_comp(uptr base, u32 veh_handle) noexcept {
  if ((veh_handle & 0x003e'0000u) != 0x0004'0000u) return std::nullopt;
  const usize ent_idx = static_cast<usize>(veh_handle & INVALID_HANDLE_IDX);
  const usize type_idx = static_cast<usize>((veh_handle >> 17) & 0x1fu);
  const uptr reg = base + GLOBAL_COMP_REGISTRY + type_idx * GLOBAL_COMP_REG_STRIDE;
  const usize stride = read_unaligned<u32>(reg + 0x14);
  const usize comp_slot = read_unaligned<u8>(reg + VEH_SEAT_COMP_SLOT_OFF);
  if (comp_slot == 0xff) return std::nullopt;
  const u64 map = read_unaligned<u64>(reg + 0x20);
  const u64 pools = read_unaligned<u64>(reg + 0x30);
  return ecs_slot_ptr(ent_idx, stride, map, pools, comp_slot);
}

[[nodiscard]] bool is_driver_of(uptr base, u64 veh, u64 player) noexcept {
  const u32 veh_handle = read_unaligned<u32>(static_cast<uptr>(veh + 0x9c));
  const auto seat_comp = veh_seat_comp(base, veh_handle);
  if (!seat_comp.has_value()) return false;
  const u64 seat_mgr = *seat_comp + 0x40;
  const usize driver_seat = read_unaligned<u8>(static_cast<uptr>(seat_mgr));
  if (driver_seat > 0x0f) return false;
  const u32 ped_ref =
      read_unaligned<u32>(static_cast<uptr>(seat_mgr + 0x44 + static_cast<u64>(driver_seat) * 4));
  const auto driver = ped_from_pool_ref(base, ped_ref);
  return driver.has_value() && *driver == player;
}

[[nodiscard]] bool is_aircraft(u64 veh) noexcept {
  veh &= ~0x0fULL;
  if (!ptr_ok(veh)) return false;
  const u64 model_info = read_unaligned<u64>(static_cast<uptr>(veh + 0x20));
  if (!ptr_ok(model_info) ||
      (read_unaligned<u8>(static_cast<uptr>(model_info + 0x99)) & MODEL_TYPE_MASK) !=
          MODEL_TYPE_VEHICLE) {
    return false;
  }
  const u32 veh_type = read_unaligned<u32>(static_cast<uptr>(model_info + VEH_MODEL_TYPE_OFF));
  return veh_type <= 6 && ((VEH_TYPE_AIRCRAFT_MASK >> veh_type) & 1u) != 0;
}

}  // namespace

namespace detail {

bool should_bypass_auto_center_at(AutoCenterMode mode, u64 last_move_us, u64 now) noexcept {
  switch (mode) {
    case AutoCenterMode::Off:
      return true;
    case AutoCenterMode::On:
      return false;
    case AutoCenterMode::Auto: {
      if (last_move_us == 0) return false;
      const u64 delta = now > last_move_us ? (now - last_move_us) : 0;
      return delta < AUTO_CENTER_IDLE_DELAY_US;
    }
  }
  return false;
}

std::pair<bool, std::string_view> cinematic_camera_active_in(uptr base) noexcept {
  const u64 dominant = read_unaligned<u64>(base + CAM_DOMINANT_DIRECTOR);
  const u64 gameplay = read_unaligned<u64>(base + CAM_GAMEPLAY_DIRECTOR);
  const u64 cin_a = read_unaligned<u64>(base + CAM_CINEMATIC_DIRECTOR);
  const u64 cin_b = read_unaligned<u64>(base + CAM_CINEMATIC_ALT_DIRECTOR);
  if (director_rendering(cin_a, dominant)) {
    return {true, "cinematic_1470"};
  }
  if (director_rendering(cin_b, dominant)) {
    return {true, "cinematic_1478"};
  }
  if (ptr_ok(dominant) && ptr_ok(gameplay) && dominant != gameplay) {
    return {true, "non_gameplay"};
  }
  return {false, "gameplay"};
}

std::optional<u32> equipped_weapon_hash_in(uptr base) noexcept {
  const u64 player = read_unaligned<u64>(base + LOCAL_PLAYER);
  if (!ptr_ok(player) || read_unaligned<u8>(static_cast<uptr>(player + 0x30)) != ENTITY_TYPE_PED) {
    return std::nullopt;
  }
  const u32 ped_handle = read_unaligned<u32>(static_cast<uptr>(player + 0x9c));
  const auto comp = ped_comp_with_size(base, ped_handle, PED_COMP_WEAPON);
  if (!comp.has_value() || comp->second < PED_WEAPON_HASH_OFF + 4) {
    return std::nullopt;
  }
  return read_unaligned<u32>(static_cast<uptr>(comp->first + PED_WEAPON_HASH_OFF));
}

}  // namespace detail

void note_mouse_motion() noexcept {
  if (g_ac_hooked.load(std::memory_order_relaxed) &&
      g_auto_center_mode.load(std::memory_order_relaxed) ==
          static_cast<u8>(AutoCenterMode::Auto)) {
    g_last_mouse_move_us.store(now_us(), std::memory_order_relaxed);
  }
}

bool auto_center_hook_active() noexcept { return g_ac_hooked.load(std::memory_order_relaxed); }

void set_auto_center_mode(AutoCenterMode mode) noexcept {
  g_auto_center_mode.store(static_cast<u8>(mode), std::memory_order_release);
}

AutoCenterMode cycle_auto_center() noexcept {
  u8 cur = g_auto_center_mode.load(std::memory_order_acquire);
  AutoCenterMode next = AutoCenterMode::On;
  for (;;) {
    switch (mode_from_u8(cur)) {
      case AutoCenterMode::Auto:
        next = AutoCenterMode::Off;
        break;
      case AutoCenterMode::Off:
        next = AutoCenterMode::On;
        break;
      case AutoCenterMode::On:
        next = AutoCenterMode::Auto;
        break;
    }
    if (g_auto_center_mode.compare_exchange_weak(cur, static_cast<u8>(next),
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
      break;
    }
  }
  LARP_LOG(Info, "hle.vehicle", "camera auto-center cycled (F8)",
           ::larp::log_arg("mode", mode_str(next)));
  return next;
}

bool keyboard_driving() noexcept { return g_keyboard_driving.load(std::memory_order_relaxed); }

void install(std::string_view blake3_hex, uptr base) {
  const bool driving = gameinput::mouse::keyboard_driving_wanted();
  const AutoCenterMode ac_mode = gameinput::mouse::vehicle_auto_center_mode();
  const bool hook_auto_center = ac_mode != AutoCenterMode::On || mousehook::active();
  const bool weapon_read = gameinput::mouse::weapon_read_wanted();
  const bool flight_keys = gameinput::mouse::flight_keys_wanted();
  if (!driving && !hook_auto_center && !weapon_read && !flight_keys) {
    return;
  }
  if (!starts_with_ignore_ascii_case(blake3_hex, BUILD_1_0_2_1)) {
    LARP_LOG(Warn, "hle.vehicle",
             "not for this build, keyboard driving and the auto-center switch stay off");
    return;
  }
  g_base.store(base, std::memory_order_release);
  g_auto_center_mode.store(static_cast<u8>(ac_mode), std::memory_order_release);
  if (driving) {
    g_keyboard_driving.store(true, std::memory_order_relaxed);
    LARP_LOG(Info, "hle.vehicle",
             "keyboard driving on (W / S are gas / brake at the wheel)");
  }
  if (hook_auto_center) {
    install_auto_center(base, ac_mode);
  }
}

Seat seat() noexcept {
  static std::atomic<u8> last{0};
  const uptr base = g_base.load(std::memory_order_acquire);
  Seat current = Seat::None;
  if (base != 0 && in_play(base)) {
    const u64 player = read_unaligned<u64>(base + detail::LOCAL_PLAYER);
    if (ptr_ok(player)) {
      const u32 handle = read_unaligned<u32>(static_cast<uptr>(player + 0x9c));
      if (const auto veh = vehicle_ped_is_in(base, player, handle); veh.has_value()) {
        if (is_driver_of(base, *veh, player)) {
          current = is_aircraft(*veh) ? Seat::AircraftPilot : Seat::Driver;
        } else {
          current = Seat::Passenger;
        }
      }
    }
  }
  const u8 code = static_cast<u8>(current);
  if (last.exchange(code, std::memory_order_relaxed) != code) {
    LARP_LOG(Debug, "hle.vehicle", "seat changed", ::larp::log_arg("seat", seat_str(current)));
  }
  return current;
}

bool is_cinematic_camera_active() noexcept {
  static std::atomic<bool> last{false};
  const uptr base = g_base.load(std::memory_order_acquire);
  std::pair<bool, std::string_view> state = {false, "inactive"};
  if (base != 0 && in_play(base)) {
    state = detail::cinematic_camera_active_in(base);
  }
  if (last.exchange(state.first, std::memory_order_relaxed) != state.first) {
    LARP_LOG(Debug, "hle.vehicle", "cinematic camera changed",
             ::larp::log_arg("cinematic", state.first),
             ::larp::log_arg("director", state.second));
  }
  return state.first;
}

std::optional<u32> equipped_weapon_hash() noexcept {
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0 || !in_play(base)) return std::nullopt;
  return detail::equipped_weapon_hash_in(base);
}

std::optional<bool> is_unarmed() noexcept {
  static std::atomic<u8> last{0xff};
  const auto hash = equipped_weapon_hash();
  const std::optional<bool> unarmed =
      hash.has_value() ? std::optional<bool>(*hash == detail::WEAPON_UNARMED_HASH) : std::nullopt;
  const u8 code = !unarmed.has_value() ? 0 : (*unarmed ? 2 : 1);
  if (last.exchange(code, std::memory_order_relaxed) != code) {
    LARP_LOG(Debug, "hle.vehicle", "local player unarmed state changed",
             ::larp::log_arg("state", code));
  }
  return unarmed;
}

}  // namespace larp::hle::vehicle

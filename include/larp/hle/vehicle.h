// Opt-in vehicle controls for mouse and keyboard, build 1.0.2.1 only
// (port of larp-hle vehicle.rs at 06c7b857; implemented in
// src/hle/vehicle_win.cpp):
// - Keyboard driving (`keyboard_driving = 1` / `LARP_KEYBOARD_DRIVING=1`)
// - Pilot-seat flight keys (`flight_*` / `flight_gear`)
// - Vehicle camera auto-center bypass (`vehicle_auto_center` / F8 cycling)
// - Cinematic camera director detection and equipped weapon / unarmed read
#pragma once

#include <optional>
#include <string_view>
#include <utility>

#include "larp/core/base.h"

namespace larp::hle::vehicle {

/// Where the local player sits.
enum class Seat : u8 {
  /// On foot (or not known).
  None,
  Driver,
  AircraftPilot,
  Passenger,
};

/// Vehicle camera auto-centre (`vehicle_auto_center`).
enum class AutoCenterMode : u8 {
  /// The title's own: the camera centres behind the vehicle.
  On = 0,
  /// Free for 1.5 s after the mouse moved, then centred smoothly.
  Auto = 1,
  /// Never centred while in a vehicle.
  Off = 2,
};

#ifdef _WIN32

/// Turns on what `controls.ini` / the environment ask for, if the image is
/// build 1.0.2.1 (`blake3_hex`). `base` is the mapped title image and no title
/// thread runs yet.
void install(std::string_view blake3_hex, uptr base);

/// Where the local player sits: none on foot, out of play, or when no feature is on.
[[nodiscard]] Seat seat() noexcept;

/// Keyboard driving is on (and the build known).
[[nodiscard]] bool keyboard_driving() noexcept;

/// Returns `true` when the title's Cinematic Camera (or another non-gameplay
/// camera director) is rendering.
[[nodiscard]] bool is_cinematic_camera_active() noexcept;

/// Returns the local player's currently equipped weapon hash from ECS component
/// `0x4b` (`+0x1714`), or `std::nullopt` when out of play or unsupported.
[[nodiscard]] std::optional<u32> equipped_weapon_hash() noexcept;

/// Returns `true` when the local player is unarmed (`WEAPON_UNARMED`),
/// `false` when holding a weapon, or `std::nullopt` when unknown / out of play.
[[nodiscard]] std::optional<bool> is_unarmed() noexcept;

/// Records live mouse motion for `vehicle_auto_center = auto` (1.5 s hold).
void note_mouse_motion() noexcept;

/// Whether the vehicle camera auto-center call hook is installed (`F8` cycling available).
[[nodiscard]] bool auto_center_hook_active() noexcept;

/// Updates the live vehicle camera auto-center mode (used by `F10 -> Controls`).
void set_auto_center_mode(AutoCenterMode mode) noexcept;

/// Cycles vehicle camera auto-center mode live (`F8`: `auto -> off -> on -> auto`).
[[nodiscard]] AutoCenterMode cycle_auto_center() noexcept;

/// Internals exposed for unit tests.
namespace detail {

inline constexpr usize CAM_GAMEPLAY_DIRECTOR = 0x099f'ece8;
inline constexpr usize CAM_CINEMATIC_DIRECTOR = 0x098c'1470;
inline constexpr usize CAM_CINEMATIC_ALT_DIRECTOR = 0x098c'1478;
inline constexpr usize CAM_DOMINANT_DIRECTOR = 0x098c'14e8;
inline constexpr u64 CAM_DIR_RENDER_STATE_OFF = 0x258;
inline constexpr usize LOCAL_PLAYER = 0x0ab5'6e38;
inline constexpr usize PED_COMP_STRIDE = 0x0abb'eecc;
inline constexpr usize PED_COMP_MAP = 0x0abb'eed8;
inline constexpr usize PED_COMP_POOLS = 0x0abb'eee8;
inline constexpr usize PED_COMP_WEAPON = 0x4b;
inline constexpr u64 PED_WEAPON_HASH_OFF = 0x1714;
inline constexpr u32 WEAPON_UNARMED_HASH = 0xa271'9263u;
inline constexpr u8 ENTITY_TYPE_PED = 3;

[[nodiscard]] bool should_bypass_auto_center_at(AutoCenterMode mode, u64 last_move_us,
                                                u64 now_us) noexcept;
[[nodiscard]] std::pair<bool, std::string_view> cinematic_camera_active_in(uptr base) noexcept;
[[nodiscard]] std::optional<u32> equipped_weapon_hash_in(uptr base) noexcept;

}  // namespace detail

#else

inline void install(std::string_view, uptr) noexcept {}
[[nodiscard]] inline Seat seat() noexcept { return Seat::None; }
[[nodiscard]] inline bool keyboard_driving() noexcept { return false; }
[[nodiscard]] inline bool is_cinematic_camera_active() noexcept { return false; }
[[nodiscard]] inline std::optional<u32> equipped_weapon_hash() noexcept { return std::nullopt; }
[[nodiscard]] inline std::optional<bool> is_unarmed() noexcept { return std::nullopt; }
inline void note_mouse_motion() noexcept {}
[[nodiscard]] inline bool auto_center_hook_active() noexcept { return false; }
inline void set_auto_center_mode(AutoCenterMode) noexcept {}
[[nodiscard]] inline AutoCenterMode cycle_auto_center() noexcept { return AutoCenterMode::On; }

#endif

}  // namespace larp::hle::vehicle

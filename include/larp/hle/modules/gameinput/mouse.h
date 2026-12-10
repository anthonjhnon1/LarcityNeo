// Mouse and keyboard as a pad (`LARP_CONTROLS=auto|mnk|pad`): the engine half
// of the port of larp-hle modules/gameinput/mouse.rs at 06c7b857.
// Declarations, implemented in src/hle/modules/gameinput/mouse_win.cpp. The
// settings half (`controls.ini`, its keys, profiles and options) is
// gameinput/controls.h; what it resolves is this engine's store.
//
// - Raw Input (`WM_INPUT`) mouse look, smoothed onto the right stick
// - Mouse buttons: left = right trigger, right = left trigger, middle = right
//   stick click, the side buttons the shoulders
// - The wheel (`WM_MOUSEWHEEL`) presses D-pad left / right (`wheel_invert`)
// - The capture is taken on a click in the window (while the keys are mapped)
//   and let go with the focus, on F10 (the settings menu) and F6
// - With `LARP_CONTROLS=pad` the cursor is hidden only over the client area
//   while the game window is the foreground one
// - While captured, the cursor is locked to the centre (`ClipCursor` 1x1) so
//   relative raw input does not stall at the window's edges
// - On the world map the mouse is let go and drives the map (larp/hle/
//   mapmouse.h); it is taken back when the map closes. With
//   `LARP_MAP_MOUSE=wheel` it stays captured there
// - With the direct camera (larp/hle/mousehook.h) live, the mouse turns the
//   camera itself and the right stick rests
//
// Where the player sits and what is in hand come from larp/hle/vehicle.h, a
// stand-in for larp-hle vehicle.rs: on foot, weapon unknown. Keyboard
// driving, the pilot's seat, `lmb_melee` and `ads_sensitivity` are complete
// here and take effect when that file is ported.
//
// Not ported: everything that writes `controls.ini` (see controls.h), so the
// `[` / `]` sensitivity keys change the running value only; the F10 menu's
// Controls tab (`format_binding`, `rebind_control`, ...).
#pragma once

#include <array>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/vehicle.h"

namespace larp::hle::gameinput::mouse {

using ControlsMode = controls::Mode;
using vehicle::AutoCenterMode;
/// The file's bindings (the Rust's `Bindings`).
using Bindings = controls::Keys;
using controls::FlightBinds;

/// `LARP_CONTROLS` (or `DARNER_CONTROLS`), read once.
[[nodiscard]] ControlsMode controls_mode();

/// Mouse and keyboard is on: not `LARP_CONTROLS=pad`, and `enabled` in the
/// file. Reads `controls.ini` at the first call.
[[nodiscard]] bool mnk_enabled();

/// The player holds `right_stick_mouse` (Alt by default) under the direct
/// camera, or a puzzle drag or the flying mouse has the mouse: it is on a
/// stick, not the camera.
[[nodiscard]] bool right_stick_mouse_active() noexcept;

inline constexpr float MIN_SENS = 0.05f;
inline constexpr float MAX_SENS = 10.0f;

/// The settings menu waits for a key or mouse button to bind.
void set_capturing_rebind(bool capturing) noexcept;
/// The mouse button pressed while it waited (a virtual key), once.
[[nodiscard]] std::optional<u8> take_rebind_mouse_vk() noexcept;

/// `enabled` as it is now.
[[nodiscard]] bool live_enabled();
/// `wheel_invert` as it is now.
[[nodiscard]] bool wheel_invert();

/// The look sensitivity times `factor`, clamped to MIN_SENS..MAX_SENS; the
/// new value (not saved, see the header).
float adjust_sensitivity(float factor);

/// The mouse is captured for the look.
[[nodiscard]] bool mouse_captured() noexcept;

/// Drops the motion and wheel turns gathered and rests the look's filter
/// (the keys' turn ended, or the capture did).
void discard_motion();

/// The look sensitivity (`sensitivity`, `LARP_MOUSE_SENS`; 1.0 by default),
/// never multiplied by `ads_sensitivity`.
[[nodiscard]] float look_sensitivity();
/// The camera's: look_sensitivity() times `ads_sensitivity` while aiming a
/// weapon. Used by the pad and the direct camera.
[[nodiscard]] float camera_look_sensitivity();
/// Whether `lmb_melee` or `ads_sensitivity` want the equipped weapon read.
[[nodiscard]] bool weapon_read_wanted();
/// `vehicle_auto_center`, `LARP_VEHICLE_AUTO_CENTER`.
[[nodiscard]] AutoCenterMode vehicle_auto_center_mode();
/// Whether the title's vehicle camera auto-centre is on (`on` or `auto`).
[[nodiscard]] bool vehicle_auto_center();
/// Whether keyboard driving is asked for (`keyboard_driving`).
[[nodiscard]] bool keyboard_driving_wanted();
/// Whether any pilot-seat flight key is bound.
[[nodiscard]] bool flight_keys_wanted();
/// Whether the mouse's vertical look is inverted (`invert_y`).
[[nodiscard]] bool look_invert_y();

/// Registers raw mouse input for `hwnd` if no window has it yet.
void register_raw_mouse(void* hwnd);

/// Takes, moves or lets go the relative mouse capture for `hwnd`. Returns
/// true when `capture` and `hwnd` now holds it (raw input registered for
/// it); false when letting go, or when it could not be taken (`hwnd` null,
/// mouse and keyboard off, or raw input not registered: whoever had the
/// capture keeps it).
bool set_capture(void* hwnd, bool capture);

/// A window message of the title's or the presenter's window. Returns
/// whether it was taken (the window does not get it).
bool handle_window_message(void* hwnd, u32 message, uptr wparam, iptr lparam);

/// The pad mouse and keyboard make now, `keys` the keyboard's held keys as
/// the poll has them.
[[nodiscard]] PadState mnk_pad(std::span<const KeyState> keys);

/// The pure parts, for the implementation and its tests.
namespace detail {

// The mouse buttons held (the Rust's `MB_*`; those names are <windows.h>'s).
inline constexpr u32 BUTTON_LEFT = 1u << 0;
inline constexpr u32 BUTTON_RIGHT = 1u << 1;
inline constexpr u32 BUTTON_MIDDLE = 1u << 2;
inline constexpr u32 BUTTON_X1 = 1u << 3;
inline constexpr u32 BUTTON_X2 = 1u << 4;

/// Whether `vk` is held in `keys`. The poll reports Shift, Ctrl and Alt by
/// side only (0xA0..0xA5), so their generic keys (0x10..0x12) are either
/// side's.
[[nodiscard]] bool key_held(std::span<const KeyState> keys, u8 vk) noexcept;
/// Whether the bound `vk` is held: a mouse button (virtual keys 1, 2, 4, 5,
/// 6) in `mb`, else a key in `keys`.
[[nodiscard]] bool bound_vk_held(std::span<const KeyState> keys, u32 mb, u8 vk) noexcept;
[[nodiscard]] bool any_bound_vk_held(std::span<const KeyState> keys, u32 mb, std::span<const u8> vks) noexcept;
/// Whether a Windows Alt system chord (Alt+Enter, Alt+Tab, Alt+F4) is held,
/// so those keys reach neither the bindings nor the stick holds
/// (upstream 9112afa7).
[[nodiscard]] bool is_alt_system_chord(std::span<const KeyState> keys) noexcept;
/// The mouse's stick holds this poll: the right-stick mouse (under the
/// direct camera) and the two puzzle drags. Each yields to an Alt system
/// chord.
struct StickHolds {
  bool right_stick_mouse = false;
  bool left_drag = false;
  bool right_drag = false;
  friend bool operator==(const StickHolds&, const StickHolds&) = default;
};
[[nodiscard]] StickHolds mouse_stick_holds(const Bindings& cfg, std::span<const KeyState> keys, u32 mb,
                                           bool direct_active, bool captured, bool map_open) noexcept;
/// Whether `vk` names a mouse button, not a keyboard key.
[[nodiscard]] constexpr bool is_mouse_vk(u8 vk) noexcept {
  return vk == 0x01 || vk == 0x02 || vk == 0x04 || vk == 0x05 || vk == 0x06;
}

/// `base`, times `ads_mult` while aiming a weapon; at least 0.01.
[[nodiscard]] float effective_look_sensitivity(float base, float ads_mult, bool armed_aiming) noexcept;

/// On foot and unarmed, the left button also presses X (melee) when
/// `enabled`. Unknown weapon state: nothing, so hip fire never reloads.
void apply_lmb_melee(bool on_foot, bool wheel_open, u32 mb, bool enabled, std::optional<bool> unarmed,
                     u32& buttons) noexcept;

/// The left stick shortened to `scale` (its direction kept) while walking.
[[nodiscard]] std::pair<float, float> walk_stick(float x, float y, float scale) noexcept;

[[nodiscard]] bool needs_raw_input_registration(uptr current_target, uptr hwnd, bool force_retarget) noexcept;
[[nodiscard]] bool active_capture_matches(bool captured, uptr capture_hwnd, uptr hwnd) noexcept;
[[nodiscard]] bool owns_window_focus(uptr capture_hwnd, uptr raw_input_hwnd, uptr hwnd) noexcept;

/// What the open world map does with a window message: whether the mouse is
/// let go for it (and taken back once the map closes), and whether the
/// message goes to the map instead of the play handling.
struct MapRoute {
  bool let_go = false;
  bool to_map = false;

  friend constexpr bool operator==(const MapRoute&, const MapRoute&) = default;
};
/// With `wheel_only` (`LARP_MAP_MOUSE=wheel`) the mouse is never let go and
/// the map gets the wheel alone.
[[nodiscard]] MapRoute map_route(bool wheel_only, u32 message) noexcept;

/// `WM_SETCURSOR` over the client area of the foreground window.
[[nodiscard]] bool should_hide_pad_cursor(u32 message, iptr lparam, bool foreground) noexcept;

/// Raw mouse counts as a right-stick vector: the velocity filtered (20 ms),
/// lifted radially past the title's dead zone (0.24) with its direction
/// kept; at rest 40 ms after the last motion.
struct LookFilter {
  float vx = 0.0f;
  float vy = 0.0f;
  std::optional<Instant> last;
  std::optional<Instant> last_motion;

  /// `dx`, `dy` the counts since the last step; `sens` 1.0 makes about 800
  /// counts a second a full stick.
  std::pair<float, float> step(float dx, float dy, float sens, bool invert_y, Instant now) noexcept;
  void rest() noexcept;
};

/// (x, y) brought inside the unit circle.
[[nodiscard]] std::pair<float, float> normalize_unit_circle(float x, float y) noexcept;

/// The pad buttons the bindings press: `driving` at the wheel with keyboard
/// driving on (Shift / Ctrl lean, the handbrake key is A, horn / radio /
/// headlights keys act), `cinematic` the cinematic camera there (the
/// handbrake key keeps its on-foot button), `direct_active` the direct
/// camera hook is in (its `right_stick_mouse` key claims a mouse button).
[[nodiscard]] u32 eval_buttons(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, bool driving,
                               bool cinematic, bool direct_active) noexcept;

/// At the wheel: the move keys are gas and brake, Shift / Ctrl lean; the left
/// button fires (RB) unless the cinematic camera is on.
void apply_driving_overrides(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, bool radial_wheel_active,
                             bool cinematic, u32& buttons, float& left_trigger, float& right_trigger,
                             float& left_y) noexcept;

/// The title's stick dead zone, cleared radially for the puzzle drag.
inline constexpr float DRAG_DEAD_ZONE = 0.24f;
/// Drags shorter than this (stick units) stay centred.
inline constexpr float DRAG_REST = 0.02f;

/// The stick's place after `dx`, `dy` mouse counts: `range` counts make a
/// full stick, mouse up is stick up (unless `invert_y`), inside the unit
/// circle.
[[nodiscard]] std::pair<float, float> drag_step(std::pair<float, float> pos, float dx, float dy, float range,
                                                bool invert_y) noexcept;
/// The stick a drag place gives the title: centred while short, else its
/// direction kept and its length lifted past the dead zone.
[[nodiscard]] std::pair<float, float> drag_output(std::pair<float, float> pos) noexcept;
/// One stick's drag: held, it starts at the centre and follows the mouse;
/// released, it is gone.
std::optional<std::pair<float, float>> advance_drag(std::optional<std::pair<float, float>>& slot, bool held, float dx,
                                                    float dy, float range, bool invert_y) noexcept;

/// eval_buttons in the pilot's seat: keys bound to flying do that only.
[[nodiscard]] u32 eval_flight_buttons(const Bindings& cfg, std::span<const KeyState> keys, u32 mb,
                                      bool direct_active);

/// The pilot's-seat keys on the pad the title's aircraft read (RT / LT
/// throttle, X / B yaw, the left stick pitch and roll, RB fire, L3 the
/// landing gear). Move keys that are not flight keys still move the stick.
void apply_flight_overrides(const Bindings& cfg, std::span<const KeyState> keys, u32 mb, u32& buttons,
                            float& left_trigger, float& right_trigger, float& left_x, float& left_y) noexcept;

/// Of a key axis and a mouse axis, the one pushed further.
[[nodiscard]] float stronger(float key, float mouse) noexcept;

/// A trigger from its bound key and its hard mouse button (`hard_bit`,
/// `hard_vk`): binding the trigger to a mouse button frees the hard one; in
/// the pilot's seat a key or button a flight binding claims is not it.
[[nodiscard]] float trigger_for_seat(std::span<const KeyState> keys, u32 mb, u8 vk, u32 hard_bit, u8 hard_vk,
                                     bool flying, const FlightBinds& flight) noexcept;

/// I / J / K / L as the right stick, inside the unit circle; while flying,
/// without those a flight binding claims.
[[nodiscard]] std::pair<float, float> ijkl_right_stick(std::span<const KeyState> keys, bool flying,
                                                       const FlightBinds& flight) noexcept;

/// What the engine asks of the system, for tests: with a mock installed no
/// call reaches the system (no cursor is hidden, clipped or moved, no raw
/// input registered).
enum class OsOp : u8 { RegisterRaw, ClipCenter, HideCursor, ShowCursor, Unclip, PostCursorSync };
struct OsCall {
  OsOp op;
  uptr hwnd = 0;

  friend constexpr bool operator==(const OsCall&, const OsCall&) = default;
};
/// Installs (or removes) the mock: registering raw input answers
/// `register_result`, a raw input message carries `raw_delta`.
void mock_os(bool on, bool register_result = true, std::optional<std::pair<i32, i32>> raw_delta = std::nullopt);
/// The calls made since the last take.
[[nodiscard]] std::vector<OsCall> take_mock_ops();

/// Puts `controls` in the store in place of what `controls.ini` and the
/// environment give (tests; before or after the first read), and the state
/// of the capture back to its start.
void reset_for_test(const controls::Controls& controls);

/// F5's switch: on-foot bindings in a vehicle's seat too.
[[nodiscard]] bool force_on_foot() noexcept;

/// The capture across the F10 settings menu: 0 idle, 1 F10 let the capture
/// go before the poll saw the menu open, 2 the menu was seen open.
[[nodiscard]] u8 menu_capture() noexcept;

/// The store's controls (controls::active).
[[nodiscard]] const controls::Controls* active_controls();

}  // namespace detail

}  // namespace larp::hle::gameinput::mouse

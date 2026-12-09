// `gameinput.dll`: input devices from the host (port of larp-hle
// modules/gameinput.rs). The title gets two: one gamepad and the keyboard,
// both connected from the start to the end.
//
// The host's pads (host slots 0-3) come from SDL3 when its DLL is there and
// starts (gameinput/sdl.h: XInput's pads and the DualShock 4 and DualSense
// too), else from XInput (`host` below). Every poll they are joined into the
// one gamepad (merged()), with the keyboard's and mouse's stand-in presses
// on top (FALLBACK_BUTTONS, or `mnk` with a bindings file). The title is one
// player's: which host slot a pad sits in, what else the host lists as a pad
// ahead of it, and a pad that sleeps, goes and comes back in another slot
// are then nothing the title has to follow: its device never changes.
//
// A poll thread turns host state into readings (a new one per change).
// `LARP_INPUT_SCRIPT` plays a script of presses on host slot 0
// (gameinput/script.h).
//
// Note for code inside this namespace: the nested namespace `host` (the
// Rust's inner `mod host`) hides `larp::hle::host` (host.h) for unqualified
// names; write `::larp::hle::host::function` (LARP_HLE_HOST already does).
// The Rust's re-export `gameinput::aim_settings` is `mnk::aim_settings`
// (gameinput/mnk.h includes this header, so it cannot be re-exported here).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/xgameruntime.h"
#include "larp/hle/registry.h"

namespace larp::hle::gameinput {

using xgameruntime::Hresult;
using Duration = std::chrono::nanoseconds;
using Instant = std::chrono::steady_clock::time_point;

/// The documented errors.
inline constexpr Hresult DEVICE_DISCONNECTED = static_cast<Hresult>(0x838A0001u);
inline constexpr Hresult DEVICE_NOT_FOUND = static_cast<Hresult>(0x838A0002u);
inline constexpr Hresult READING_NOT_FOUND = static_cast<Hresult>(0x838A0003u);
inline constexpr Hresult REFERENCE_TOO_OLD = static_cast<Hresult>(0x838A0004u);

/// Gamepad buttons; the title maps each bit to one of its pad buttons.
inline constexpr u32 MENU = 0x1;
inline constexpr u32 VIEW = 0x2;
inline constexpr u32 A = 0x4;
inline constexpr u32 B = 0x8;
inline constexpr u32 X = 0x10;
inline constexpr u32 Y = 0x20;
inline constexpr u32 UP = 0x40;
inline constexpr u32 DOWN = 0x80;
inline constexpr u32 LEFT = 0x100;
inline constexpr u32 RIGHT = 0x200;
inline constexpr u32 LEFT_SHOULDER = 0x400;
inline constexpr u32 RIGHT_SHOULDER = 0x800;
inline constexpr u32 LEFT_STICK = 0x1000;
inline constexpr u32 RIGHT_STICK = 0x2000;

/// Host pad slots: what the host's source lists, joined into PAD.
inline constexpr usize PADS = 4;
/// The title's devices: the gamepad, the keyboard.
inline constexpr usize PAD = 0;
inline constexpr usize KEYBOARD = 1;
inline constexpr usize DEVICES = 2;

/// A virtual key and the pad button it presses.
struct KeyButton {
  u8 key;
  u32 button;
};

/// The keyboard's stand-in gamepad (virtual key, button); README lists it.
/// Sticks: W/A/S/D left, I/J/K/L right; triggers Z and C.
inline constexpr std::array<KeyButton, 14> FALLBACK_BUTTONS = {{
    {0x1B, MENU},  // Esc
    {0x09, VIEW},  // Tab
    {0x0D, A},     // Enter
    {0x08, B},     // Backspace
    {0x58, X},     // 'X'
    {0x59, Y},     // 'Y'
    {0x26, UP},    // arrows
    {0x28, DOWN},
    {0x25, LEFT},
    {0x27, RIGHT},
    {0x51, LEFT_SHOULDER},   // 'Q'
    {0x45, RIGHT_SHOULDER},  // 'E'
    {0x46, LEFT_STICK},      // 'F'
    {0x48, RIGHT_STICK},     // 'H'
}};

/// A gamepad reading: triggers 0 to 1, sticks -1 to 1 (up positive). The
/// title reads this layout.
struct PadState {
  u32 buttons = 0;
  float left_trigger = 0.0f;
  float right_trigger = 0.0f;
  float left_x = 0.0f;
  float left_y = 0.0f;
  float right_x = 0.0f;
  float right_y = 0.0f;

  /// Whether anything on the pad is pressed or held off its rest.
  [[nodiscard]] constexpr bool pressed() const noexcept {
    const float axes[6] = {left_trigger, right_trigger, left_x, left_y, right_x, right_y};
    if (buttons != 0) return true;
    for (const float v : axes) {
      if ((v < 0.0f ? -v : v) > 0.25f) return true;
    }
    return false;
  }

  friend constexpr bool operator==(const PadState&, const PadState&) = default;
};
static_assert(sizeof(PadState) == 28);

/// One key held down: scan code (0xE0xx when extended), character, key. The
/// title reads this layout.
struct KeyState {
  u32 scan_code = 0;
  u32 code_point = 0;
  u8 virtual_key = 0;
  bool dead_key = false;

  friend constexpr bool operator==(const KeyState&, const KeyState&) = default;
};
static_assert(sizeof(KeyState) == 12);

/// What sets a pad's motor speeds on the host (slot; low frequency, left;
/// high frequency, right; the left trigger, the right trigger). Apart from
/// the source: the host's call can block, and must not hold up the readings.
using Rumbler = std::function<void(usize slot, u16 low, u16 high, u16 left_trigger, u16 right_trigger)>;

using TriggerEffect = std::array<u8, 11>;

struct TriggerEffects {
  TriggerEffect left{};
  TriggerEffect right{};
  std::optional<std::array<u8, 3>> lightbar;

  friend constexpr bool operator==(const TriggerEffects&, const TriggerEffects&) = default;
};

[[nodiscard]] TriggerEffects adaptive_triggers() noexcept;
void set_adaptive_triggers(const TriggerEffects& effects) noexcept;

/// The host's input.
class Source {
 public:
  virtual ~Source() = default;
  /// The pad in host slot `slot`, nullopt when the slot is empty.
  virtual std::optional<PadState> pad(usize slot) = 0;
  /// Keys held down; none while the title's window lacks focus.
  virtual std::vector<KeyState> keys() = 0;
  virtual Rumbler rumbler() const = 0;
};

/// A pad of the host's (not the script, not the keyboard) has pressed
/// something since the start.
extern std::atomic<bool> HOST_PAD_USED;
/// Per host slot: the times the host's state for it changed (its packet
/// number), since the last report.
extern std::array<std::atomic<u64>, PADS> HOST_PACKETS;
/// Per host slot: by how much its packet number rose, since the last report
/// (above HOST_PACKETS: the host's state changed more than once between two
/// polls).
extern std::array<std::atomic<u64>, PADS> HOST_PACKET_STEPS;

/// What a read of a host slot with a pad feeds besides its state, for either
/// host source: the counts of its packet number, a debug line per press and
/// release, and HOST_PAD_USED.
struct Packets {
  /// The packet number last seen per slot.
  std::array<std::optional<u32>, PADS> packet{};
  /// Per slot, what was down when last read: XInput's button bits, and above
  /// them (bits 16, 17) the two triggers past half way.
  std::array<u32, PADS> down{};

  /// A read of `slot`: its packet number (a count of the host state's
  /// changes), what is down (in `down`'s layout), its state.
  void read(usize slot, u32 packet_now, u32 down_now, const PadState& pad);
  /// `slot` was found empty: the next pad there starts a count of its own.
  void gone(usize slot) noexcept;
};

/// Microseconds, the clock of every timestamp we hand out.
[[nodiscard]] u64 now() noexcept;

/// The F10 settings menu has the input.
[[nodiscard]] bool f10_open() noexcept;

/// The keyboard's stand-in pad from the keys held.
[[nodiscard]] PadState fallback(std::span<const KeyState> keys) noexcept;

/// The host's pads as one: every button held on any of them, each trigger
/// its furthest press, each stick the one pushed furthest. It is how the
/// title itself joins the devices of one player.
[[nodiscard]] PadState merged(const std::array<std::optional<PadState>, PADS>& pads) noexcept;

/// A pad with the keyboard's stand-in state on top: its buttons added, and a
/// trigger or stick the keys drive taking the keys' value while held.
[[nodiscard]] PadState with_keys(PadState pad, const PadState& keys) noexcept;

/// The settings menu's actions (pending.h's settings bits) held on the pad
/// and the keyboard: F10, the arrows, Enter, Escape, Tab, Page Up/Down; the
/// d-pad, A, B, the shoulders; the left stick past half way as a d-pad.
[[nodiscard]] u32 menu_actions(const PadState& pad, std::span<const KeyState> keys) noexcept;

/// The settings menu's share of a poll: while the menu takes the input the
/// title gets a pad at rest and no keys.
[[nodiscard]] std::pair<PadState, std::vector<KeyState>> menu_input(PadState pad, std::vector<KeyState> keys);

/// The value of environment variable `name` as a path; nullopt when unset or
/// empty.
[[nodiscard]] std::optional<Path> env_path(const wchar_t* name);
/// A path for the log (UTF-8).
[[nodiscard]] std::string path_text(const Path& path);

/// The input object; one per hub. Title code sees its vtable only.
struct Object;

/// The DLL's only export (ordinal 1): the input object, static and shared.
Hresult GameInputCreate(const Object** out);

[[nodiscard]] HleModule module();

/// Host input: XInput pads, the keyboard while our process has focus.
namespace host {

/// `XINPUT_GAMEPAD`, declared by hand (XInput is resolved at run time).
struct XInputGamepad {
  u16 buttons;
  u8 left_trigger;
  u8 right_trigger;
  i16 thumb_lx;
  i16 thumb_ly;
  i16 thumb_rx;
  i16 thumb_ry;
};
static_assert(sizeof(XInputGamepad) == 12);

/// Raw values, no dead zone: titles apply their own.
[[nodiscard]] PadState convert(const XInputGamepad& pad) noexcept;
/// Our button bits as XInput's.
[[nodiscard]] u16 xinput_buttons(u32 buttons) noexcept;
/// Keys held down while our process has focus, none without it.
[[nodiscard]] std::vector<KeyState> keys();

class Host final : public Source {
 public:
  std::optional<PadState> pad(usize slot) override;
  std::vector<KeyState> keys() override;
  Rumbler rumbler() const override;

 private:
  Packets packets_;
};

}  // namespace host

}  // namespace larp::hle::gameinput

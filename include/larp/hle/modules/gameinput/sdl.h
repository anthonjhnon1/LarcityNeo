// Host pads through SDL3's gamepad API: XInput's pads, and those XInput does
// not see, the DualShock 4 and the DualSense over USB and Bluetooth (port of
// larp-hle modules/gameinput/sdl.rs).
//
// `SDL3.dll` is loaded at run time from the folder `LARP_SDL_PATH` names,
// else from beside the executable; without it, or when SDL's gamepads do not
// start, the pads come from XInput (gameinput::host). The keyboard is read
// as with XInput (host::keys).
//
// One thread owns SDL. It starts it, then every millisecond updates the
// pads, opens those that came and closes those that went, writes each slot's
// state into a snapshot, and applies the motor speeds the title asked for.
// The source reads the snapshot and never calls SDL. Pads take the lowest
// free slot in the order SDL lists them; a slot is free again when its pad
// goes.
//
// SDL has no packet number: the thread counts the changes of each pad's
// state it sees, and that count stands in for XInput's (gameinput::Packets).
#pragma once

#include <array>
#include <expected>
#include <memory>
#include <string>

#include "larp/core/base.h"
#include "larp/hle/modules/gameinput.h"

namespace larp::hle::gameinput::sdl {

/// `SDL_GamepadButton` by position (south: Xbox A, PlayStation cross), and
/// our bit for it.
struct SdlButton {
  int button;
  u32 bit;
};

/// Not given to the title: guide, touchpad, paddles, misc.
inline constexpr std::array<SdlButton, 14> BUTTONS = {{
    {0, A},  // south
    {1, B},  // east
    {2, X},  // west
    {3, Y},  // north
    {4, VIEW},
    {6, MENU},  // start
    {7, LEFT_STICK},
    {8, RIGHT_STICK},
    {9, LEFT_SHOULDER},
    {10, RIGHT_SHOULDER},
    {11, UP},
    {12, DOWN},
    {13, LEFT},
    {14, RIGHT},
}};

/// `SDL_GamepadAxis`: left x and y, right x and y, left and right trigger.
inline constexpr usize AXES = 6;

/// A trigger at least this far down (of 32767) counts as down in the edge
/// lines: half way, as XInput's 128 of 255.
inline constexpr i16 TRIGGER_DOWN = 16384;

/// A pad's state as SDL gives it: our button bits, the axes.
struct Raw {
  u32 buttons = 0;
  std::array<i16, AXES> axes{};

  /// Raw values, no dead zone, as XInput's (host::convert): sticks -1 to 1
  /// with up positive (SDL's y is positive down), triggers 0 to 1.
  [[nodiscard]] PadState state() const noexcept;
  /// What is down, in Packets' layout: XInput's button bits, the triggers
  /// past half way above them.
  [[nodiscard]] u32 down() const noexcept;

  friend constexpr bool operator==(const Raw&, const Raw&) = default;
};

/// Starts SDL on a thread of its own and, once its gamepads run and the pads
/// there are open, the source over them; why not, when it does not start.
[[nodiscard]] std::expected<std::unique_ptr<Source>, std::string> start();

/// Resets the DualSense effects before the host starts ending the title.
void release_for_shutdown();

}  // namespace larp::hle::gameinput::sdl

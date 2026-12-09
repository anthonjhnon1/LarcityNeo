// Capacitive touchpad decoding and gesture handling for PlayStation pads
// (port of larp-hle modules/gameinput/touchpad.rs at 06c7b857):
// DualSense / DualSense Edge over USB `0x01` and Bluetooth `0x31`, and
// DualShock 4 over USB `0x01` and Bluetooth `0x11`.
//
// Report layouts follow Linux's `drivers/hid/hid-playstation.c`:
// - DualSense USB `0x01`: 2 touch points at bytes `33..41` (`1920 x 1080`).
// - DualSense Bluetooth `0x31`: 2 touch points at bytes `34..42` (`1920 x 1080`).
// - DualShock 4 USB `0x01`: count at byte `33` (up to 3), 9-byte packets from `34` (`1920 x 943`).
// - DualShock 4 Bluetooth `0x11`: count at byte `35` (up to 4), 9-byte packets from `36` (`1920 x 943`).
//
// Configured by `LARP_DS_TOUCHPAD`:
// - `0` / `off`: disable capacitive touchpad features (physical click stays `VIEW`).
// - `map`: world-map 1-finger pan and 2-finger pinch-zoom only.
// - `on` / `1` / `auto` (default): world-map pan/pinch-zoom plus gameplay 4-direction D-pad swipes.
// - `split`: everything in `on`, plus clicking the right half of the touchpad sends `MENU` while
//   clicking the left half (or clicking without touch) sends `VIEW`.
#pragma once

#include <array>
#include <chrono>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "larp/core/base.h"
#include "larp/hle/modules/gameinput.h"

namespace larp::hle::gameinput::touchpad {

/// Sony pad family for HID touchpad report decoding.
enum class Sony : u8 {
  DualShock4,
  DualSense,
};

/// Touchpad surface dimensions in raw HID counts (`hid-playstation.c`).
inline constexpr u16 DS_WIDTH = 1920;
inline constexpr u16 DS_HEIGHT = 1080;
inline constexpr u16 DS4_WIDTH = 1920;
inline constexpr u16 DS4_HEIGHT = 943;

/// Virtual D-pad pulse length emitted for a gameplay swipe: long enough to
/// register at 30 fps (33 ms) across 8 ms polls, short enough to stay a tap.
inline constexpr Duration PULSE_DURATION = std::chrono::milliseconds(80);

/// Capacitive touchpad behavior (`LARP_DS_TOUCHPAD`).
enum class TouchpadMode : u8 {
  Off,
  MapOnly,
  Full,
  Split,
};

[[nodiscard]] constexpr bool map_enabled(TouchpadMode m) noexcept {
  return m != TouchpadMode::Off;
}

[[nodiscard]] constexpr bool swipes_enabled(TouchpadMode m) noexcept {
  return m == TouchpadMode::Full || m == TouchpadMode::Split;
}

[[nodiscard]] constexpr bool split_click(TouchpadMode m) noexcept {
  return m == TouchpadMode::Split;
}

[[nodiscard]] TouchpadMode parse_mode(std::optional<std::string_view> raw) noexcept;
[[nodiscard]] TouchpadMode mode() noexcept;

/// One active capacitive finger contact decoded from a 4-byte Sony touch point.
struct TouchPoint {
  u8 id = 0;
  u16 x = 0;
  u16 y = 0;

  [[nodiscard]] constexpr bool operator==(const TouchPoint&) const noexcept = default;
};

/// One touchpad sample containing up to two simultaneous finger contacts.
struct TouchFrame {
  u16 width = 0;
  u16 height = 0;
  std::array<std::optional<TouchPoint>, 2> points = {};

  [[nodiscard]] constexpr std::optional<TouchPoint> first_active() const noexcept {
    return points[0].has_value() ? points[0] : points[1];
  }

  [[nodiscard]] constexpr std::pair<std::optional<TouchPoint>, std::optional<TouchPoint>>
  active_pair() const noexcept {
    if (points[0].has_value() && points[1].has_value()) {
      return {points[0], points[1]};
    }
    if (points[0].has_value()) {
      return {points[0], std::nullopt};
    }
    if (points[1].has_value()) {
      return {points[1], std::nullopt};
    }
    return {std::nullopt, std::nullopt};
  }

  [[nodiscard]] constexpr bool operator==(const TouchFrame&) const noexcept = default;
};

/// Stack-allocated batch of touch frames from a single HID input report
/// (1 frame on DualSense, up to 3 on DualShock 4 USB, up to 4 on DualShock 4 BT).
struct TouchPackets {
  std::array<TouchFrame, 4> frames = {};
  usize len = 0;

  [[nodiscard]] std::span<const TouchFrame> as_slice() const noexcept {
    return std::span<const TouchFrame>(frames.data(), len);
  }

  void push(const TouchFrame& frame) noexcept {
    if (len < frames.size()) {
      frames[len] = frame;
      ++len;
    }
  }

  [[nodiscard]] bool operator==(const TouchPackets& o) const noexcept {
    if (len != o.len) return false;
    for (usize i = 0; i < len; ++i) {
      if (!(frames[i] == o.frames[i])) return false;
    }
    return true;
  }
};

/// Decodes capacitive touchpad frames from a Sony HID input report.
/// Returns an empty batch for short Bluetooth reports or truncated buffers.
[[nodiscard]] TouchPackets parse_report(Sony pad, std::span<const u8> report,
                                        bool bluetooth) noexcept;

/// Actions produced by one HID report's touchpad update.
struct TouchOutput {
  /// World-map pan delta in normalized screen coordinates (`[dnx, dny]`).
  std::array<float, 2> map_pan = {0.0f, 0.0f};
  /// World-map zoom delta in `WM_MOUSEWHEEL` units (120 = 1 notch).
  i32 map_zoom = 0;
  /// Virtual D-pad button bit triggered by a gameplay swipe, if any.
  u32 pulse_buttons = 0;
  /// True when the current context invalidated any active swipe pulse.
  bool clear_pulse = false;
  /// True when `TouchpadMode::Split` maps the current physical touchpad click to `MENU`.
  bool click_as_menu = false;

  [[nodiscard]] constexpr bool operator==(const TouchOutput&) const noexcept = default;
};

/// Per-controller capacitive touchpad gesture and map-navigation state machine.
class TouchpadTracker {
 public:
  TouchpadTracker() noexcept = default;

  void reset() noexcept { *this = TouchpadTracker{}; }

  [[nodiscard]] TouchOutput update(TouchpadMode mode, const TouchPackets& packets,
                                   bool touchpad_clicked, bool map_open, bool settings_open,
                                   Instant now) noexcept;

 private:
  struct PanState {
    u8 id = 0;
    u16 start_x = 0;
    u16 start_y = 0;
    u16 last_x = 0;
    u16 last_y = 0;
    bool engaged = false;
  };

  struct PinchState {
    std::pair<u8, u8> ids = {u8{0}, u8{0}};
    float start_dist = 0.0f;
    float last_dist = 0.0f;
    float wheel_accum = 0.0f;
    bool engaged = false;

    [[nodiscard]] constexpr bool matches(u8 a, u8 b) const noexcept {
      return (ids.first == a && ids.second == b) || (ids.first == b && ids.second == a);
    }
  };

  struct SwipeState {
    u8 id = 0;
    u16 start_x = 0;
    u16 start_y = 0;
    Instant started_at = {};
    bool consumed = false;
  };

  void handle_map_pan(const TouchFrame& frame, TouchPoint pt, TouchOutput& out) noexcept;
  void handle_map_pinch(const TouchFrame& frame, TouchPoint p0, TouchPoint p1,
                        TouchOutput& out) noexcept;
  void handle_gameplay_swipe(const TouchFrame& frame, TouchPoint pt, Instant now,
                             TouchOutput& out) noexcept;

  bool last_map_open_ = false;
  bool last_clicked_ = false;
  bool locked_click_right_ = false;
  bool suppress_until_lift_ = false;
  bool was_multitouch_ = false;
  std::optional<TouchFrame> last_frame_ = std::nullopt;
  std::optional<PanState> pan_ = std::nullopt;
  std::optional<PinchState> pinch_ = std::nullopt;
  std::optional<SwipeState> swipe_ = std::nullopt;
  std::optional<Instant> cooldown_until_ = std::nullopt;
};

}  // namespace larp::hle::gameinput::touchpad

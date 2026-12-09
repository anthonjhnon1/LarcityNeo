// Capacitive touchpad decoding and gesture handling for PlayStation pads
// (port of larp-hle modules/gameinput/touchpad.rs at 06c7b857).
#include "larp/hle/modules/gameinput/touchpad.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace larp::hle::gameinput::touchpad {
namespace {

/// Minimum normalized travel before 1-finger map pan starts (~0.6 mm on DualSense).
constexpr float PAN_DEADZONE = 0.012f;
/// Scales touchpad normalized travel onto map viewport drag delta.
constexpr float MAP_PAN_SCALE = 1.0f;

/// Minimum normalized spread/pinch change before 2-finger map zoom starts (~1.3 mm).
constexpr float PINCH_DEADZONE = 0.025f;
/// `WM_MOUSEWHEEL` units (120 = 1 notch) per full touchpad width of pinch change.
constexpr float PINCH_WHEEL_SCALE = 1100.0f;
/// Minimum accumulated wheel delta before dispatching a zoom step.
constexpr i32 PINCH_WHEEL_MIN_STEP = 15;

/// Gameplay swipe thresholds tuned to reject accidental thumb brushes near sticks.
constexpr float SWIPE_MIN_X = 0.28f;
constexpr float SWIPE_MIN_Y = 0.32f;
constexpr float SWIPE_AXIS_RATIO = 1.6f;
constexpr Duration SWIPE_MAX_DURATION = std::chrono::milliseconds(450);
constexpr Duration SWIPE_COOLDOWN = std::chrono::milliseconds(150);

[[nodiscard]] std::string_view trim_ascii(std::string_view s) noexcept {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

[[nodiscard]] bool eq_ignore_ascii_case(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    auto ca = static_cast<unsigned char>(a[i]);
    auto cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

[[nodiscard]] std::optional<std::string> read_env(const char* name) {
#ifdef _WIN32
  char* buf = nullptr;
  usize len = 0;
  if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
    return std::nullopt;
  }
  std::string out(buf);
  std::free(buf);
  return out;
#else
  const char* val = std::getenv(name);
  if (val == nullptr) return std::nullopt;
  return std::string(val);
#endif
}

[[nodiscard]] u16 sat_sub_1(u16 v) noexcept { return v > 0 ? static_cast<u16>(v - 1) : 0; }

[[nodiscard]] i32 saturating_add_i32(i32 a, i32 b) noexcept {
  const i64 sum = static_cast<i64>(a) + static_cast<i64>(b);
  return static_cast<i32>(std::clamp<i64>(sum, std::numeric_limits<i32>::min(),
                                          std::numeric_limits<i32>::max()));
}

[[nodiscard]] std::optional<TouchPoint> decode_point(std::span<const u8> raw, u16 width,
                                                     u16 height) noexcept {
  if (raw.size() < 4 || (raw[0] & 0x80u) != 0) {
    return std::nullopt;
  }
  const u8 id = static_cast<u8>(raw[0] & 0x7Fu);
  const u16 raw_x =
      static_cast<u16>(static_cast<u16>(raw[1]) | (static_cast<u16>(raw[2] & 0x0Fu) << 8));
  const u16 raw_y =
      static_cast<u16>(static_cast<u16>(raw[2] >> 4) | (static_cast<u16>(raw[3]) << 4));
  const u16 x = std::min(raw_x, sat_sub_1(width));
  const u16 y = std::min(raw_y, sat_sub_1(height));
  return TouchPoint{id, x, y};
}

[[nodiscard]] TouchFrame decode_pair(std::span<const u8> raw, u16 width, u16 height) noexcept {
  return TouchFrame{
      .width = width,
      .height = height,
      .points = {decode_point(raw.subspan(0, 4), width, height),
                 decode_point(raw.subspan(4, 4), width, height)},
  };
}

}  // namespace

TouchpadMode parse_mode(std::optional<std::string_view> raw) noexcept {
  if (!raw.has_value()) {
    return TouchpadMode::Full;
  }
  const std::string_view val = trim_ascii(*raw);
  if (val == "0" || eq_ignore_ascii_case(val, "off") || eq_ignore_ascii_case(val, "false") ||
      eq_ignore_ascii_case(val, "no")) {
    return TouchpadMode::Off;
  }
  if (eq_ignore_ascii_case(val, "map")) {
    return TouchpadMode::MapOnly;
  }
  if (eq_ignore_ascii_case(val, "split")) {
    return TouchpadMode::Split;
  }
  return TouchpadMode::Full;
}

TouchpadMode mode() noexcept {
  static const TouchpadMode kMode = []() {
    auto val = read_env("LARP_DS_TOUCHPAD");
    if (!val.has_value()) {
      return parse_mode(std::nullopt);
    }
    return parse_mode(std::string_view(*val));
  }();
  return kMode;
}

TouchPackets parse_report(Sony pad, std::span<const u8> report, bool bluetooth) noexcept {
  TouchPackets out{};
  if (report.empty()) {
    return out;
  }
  const u8 report_id = report[0];
  if (pad == Sony::DualSense && report_id == 0x01 && !bluetooth) {
    if (report.size() >= 41) {
      out.push(decode_pair(report.subspan(33, 8), DS_WIDTH, DS_HEIGHT));
    }
  } else if (pad == Sony::DualSense && report_id == 0x31 && bluetooth) {
    if (report.size() >= 42) {
      out.push(decode_pair(report.subspan(34, 8), DS_WIDTH, DS_HEIGHT));
    }
  } else if (pad == Sony::DualShock4 && report_id == 0x01) {
    if (report.size() >= 43) {
      const usize count = std::min<usize>(report[33], 3);
      if (count == 0) {
        // Full DS4 report with zero touch packets: emit an explicit empty
        // frame so `last_frame_` and active gesture state reset cleanly.
        out.push(TouchFrame{
            .width = DS4_WIDTH,
            .height = DS4_HEIGHT,
            .points = {std::nullopt, std::nullopt},
        });
      } else {
        for (usize i = 0; i < count; ++i) {
          const usize off = 34 + i * 9;
          if (off + 9 <= report.size()) {
            // Byte `off` is the DS4 touch packet timestamp; points follow at +1..+9.
            out.push(decode_pair(report.subspan(off + 1, 8), DS4_WIDTH, DS4_HEIGHT));
          }
        }
      }
    }
  } else if (pad == Sony::DualShock4 && report_id == 0x11) {
    if (report.size() >= 45) {
      const usize count = std::min<usize>(report[35], 4);
      if (count == 0) {
        out.push(TouchFrame{
            .width = DS4_WIDTH,
            .height = DS4_HEIGHT,
            .points = {std::nullopt, std::nullopt},
        });
      } else {
        for (usize i = 0; i < count; ++i) {
          const usize off = 36 + i * 9;
          if (off + 9 <= report.size()) {
            out.push(decode_pair(report.subspan(off + 1, 8), DS4_WIDTH, DS4_HEIGHT));
          }
        }
      }
    }
  }
  return out;
}

TouchOutput TouchpadTracker::update(TouchpadMode mode, const TouchPackets& packets,
                                    bool touchpad_clicked, bool map_open, bool settings_open,
                                    Instant now) noexcept {
  TouchOutput out{};
  if (mode == TouchpadMode::Off) {
    return out;
  }
  if (settings_open) {
    pan_ = std::nullopt;
    pinch_ = std::nullopt;
    swipe_ = std::nullopt;
    locked_click_right_ = false;
    last_clicked_ = touchpad_clicked;
    last_map_open_ = map_open;
    suppress_until_lift_ = true;
    out.clear_pulse = true;
    return out;
  }

  if (map_open != last_map_open_) {
    last_map_open_ = map_open;
    pan_ = std::nullopt;
    pinch_ = std::nullopt;
    swipe_ = std::nullopt;
    suppress_until_lift_ = true;
    out.clear_pulse = true;
  }

  const auto slice = packets.as_slice();
  if (!slice.empty()) {
    last_frame_ = slice.back();
  }

  // Latch left/right half on physical click press so lifting a finger
  // slightly before releasing the switch never flips VIEW <-> MENU.
  if (split_click(mode)) {
    if (touchpad_clicked && !last_clicked_) {
      locked_click_right_ = false;
      if (last_frame_.has_value()) {
        if (const auto pt = last_frame_->first_active(); pt.has_value()) {
          locked_click_right_ = pt->x >= static_cast<u16>(last_frame_->width / 2);
        }
      }
    } else if (!touchpad_clicked) {
      locked_click_right_ = false;
    }
    out.click_as_menu = touchpad_clicked && locked_click_right_;
  } else {
    locked_click_right_ = false;
  }
  last_clicked_ = touchpad_clicked;

  if (touchpad_clicked) {
    pan_ = std::nullopt;
    pinch_ = std::nullopt;
    swipe_ = std::nullopt;
    suppress_until_lift_ = true;
    return out;
  }

  for (const TouchFrame& frame : slice) {
    const auto [first, second] = frame.active_pair();
    if (!first.has_value()) {
      // All fingers lifted: re-arm gestures for the next touch.
      pan_ = std::nullopt;
      pinch_ = std::nullopt;
      swipe_ = std::nullopt;
      suppress_until_lift_ = false;
      was_multitouch_ = false;
      continue;
    }

    if (suppress_until_lift_) {
      continue;
    }

    const TouchPoint p0 = *first;
    if (map_open && map_enabled(mode)) {
      swipe_ = std::nullopt;
      if (second.has_value()) {
        pan_ = std::nullopt;
        handle_map_pinch(frame, p0, *second, out);
      } else {
        pinch_ = std::nullopt;
        handle_map_pan(frame, p0, out);
      }
    } else if (!map_open && swipes_enabled(mode)) {
      pan_ = std::nullopt;
      pinch_ = std::nullopt;
      if (second.has_value()) {
        was_multitouch_ = true;
        swipe_ = std::nullopt;
      } else if (!was_multitouch_) {
        handle_gameplay_swipe(frame, p0, now, out);
      }
    }
  }

  return out;
}

void TouchpadTracker::handle_map_pan(const TouchFrame& frame, TouchPoint pt,
                                     TouchOutput& out) noexcept {
  const float w = static_cast<float>(std::max<u16>(sat_sub_1(frame.width), 1));
  const float h = static_cast<float>(std::max<u16>(sat_sub_1(frame.height), 1));
  if (pan_.has_value() && pan_->id == pt.id) {
    PanState& pan = *pan_;
    if (!pan.engaged) {
      const float dx = (static_cast<float>(pt.x) - static_cast<float>(pan.start_x)) / w;
      const float dy = (static_cast<float>(pt.y) - static_cast<float>(pan.start_y)) / h;
      if (std::hypot(dx, dy) >= PAN_DEADZONE) {
        pan.engaged = true;
        pan.last_x = pt.x;
        pan.last_y = pt.y;
        out.map_pan[0] += dx * MAP_PAN_SCALE;
        out.map_pan[1] += dy * MAP_PAN_SCALE;
      }
    } else {
      const float dx = (static_cast<float>(pt.x) - static_cast<float>(pan.last_x)) / w;
      const float dy = (static_cast<float>(pt.y) - static_cast<float>(pan.last_y)) / h;
      pan.last_x = pt.x;
      pan.last_y = pt.y;
      out.map_pan[0] += dx * MAP_PAN_SCALE;
      out.map_pan[1] += dy * MAP_PAN_SCALE;
    }
  } else {
    pan_ = PanState{
        .id = pt.id,
        .start_x = pt.x,
        .start_y = pt.y,
        .last_x = pt.x,
        .last_y = pt.y,
        .engaged = false,
    };
  }
}

void TouchpadTracker::handle_map_pinch(const TouchFrame& frame, TouchPoint p0, TouchPoint p1,
                                       TouchOutput& out) noexcept {
  const float scale = static_cast<float>(std::max<u16>(sat_sub_1(frame.width), 1));
  const float dist = std::hypot((static_cast<float>(p1.x) - static_cast<float>(p0.x)) / scale,
                                (static_cast<float>(p1.y) - static_cast<float>(p0.y)) / scale);
  if (pinch_.has_value() && pinch_->matches(p0.id, p1.id)) {
    PinchState& pinch = *pinch_;
    if (!pinch.engaged) {
      const float delta = dist - pinch.start_dist;
      if (std::fabs(delta) >= PINCH_DEADZONE) {
        pinch.engaged = true;
        pinch.last_dist = dist;
        pinch.wheel_accum += delta * PINCH_WHEEL_SCALE;
      }
    } else {
      const float delta = dist - pinch.last_dist;
      pinch.last_dist = dist;
      pinch.wheel_accum += delta * PINCH_WHEEL_SCALE;
    }
    const i32 emit = static_cast<i32>(std::trunc(pinch.wheel_accum));
    if (std::abs(emit) >= PINCH_WHEEL_MIN_STEP) {
      out.map_zoom = saturating_add_i32(out.map_zoom, emit);
      pinch.wheel_accum -= static_cast<float>(emit);
    }
  } else {
    pinch_ = PinchState{
        .ids = {p0.id, p1.id},
        .start_dist = dist,
        .last_dist = dist,
        .wheel_accum = 0.0f,
        .engaged = false,
    };
  }
}

void TouchpadTracker::handle_gameplay_swipe(const TouchFrame& frame, TouchPoint pt, Instant now,
                                            TouchOutput& out) noexcept {
  const float w = static_cast<float>(std::max<u16>(sat_sub_1(frame.width), 1));
  const float h = static_cast<float>(std::max<u16>(sat_sub_1(frame.height), 1));
  if (swipe_.has_value() && swipe_->id == pt.id) {
    SwipeState& swipe = *swipe_;
    if (swipe.consumed) {
      return;
    }
    const Duration elapsed = now > swipe.started_at ? (now - swipe.started_at) : Duration{0};
    if (elapsed > SWIPE_MAX_DURATION) {
      swipe.consumed = true;
      return;
    }
    if (cooldown_until_.has_value() && now < *cooldown_until_) {
      return;
    }
    const float dx = (static_cast<float>(pt.x) - static_cast<float>(swipe.start_x)) / w;
    const float dy = (static_cast<float>(pt.y) - static_cast<float>(swipe.start_y)) / h;
    const float adx = std::fabs(dx);
    const float ady = std::fabs(dy);
    u32 button = 0;
    if (adx >= SWIPE_MIN_X && adx >= ady * SWIPE_AXIS_RATIO) {
      button = dx > 0.0f ? RIGHT : LEFT;
    } else if (ady >= SWIPE_MIN_Y && ady >= adx * SWIPE_AXIS_RATIO) {
      button = dy < 0.0f ? UP : DOWN;
    }
    if (button != 0) {
      out.pulse_buttons |= button;
      swipe.consumed = true;
      cooldown_until_ = now + SWIPE_COOLDOWN;
    }
  } else {
    swipe_ = SwipeState{
        .id = pt.id,
        .start_x = pt.x,
        .start_y = pt.y,
        .started_at = now,
        .consumed = false,
    };
  }
}

}  // namespace larp::hle::gameinput::touchpad

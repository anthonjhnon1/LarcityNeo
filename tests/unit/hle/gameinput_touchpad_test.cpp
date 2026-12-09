#include "larp/hle/modules/gameinput/touchpad.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <tuple>

#include "check.h"

namespace {

using namespace larp;
using namespace larp::hle::gameinput;
using namespace larp::hle::gameinput::touchpad;
using std::chrono::milliseconds;

std::array<u8, 4> encode_point(bool active, u8 id, u16 x, u16 y) {
  return {
      static_cast<u8>((active ? 0u : 0x80u) | (id & 0x7Fu)),
      static_cast<u8>(x & 0xFFu),
      static_cast<u8>(((x >> 8) & 0x0Fu) | ((y & 0x0Fu) << 4)),
      static_cast<u8>((y >> 4) & 0xFFu),
  };
}

std::array<u8, 64> ds_usb_report(std::optional<std::tuple<u8, u16, u16>> p0,
                                 std::optional<std::tuple<u8, u16, u16>> p1) {
  std::array<u8, 64> r{};
  r[0] = 0x01;
  const auto b0 = p0.has_value()
                      ? encode_point(true, std::get<0>(*p0), std::get<1>(*p0), std::get<2>(*p0))
                      : encode_point(false, 0, 0, 0);
  const auto b1 = p1.has_value()
                      ? encode_point(true, std::get<0>(*p1), std::get<1>(*p1), std::get<2>(*p1))
                      : encode_point(false, 0, 0, 0);
  std::copy(b0.begin(), b0.end(), r.begin() + 33);
  std::copy(b1.begin(), b1.end(), r.begin() + 37);
  return r;
}

std::array<u8, 78> ds_bt_report(std::optional<std::tuple<u8, u16, u16>> p0,
                                std::optional<std::tuple<u8, u16, u16>> p1) {
  std::array<u8, 78> r{};
  r[0] = 0x31;
  const auto b0 = p0.has_value()
                      ? encode_point(true, std::get<0>(*p0), std::get<1>(*p0), std::get<2>(*p0))
                      : encode_point(false, 0, 0, 0);
  const auto b1 = p1.has_value()
                      ? encode_point(true, std::get<0>(*p1), std::get<1>(*p1), std::get<2>(*p1))
                      : encode_point(false, 0, 0, 0);
  std::copy(b0.begin(), b0.end(), r.begin() + 34);
  std::copy(b1.begin(), b1.end(), r.begin() + 38);
  return r;
}

}  // namespace

TEST(gameinput_touchpad_parse_mode_handles_all_values) {
  CHECK(parse_mode(std::nullopt) == TouchpadMode::Full);
  CHECK(parse_mode("") == TouchpadMode::Full);
  CHECK(parse_mode("auto") == TouchpadMode::Full);
  CHECK(parse_mode("1") == TouchpadMode::Full);
  CHECK(parse_mode(" 0 ") == TouchpadMode::Off);
  CHECK(parse_mode("OFF") == TouchpadMode::Off);
  CHECK(parse_mode("map") == TouchpadMode::MapOnly);
  CHECK(parse_mode("Split") == TouchpadMode::Split);
}

TEST(gameinput_touchpad_parses_dualsense_usb_and_bt_reports) {
  const auto usb = ds_usb_report(std::tuple<u8, u16, u16>{7, 1234, 567},
                                 std::tuple<u8, u16, u16>{8, 1919, 1079});
  const auto packets = parse_report(Sony::DualSense, usb, false);
  CHECK(packets.as_slice().size() == usize{1});
  const auto& f = packets.as_slice()[0];
  CHECK(f.width == DS_WIDTH);
  CHECK(f.height == DS_HEIGHT);
  CHECK(f.points[0] == (TouchPoint{7, 1234, 567}));
  CHECK(f.points[1] == (TouchPoint{8, 1919, 1079}));

  const auto bt = ds_bt_report(std::tuple<u8, u16, u16>{3, 500, 200}, std::nullopt);
  const auto packets_bt = parse_report(Sony::DualSense, bt, true);
  CHECK(packets_bt.as_slice().size() == usize{1});
  CHECK(packets_bt.as_slice()[0].points[0] == (TouchPoint{3, 500, 200}));
  CHECK(!packets_bt.as_slice()[0].points[1].has_value());

  // DualSense Bluetooth short 0x01 report carries no touch data.
  const std::array<u8, 10> short_bt{0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01};
  CHECK(parse_report(Sony::DualSense, short_bt, true).as_slice().empty());
}

TEST(gameinput_touchpad_parses_ds4_usb_and_bt_multi_packet_reports) {
  std::array<u8, 64> usb{};
  usb[0] = 0x01;
  usb[33] = 2;
  const auto u0 = encode_point(true, 1, 100, 200);
  const auto u1 = encode_point(false, 0, 0, 0);
  const auto u2 = encode_point(true, 1, 400, 300);
  const auto u3 = encode_point(true, 2, 1600, 942);
  std::copy(u0.begin(), u0.end(), usb.begin() + 35);
  std::copy(u1.begin(), u1.end(), usb.begin() + 39);
  std::copy(u2.begin(), u2.end(), usb.begin() + 44);
  std::copy(u3.begin(), u3.end(), usb.begin() + 48);

  const auto packets = parse_report(Sony::DualShock4, usb, false);
  CHECK(packets.as_slice().size() == usize{2});
  CHECK(packets.as_slice()[0].points[0] == (TouchPoint{1, 100, 200}));
  CHECK(packets.as_slice()[1].points[0] == (TouchPoint{1, 400, 300}));
  CHECK(packets.as_slice()[1].points[1] == (TouchPoint{2, 1600, 942}));

  std::array<u8, 78> bt{};
  bt[0] = 0x11;
  bt[35] = 1;
  const auto b0 = encode_point(true, 5, 1919, 942);
  const auto b1 = encode_point(false, 0, 0, 0);
  std::copy(b0.begin(), b0.end(), bt.begin() + 37);
  std::copy(b1.begin(), b1.end(), bt.begin() + 41);
  const auto packets_bt = parse_report(Sony::DualShock4, bt, true);
  CHECK(packets_bt.as_slice().size() == usize{1});
  CHECK(packets_bt.as_slice()[0].points[0] == (TouchPoint{5, 1919, 942}));

  // Full DS4 reports with count == 0 emit an explicit empty frame.
  usb[33] = 0;
  const auto empty_usb = parse_report(Sony::DualShock4, usb, false);
  CHECK(empty_usb.as_slice().size() == usize{1});
  CHECK(empty_usb.as_slice()[0] == (TouchFrame{DS4_WIDTH, DS4_HEIGHT, {std::nullopt, std::nullopt}}));

  bt[35] = 0;
  const auto empty_bt = parse_report(Sony::DualShock4, bt, true);
  CHECK(empty_bt.as_slice().size() == usize{1});
  CHECK(empty_bt.as_slice()[0] == (TouchFrame{DS4_WIDTH, DS4_HEIGHT, {std::nullopt, std::nullopt}}));

  const std::array<u8, 10> short_bt{0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01};
  CHECK(parse_report(Sony::DualShock4, short_bt, true).as_slice().empty());
}

TEST(gameinput_touchpad_ds4_zero_count_clears_stale_split_click) {
  const auto t0 = std::chrono::steady_clock::now();

  auto ds4_usb = [](std::optional<std::tuple<u8, u16, u16>> touch) {
    std::array<u8, 64> r{};
    r[0] = 0x01;
    if (touch.has_value()) {
      r[33] = 1;
      const auto p0 = encode_point(true, std::get<0>(*touch), std::get<1>(*touch), std::get<2>(*touch));
      const auto p1 = encode_point(false, 0, 0, 0);
      std::copy(p0.begin(), p0.end(), r.begin() + 35);
      std::copy(p1.begin(), p1.end(), r.begin() + 39);
    }
    return r;
  };
  auto ds4_bt = [](std::optional<std::tuple<u8, u16, u16>> touch) {
    std::array<u8, 78> r{};
    r[0] = 0x11;
    if (touch.has_value()) {
      r[35] = 1;
      const auto p0 = encode_point(true, std::get<0>(*touch), std::get<1>(*touch), std::get<2>(*touch));
      const auto p1 = encode_point(false, 0, 0, 0);
      std::copy(p0.begin(), p0.end(), r.begin() + 37);
      std::copy(p1.begin(), p1.end(), r.begin() + 41);
    }
    return r;
  };

  for (bool bluetooth : {false, true}) {
    TouchpadTracker tracker;
    auto parse = [&](std::optional<std::tuple<u8, u16, u16>> touch) {
      if (bluetooth) {
        const auto r = ds4_bt(touch);
        return parse_report(Sony::DualShock4, r, true);
      }
      const auto r = ds4_usb(touch);
      return parse_report(Sony::DualShock4, r, false);
    };

    const auto right_touch = parse(std::tuple<u8, u16, u16>{1, 1500, 450});
    CHECK(!tracker.update(TouchpadMode::Split, right_touch, false, false, false, t0).click_as_menu);

    const auto zero_count = parse(std::nullopt);
    CHECK(!tracker.update(TouchpadMode::Split, zero_count, false, false, false, t0 + milliseconds(20))
               .click_as_menu);

    // Subsequent physical click with no finger down must map to VIEW, not stale MENU.
    CHECK(!tracker.update(TouchpadMode::Split, zero_count, true, false, false, t0 + milliseconds(40))
               .click_as_menu);

    // Releasing and clicking with an active right-half finger still maps to MENU.
    (void)tracker.update(TouchpadMode::Split, zero_count, false, false, false, t0 + milliseconds(60));
    const auto right_touch2 = parse(std::tuple<u8, u16, u16>{2, 1500, 450});
    CHECK(tracker.update(TouchpadMode::Split, right_touch2, true, false, false, t0 + milliseconds(80))
              .click_as_menu);
  }
}

TEST(gameinput_touchpad_gameplay_swipes_and_rejections) {
  TouchpadTracker tracker;
  const auto t0 = std::chrono::steady_clock::now();

  auto step = [&](std::optional<std::tuple<u8, u16, u16>> p0, Instant now) {
    const auto r = ds_usb_report(p0, std::nullopt);
    const auto packets = parse_report(Sony::DualSense, r, false);
    return tracker.update(TouchpadMode::Full, packets, false, false, false, now);
  };

  // Small accidental brush (10% width) does not trigger.
  CHECK(step(std::tuple<u8, u16, u16>{1, 200, 500}, t0).pulse_buttons == u32{0});
  CHECK(step(std::tuple<u8, u16, u16>{1, 390, 510}, t0 + milliseconds(50)).pulse_buttons == u32{0});
  CHECK(step(std::nullopt, t0 + milliseconds(60)).pulse_buttons == u32{0});

  // Crisp swipe right triggers RIGHT once, then stays consumed until finger lifts.
  const auto t1 = t0 + milliseconds(100);
  CHECK(step(std::tuple<u8, u16, u16>{2, 300, 500}, t1).pulse_buttons == u32{0});
  CHECK(step(std::tuple<u8, u16, u16>{2, 950, 520}, t1 + milliseconds(60)).pulse_buttons == RIGHT);
  CHECK(step(std::tuple<u8, u16, u16>{2, 1600, 520}, t1 + milliseconds(100)).pulse_buttons == u32{0});
  CHECK(step(std::nullopt, t1 + milliseconds(120)).pulse_buttons == u32{0});

  // Crisp swipe up after cooldown (Y decreases toward top edge -> UP).
  const auto t2 = t1 + milliseconds(400);
  CHECK(step(std::tuple<u8, u16, u16>{3, 960, 800}, t2).pulse_buttons == u32{0});
  CHECK(step(std::tuple<u8, u16, u16>{3, 970, 350}, t2 + milliseconds(70)).pulse_buttons == UP);
  CHECK(step(std::nullopt, t2 + milliseconds(90)).pulse_buttons == u32{0});

  // Slow drag exceeding SWIPE_MAX_DURATION is rejected.
  const auto t3 = t2 + milliseconds(400);
  CHECK(step(std::tuple<u8, u16, u16>{4, 1500, 500}, t3).pulse_buttons == u32{0});
  CHECK(step(std::tuple<u8, u16, u16>{4, 400, 500}, t3 + milliseconds(600)).pulse_buttons == u32{0});
}

TEST(gameinput_touchpad_map_pan_and_pinch_zoom) {
  TouchpadTracker tracker;
  const auto t0 = std::chrono::steady_clock::now();

  const auto empty = parse_report(Sony::DualSense, ds_usb_report(std::nullopt, std::nullopt), false);
  (void)tracker.update(TouchpadMode::MapOnly, empty, false, true, false, t0);

  // 1-finger pan past deadzone emits normalized pan delta.
  const auto p_start =
      parse_report(Sony::DualSense, ds_usb_report(std::tuple<u8, u16, u16>{1, 500, 500}, std::nullopt), false);
  const auto out0 = tracker.update(TouchpadMode::MapOnly, p_start, false, true, false, t0);
  CHECK(out0.map_pan[0] == 0.0f);
  CHECK(out0.map_pan[1] == 0.0f);

  const auto p_move =
      parse_report(Sony::DualSense, ds_usb_report(std::tuple<u8, u16, u16>{1, 884, 608}, std::nullopt), false);
  const auto out1 = tracker.update(TouchpadMode::MapOnly, p_move, false, true, false, t0);
  CHECK(out1.map_pan[0] > 0.19f && out1.map_pan[0] < 0.21f);
  CHECK(out1.map_pan[1] > 0.09f && out1.map_pan[1] < 0.11f);
  CHECK(out1.pulse_buttons == u32{0});

  // 2-finger pinch spread zooms in (positive wheel delta); pinch close zooms out.
  const auto pinch0 = parse_report(
      Sony::DualSense,
      ds_usb_report(std::tuple<u8, u16, u16>{1, 800, 540}, std::tuple<u8, u16, u16>{2, 1120, 540}),
      false);
  CHECK(tracker.update(TouchpadMode::MapOnly, pinch0, false, true, false, t0).map_zoom == 0);

  const auto spread = parse_report(
      Sony::DualSense,
      ds_usb_report(std::tuple<u8, u16, u16>{1, 400, 540}, std::tuple<u8, u16, u16>{2, 1520, 540}),
      false);
  const auto out_in = tracker.update(TouchpadMode::MapOnly, spread, false, true, false, t0);
  CHECK(out_in.map_zoom > 300);

  const auto close = parse_report(
      Sony::DualSense,
      ds_usb_report(std::tuple<u8, u16, u16>{1, 700, 540}, std::tuple<u8, u16, u16>{2, 1220, 540}),
      false);
  const auto out_out = tracker.update(TouchpadMode::MapOnly, close, false, true, false, t0);
  CHECK(out_out.map_zoom < -200);

  // Closing the map while fingers are still held suppresses accidental gameplay swipe until lift.
  const auto drag_after_close =
      parse_report(Sony::DualSense, ds_usb_report(std::tuple<u8, u16, u16>{1, 1600, 540}, std::nullopt), false);
  const auto out_close = tracker.update(TouchpadMode::Full, drag_after_close, false, false, false, t0);
  CHECK(out_close.clear_pulse);
  CHECK(out_close.pulse_buttons == u32{0});
}

TEST(gameinput_touchpad_split_click_and_multitouch_suppression) {
  TouchpadTracker tracker;
  const auto t0 = std::chrono::steady_clock::now();

  // Click on right half -> click_as_menu stays true even if finger slides left while held.
  const auto right =
      parse_report(Sony::DualSense, ds_usb_report(std::tuple<u8, u16, u16>{1, 1400, 500}, std::nullopt), false);
  CHECK(tracker.update(TouchpadMode::Split, right, true, false, false, t0).click_as_menu);

  const auto slid_left =
      parse_report(Sony::DualSense, ds_usb_report(std::tuple<u8, u16, u16>{1, 200, 500}, std::nullopt), false);
  CHECK(tracker.update(TouchpadMode::Split, slid_left, true, false, false, t0).click_as_menu);
  CHECK(!tracker.update(TouchpadMode::Split, slid_left, false, false, false, t0).click_as_menu);
  CHECK(!tracker.update(TouchpadMode::Split, slid_left, true, false, false, t0).click_as_menu);
  CHECK(!tracker.update(TouchpadMode::Full, right, true, false, false, t0).click_as_menu);

  // Two fingers down -> lifting one and moving the other must not fire a swipe.
  tracker.reset();
  const auto two = parse_report(
      Sony::DualSense,
      ds_usb_report(std::tuple<u8, u16, u16>{1, 400, 500}, std::tuple<u8, u16, u16>{2, 1200, 500}),
      false);
  CHECK(tracker.update(TouchpadMode::Full, two, false, false, false, t0).pulse_buttons == u32{0});

  const auto one_moved =
      parse_report(Sony::DualSense, ds_usb_report(std::tuple<u8, u16, u16>{1, 1500, 500}, std::nullopt), false);
  CHECK(tracker.update(TouchpadMode::Full, one_moved, false, false, false, t0 + milliseconds(40))
            .pulse_buttons == u32{0});

  // Opening F10 settings menu clears active pulses and suppresses swipes & split-click.
  const auto out_menu =
      tracker.update(TouchpadMode::Split, one_moved, true, false, true, t0 + milliseconds(60));
  CHECK(out_menu.clear_pulse);
  CHECK(!out_menu.click_as_menu);
  CHECK(out_menu.pulse_buttons == u32{0});
  CHECK(out_menu.map_pan[0] == 0.0f);
  CHECK(out_menu.map_pan[1] == 0.0f);
  CHECK(out_menu.map_zoom == 0);
}

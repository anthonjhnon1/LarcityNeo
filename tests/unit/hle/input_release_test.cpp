// The released Rust build's input (larp-hle at 06c7b857): inputnames.rs,
// mousehook.rs, mapmouse.rs, modules/gameinput/taps.rs, the engine of
// modules/gameinput/mouse.rs and the poll's parts of modules/gameinput.rs.
// The expectations are those sources' own tests' (their names are given).
//
// Nothing here installs a hook, clips, hides or moves the cursor, registers
// raw input or reads the mouse: the tests of the capture run on the engine's
// mock (mouse::detail::mock_os), with window handles that are numbers only.
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/core/base.h"
#include "larp/hle/inputnames.h"
#include "larp/hle/mapmouse.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "larp/hle/modules/gameinput/taps.h"
#include "larp/hle/mousehook.h"
#include "larp/hle/pending.h"
#include "larp/hle/vehicle.h"

namespace {

using namespace larp;
namespace gi = larp::hle::gameinput;
namespace controls = larp::hle::gameinput::controls;
namespace mouse = larp::hle::gameinput::mouse;
namespace md = larp::hle::gameinput::mouse::detail;
namespace names = larp::hle::inputnames;
namespace mapm = larp::hle::mapmouse::detail;
namespace hook = larp::hle::mousehook::detail;
namespace menu = larp::hle::pending::settings;

using gi::A;
using gi::B;
using gi::LEFT_SHOULDER;
using gi::LEFT_STICK;
using gi::RIGHT_SHOULDER;
using gi::RIGHT_STICK;
using gi::X;
using md::BUTTON_LEFT;
using md::BUTTON_RIGHT;
using md::BUTTON_X1;
using md::BUTTON_X2;

// Window messages, by number (no <windows.h> here).
constexpr u32 kSetFocus = 0x0007;
constexpr u32 kKillFocus = 0x0008;
constexpr u32 kActivate = 0x0006;
constexpr u32 kSetCursor = 0x0020;
constexpr u32 kInput = 0x00FF;
constexpr u32 kKeyDown = 0x0100;
constexpr u32 kSysKeyDown = 0x0104;
constexpr u32 kMouseMove = 0x0200;
constexpr u32 kLDown = 0x0201;
constexpr u32 kLUp = 0x0202;
constexpr u32 kRDown = 0x0204;
constexpr u32 kRUp = 0x0205;
constexpr u32 kMDown = 0x0207;
constexpr u32 kMUp = 0x0208;
constexpr u32 kWheel = 0x020A;
constexpr u32 kXDown = 0x020B;
constexpr u32 kXUp = 0x020C;

bool close_to(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }

gi::KeyState ks(u8 vk) {
  gi::KeyState k{};
  k.virtual_key = vk;
  return k;
}

/// The bindings of a `controls.ini` text.
mouse::Bindings bindings_of(std::string_view text) { return controls::build(controls::parse_ini(text)); }

/// The Classic PC preset's.
mouse::Bindings classic_bindings() {
  controls::Entries e;
  for (const auto& [key, value] : controls::classic_preset()) e[std::string(key)] = std::string(value);
  return controls::build(e);
}

/// The Rust tests' `default_bindings`.
mouse::Bindings default_bindings() {
  mouse::Bindings b;
  b.buttons = {
      {0x1B, gi::MENU},      {'V', gi::VIEW},        {0x10, A},           {0x0D, A},          {0x20, X},
      {'R', B},              {0x08, B},              {'F', gi::Y},        {'E', gi::RIGHT},   {0x27, gi::RIGHT},
      {0x09, LEFT_SHOULDER}, {'Q', RIGHT_SHOULDER},  {0x11, LEFT_STICK},  {'C', RIGHT_STICK},
  };
  b.focus = {0x14};
  b.left_trigger = 'Z';
  b.right_trigger = 'X';
  b.move_up = {'W'};
  b.move_down = {'S'};
  b.move_left = {'A'};
  b.move_right = {'D'};
  b.handbrake = 0x20;
  b.right_stick_mouse = 0x12;
  return b;
}

u32 buttons_of(const mouse::Bindings& b, std::vector<gi::KeyState> keys, u32 mb, bool driving = false,
               bool cinematic = false, bool direct = false) {
  return md::eval_buttons(b, keys, mb, driving, cinematic, direct);
}

struct Flown {
  u32 buttons = 0;
  float lt = 0.0f;
  float rt = 0.0f;
  float lx = 0.0f;
  float ly = 0.0f;

  friend bool operator==(const Flown&, const Flown&) = default;
};

/// The Rust tests' `fly`.
Flown fly(const mouse::Bindings& b, std::vector<gi::KeyState> keys, u32 mb) {
  Flown f;
  f.buttons = md::eval_flight_buttons(b, keys, mb, true);
  md::apply_flight_overrides(b, keys, mb, f.buttons, f.lt, f.rt, f.lx, f.ly);
  return f;
}

/// The engine on its mock, with mouse and keyboard on or off, for one test.
struct Mocked {
  explicit Mocked(bool enabled) {
    md::mock_os(true);
    controls::Controls c;
    c.enabled = enabled;
    c.keys = default_bindings();
    md::reset_for_test(c);
    gi::set_f10_open_for_test(false);
  }
  ~Mocked() {
    gi::set_f10_open_for_test(false);
    md::reset_for_test(controls::Controls{});
    md::mock_os(false);
  }
};

void* window(uptr at) { return reinterpret_cast<void*>(at); }

}  // namespace

// ---- inputnames.rs ----

// names_parse_to_the_virtual_keys_and_sources
TEST(inputnames_names_parse) {
  CHECK(names::param_by_name("KEY_W") == std::optional<u32>(0x57));
  CHECK(names::param_by_name("key_escape") == std::optional<u32>(0x1b));
  CHECK(names::param_by_name("MOUSE_LEFT") == std::optional<u32>(0x1000));
  CHECK(names::param_by_name("MOUSE_X") == std::optional<u32>(0x100a));
  CHECK(names::param_by_name("CURSOR_X") == std::optional<u32>(0x2000));
  CHECK(names::param_by_name("PAD_RDOWN") == std::optional<u32>(0x3006));
  CHECK(names::param_by_name("PAD_LY") == std::optional<u32>(0x3011));
  CHECK(!names::param_by_name("KEY_NOT_A_KEY").has_value());
}

// a_parameter_with_two_names_writes_the_first,
// a_parameter_without_a_name_is_shown_in_hex
TEST(inputnames_first_name_and_label) {
  CHECK(names::param_by_name("KEY_PAGEUP") == std::optional<u32>(0x21));
  CHECK(names::param_by_name("KEY_PRIOR") == std::optional<u32>(0x21));
  CHECK(names::first_name(0x21) == std::optional<std::string_view>("KEY_PAGEUP"));
  CHECK(names::param_name(0x21) == std::optional<std::string_view>("KEY_PAGEUP"));
  CHECK(std::optional<std::string_view>(names::param_label(0x22)) == names::first_name(0x22));
  CHECK(names::param_label(0x57) == "KEY_W");
  CHECK(names::param_label(0x0e) == "0xe");
  CHECK(!names::first_name(0x0e).has_value());
}

// the_table_round_trips
TEST(inputnames_table_round_trips) {
  CHECK(!names::params().empty());
  for (const names::Param& p : names::params()) {
    CHECK(names::param_by_name(p.name) == std::optional<u32>(p.param));
    const auto first = names::first_name(p.param);
    REQUIRE(first.has_value());
    CHECK(names::param_by_name(*first) == std::optional<u32>(p.param));
    std::optional<std::string_view> table_first;
    for (const names::Param& q : names::params()) {
      if (q.param == p.param) {
        table_first = q.name;
        break;
      }
    }
    CHECK(names::param_name(p.param) == table_first);
  }
}

// ---- mousehook.rs ----

// direct_camera_defaults_on_with_stick_opt_out
TEST(mousehook_direct_camera_setting) {
  using hook::parse_direct_camera;
  CHECK(parse_direct_camera(std::nullopt));
  CHECK(parse_direct_camera(""));
  CHECK(parse_direct_camera("direct"));
  CHECK(parse_direct_camera("1"));
  CHECK(parse_direct_camera("native"));
  CHECK(!parse_direct_camera("stick"));
  CHECK(!parse_direct_camera("emulated"));
  CHECK(!parse_direct_camera("0"));
  CHECK(!parse_direct_camera("off"));
  CHECK(!parse_direct_camera("false"));
  CHECK(!parse_direct_camera(" OFF "));
}

TEST(mousehook_hud_component_shows) {
  // A HUD table of three components, as the title lays them out.
  struct Comp {
    alignas(8) unsigned char bytes[0x40];
  };
  static u64 vtbl[6];
  static u64 other_vtbl[6];
  static Comp comps[3];
  alignas(8) static unsigned char table[16 * 3];
  const uptr base = 0x100000;
  vtbl[5] = static_cast<u64>(base + hook::HUD_STD_STATE_VFN);
  other_vtbl[5] = static_cast<u64>(base + 0x1234);
  const u32 hashes[3] = {0x100, 0x200, 0x300};
  const auto set_comp = [&](usize i, const u64* vt, u32 vis, u16 pending, u8 state) {
    std::memset(comps[i].bytes, 0, sizeof comps[i].bytes);
    const u64 vt_at = reinterpret_cast<uptr>(vt);
    std::memcpy(comps[i].bytes, &vt_at, 8);
    std::memcpy(comps[i].bytes + 0x34, &vis, 4);
    std::memcpy(comps[i].bytes + 0x38, &pending, 2);
    comps[i].bytes[0x3a] = state;
    const u64 comp_at = reinterpret_cast<uptr>(comps[i].bytes);
    std::memcpy(table + i * 16, &hashes[i], 4);
    std::memcpy(table + i * 16 + 8, &comp_at, 8);
  };
  const u64 entries = reinterpret_cast<uptr>(table);
  using hook::hud_comp_visible;

  set_comp(0, vtbl, 0, 0, 2);  // not hidden: shows
  set_comp(1, vtbl, 1, 0, 2);  // hidden
  set_comp(2, vtbl, 3, 0, 2);  // hidden, but forced on
  CHECK(hud_comp_visible(base, entries, 3, 0x100));
  CHECK(!hud_comp_visible(base, entries, 3, 0x200));
  CHECK(hud_comp_visible(base, entries, 3, 0x300));
  CHECK(!hud_comp_visible(base, entries, 3, 0x150));
  CHECK(!hud_comp_visible(base, entries, 3, 0x50));
  CHECK(!hud_comp_visible(base, entries, 3, 0x400));
  CHECK(!hud_comp_visible(base, entries, 0, 0x100));
  CHECK(!hud_comp_visible(base, entries, 2, 0x300));

  set_comp(0, vtbl, 0, 0, 1);  // not in its shown state
  CHECK(!hud_comp_visible(base, entries, 3, 0x100));
  set_comp(0, vtbl, 0, 7, 2);  // a change pending
  CHECK(!hud_comp_visible(base, entries, 3, 0x100));
  set_comp(0, other_vtbl, 0, 0, 2);  // not a standard component
  CHECK(!hud_comp_visible(base, entries, 3, 0x100));
  set_comp(0, vtbl, 2, 0, 2);
  CHECK(hud_comp_visible(base, entries, 3, 0x100));
  CHECK(!hud_comp_visible(base + 0x1000, entries, 3, 0x100));  // another image
  const u64 bad = 0x8;  // not a pointer
  std::memcpy(table + 8, &bad, 8);
  CHECK(!hud_comp_visible(base, entries, 3, 0x100));
}

TEST(mousehook_without_the_hook) {
  CHECK(!larp::hle::mousehook::active());
  CHECK(!larp::hle::mousehook::camera_live());
  CHECK(!larp::hle::mousehook::is_radial_wheel_active());
  CHECK(hook::ptr_ok(0x10000) && !hook::ptr_ok(0xfffc) && !hook::ptr_ok(0x10002) && !hook::ptr_ok(u64{1} << 47));
}

// ---- mapmouse.rs ----

// map_mouse_is_full_unless_set_to_0_or_wheel
TEST(mapmouse_setting) {
  using mapm::MapMouse;
  CHECK(mapm::map_mouse(std::nullopt) == MapMouse::Full);
  CHECK(mapm::map_mouse("") == MapMouse::Full);
  CHECK(mapm::map_mouse("1") == MapMouse::Full);
  CHECK(mapm::map_mouse(" 0 ") == MapMouse::Off);
  CHECK(mapm::map_mouse("wheel") == MapMouse::Wheel);
  CHECK(mapm::map_mouse("Wheel ") == MapMouse::Wheel);
}

// a_wheel_message_presses_one_trigger_by_the_way_it_turns
TEST(mapmouse_wheel_presses) {
  using mapm::Press;
  using mapm::wheel_delta;
  using mapm::wheel_press;
  const auto wparam = [](i16 delta) { return static_cast<uptr>(static_cast<u16>(delta)) << 16; };
  CHECK(wheel_delta(wparam(120), false) == 120);
  CHECK(wheel_delta(wparam(-120), false) == -120);
  CHECK(wheel_delta(wparam(120) | 0x0001, false) == 120);  // MK_LBUTTON held
  CHECK(wheel_delta(wparam(360), false) == 360);
  CHECK(wheel_delta(wparam(-30), false) == -30);
  CHECK(wheel_delta(wparam(120), true) == -120);
  CHECK(wheel_delta(wparam(-240), true) == 240);
  CHECK(wheel_press(120) == std::optional(Press::RightTrigger));
  CHECK(wheel_press(360) == std::optional(Press::RightTrigger));
  CHECK(wheel_press(30) == std::optional(Press::RightTrigger));
  CHECK(wheel_press(-120) == std::optional(Press::LeftTrigger));
  CHECK(wheel_press(-240) == std::optional(Press::LeftTrigger));
  CHECK(!wheel_press(0).has_value());
  // A press pushed again while its pulse runs starts that pulse again.
  mapm::Ui ui;
  ui.push(Press::RightTrigger, 0);
  ui.push(Press::RightTrigger, 10);
  REQUIRE(ui.pulses.size() == 1);
  CHECK(ui.pulses[0].start_us == 10);
}

// virtual_hud_map_hover_uses_output_coordinates
TEST(mapmouse_stage_to_output) {
  using mapm::map_stage_to_output;
  using P = std::array<float, 2>;
  CHECK((map_stage_to_output({1920.0f, 1080.0f}, {5160, 2160}, {3440, 1440}) == P{1720.0f, 720.0f}));
  CHECK((map_stage_to_output({0.0f, 0.0f}, {5160, 2160}, {3440, 1440}) == P{440.0f, 0.0f}));
  CHECK((map_stage_to_output({3840.0f, 2160.0f}, {5160, 2160}, {3440, 1440}) == P{3000.0f, 1440.0f}));
  CHECK((map_stage_to_output({1920.0f, 1080.0f}, {7680, 2160}, {5120, 1440}) == P{2560.0f, 720.0f}));
  CHECK((map_stage_to_output({0.0f, 0.0f}, {7680, 2160}, {5120, 1440}) == P{1280.0f, 0.0f}));
  CHECK((map_stage_to_output({3840.0f, 2160.0f}, {7680, 2160}, {5120, 1440}) == P{3840.0f, 1440.0f}));
}

// a_short_press_is_no_drag, a_long_move_drags_from_the_origin_then_steps
TEST(mapmouse_drag_steps) {
  mapm::Ui ui;
  ui.lmb = mapm::Held{{100, 100}, {100, 100}, {0.5f, 0.5f}, false};
  CHECK(!ui.moved(102, 102, {0.5f, 0.5f}).has_value());
  CHECK(!ui.lmb->dragged);

  mapm::Ui drag;
  drag.lmb = mapm::Held{{100, 100}, {100, 100}, {0.1f, 0.1f}, false};
  CHECK((drag.moved(105, 100, {0.2f, 0.1f}) == std::optional(mapm::Moved{5, 0, {0.1f, 0.1f}})));
  CHECK((drag.moved(107, 103, {0.3f, 0.2f}) == std::optional(mapm::Moved{2, 3, {0.2f, 0.1f}})));
}

// the_drag_turns_with_the_map
TEST(mapmouse_drag_turns_with_the_map) {
  auto d = mapm::map_drag_world_delta(10, 0, 0.0f, 1.0f, 1.0f, false);
  CHECK(std::fabs(d[0] + 10.0f) < 1e-4f && std::fabs(d[1]) < 1e-4f);
  d = mapm::map_drag_world_delta(10, 0, 90.0f, 1.0f, 1.0f, false);
  CHECK(std::fabs(d[0]) < 1e-3f && std::fabs(d[1] - 10.0f) < 1e-3f);
}

// touchpad_drag_accumulates_across_reports_and_clamps_to_safe_viewport
TEST(mapmouse_touchpad_drag) {
  std::optional<mapm::DragStep> slot;
  mapm::accumulate_touchpad_drag(slot, 0.1f, -0.05f);
  mapm::accumulate_touchpad_drag(slot, 0.15f, -0.05f);
  REQUIRE(slot.has_value());
  CHECK((slot->prev_norm == std::array<float, 2>{0.5f, 0.5f}));
  CHECK(close_to(slot->cur_norm[0], 0.75f) && close_to(slot->cur_norm[1], 0.40f));
  CHECK(slot->dx_px == 320 && slot->dy_px == -128);
  // Extreme drags stay inside the safe part of the viewport.
  mapm::accumulate_touchpad_drag(slot, 5.0f, -5.0f);
  CHECK((slot->cur_norm == std::array<float, 2>{0.95f, 0.15f}));
  // Non-finite or zero deltas are ignored.
  mapm::accumulate_touchpad_drag(slot, std::nanf(""), 0.1f);
  CHECK((slot->cur_norm == std::array<float, 2>{0.95f, 0.15f}));
}

TEST(mapmouse_without_the_hook) {
  CHECK(!larp::hle::mapmouse::is_map_active());
  const larp::hle::mapmouse::MapPad pad = larp::hle::mapmouse::pad();
  CHECK(!pad.a && !pad.b && !pad.x && !pad.left_trigger && !pad.right_trigger);
}

// ---- modules/gameinput/taps.rs ----

// a_16ms_press_reaches_a_30fps_reader_once_on_its_own_device
TEST(taps_short_press_reaches_a_slow_reader_once) {
  const gi::PadState neutral;
  gi::PadState held;
  held.buttons = A;
  held.right_trigger = 1.0f;
  std::array<gi::taps::Taps, 2> slots{};
  for (gi::taps::Taps& slot : slots) {
    (void)slot.poll(held, true, 8'000);
    CHECK(slot.poll(neutral, true, 24'000) == held);
  }
  slots[1].read(held);
  CHECK(slots[1].poll(neutral, true, 32'000) == neutral);
  const gi::PadState read = slots[0].poll(neutral, true, 32'000);
  CHECK(read == held);
  slots[0].read(read);
  CHECK(slots[0].poll(neutral, true, 40'000) == neutral);
}

namespace {
// What the title sees reading `t` after a poll with `keys` at `now_ms`.
gi::PadState taps_read(gi::taps::Taps& t, const gi::PadState& keys, u64 now_ms) {
  const gi::PadState pad = t.poll(keys, true, now_ms * 1000);
  t.read(pad);
  return pad;
}
gi::PadState pad_of(u32 buttons) {
  gi::PadState p;
  p.buttons = buttons;
  return p;
}
}  // namespace

// Upstream 7b047157: a_tap_waits_out_a_hitch_and_a_long_stall_drops_it
TEST(taps_a_tap_waits_out_a_hitch_and_a_long_stall_drops_it) {
  const gi::PadState rest;
  const gi::PadState jump = pad_of(A);
  gi::taps::Taps t;
  (void)t.poll(jump, true, 8'000);
  // Released 8 ms later; the title's next read comes after an 800 ms frame.
  for (u64 now = 16; now < 800; now += 8) (void)t.poll(rest, true, now * 1000);
  CHECK(taps_read(t, rest, 808) == jump);
  CHECK(taps_read(t, rest, 841) == rest);
  // One the title does not read for longer than kKeep is gone.
  (void)t.poll(jump, true, 900'000);
  (void)t.poll(rest, true, 960'000);
  CHECK(t.poll(rest, true, 1'890'000) == jump);
  CHECK(taps_read(t, rest, 1'910) == rest);
}

// presses_between_two_reads_reach_the_title_one_by_one
TEST(taps_presses_between_two_reads_reach_the_title_one_by_one) {
  const gi::PadState rest;
  const gi::PadState tap = pad_of(gi::LEFT);
  gi::taps::Taps t;
  // Three wheel notches, a press each, before the title reads once.
  for (const u64 now : {8, 24, 40}) {
    (void)t.poll(tap, true, now * 1000);
    (void)t.poll(rest, true, (now + 8) * 1000);
  }
  std::vector<bool> seen;
  for (u64 n = 0; n < 6; ++n) seen.push_back((taps_read(t, rest, 60 + 33 * n).buttons & gi::LEFT) != 0);
  CHECK((seen == std::vector<bool>{true, false, true, false, true, false}));
}

// a_press_after_a_read_hold_shows_a_release_first
TEST(taps_a_press_after_a_read_hold_shows_a_release_first) {
  const gi::PadState rest;
  gi::PadState crouch = pad_of(B);
  crouch.left_trigger = 1.0f;
  gi::taps::Taps t;
  CHECK(taps_read(t, crouch, 8) == crouch);
  // Let go and pressed again, held, before the next read.
  (void)t.poll(rest, true, 16'000);
  CHECK(taps_read(t, crouch, 41) == rest);
  CHECK(taps_read(t, crouch, 74) == crouch);
  CHECK(taps_read(t, crouch, 107) == crouch);
  CHECK(taps_read(t, rest, 140) == rest);
}

// unread_presses_are_capped_and_capture_changes_discard_them
TEST(taps_unread_presses_are_capped_and_capture_changes_discard_them) {
  const gi::PadState rest;
  const gi::PadState tap = pad_of(A);
  gi::taps::Taps t;
  for (u64 n = 0; n < 10; ++n) {
    (void)t.poll(tap, true, (8 + 16 * n) * 1000);
    (void)t.poll(rest, true, (16 + 16 * n) * 1000);
  }
  usize presses = 0;
  for (u64 n = 0; n < 30; ++n) presses += (taps_read(t, rest, 200 + 33 * n).buttons & A) != 0 ? 1 : 0;
  CHECK(presses == gi::taps::kMost);
  (void)t.poll(tap, true, 2'000'000);
  CHECK(t.poll(rest, false, 2'008'000) == rest);
  CHECK(t.poll(rest, true, 2'016'000) == rest);
}

// a_physical_pad_does_not_hide_a_queued_keyboard_release (larpcity/larp#3596)
TEST(taps_a_physical_pad_does_not_hide_a_queued_keyboard_release) {
  const gi::PadState neutral;
  const gi::PadState held = pad_of(A);
  gi::taps::Taps t;
  (void)t.poll(held, true, 8'000);
  t.read(t.poll(held, true, 16'000));
  (void)t.poll(neutral, true, 24'000);
  gi::PadState release = t.poll(neutral, true, 32'000);
  CHECK((release.buttons & A) == 0);
  t.read(held);  // The physical pad still holds A, so the release was not seen.
  release = t.poll(neutral, true, 40'000);
  CHECK((release.buttons & A) == 0);
  t.read(release);
}

// Upstream a5be5808: a_keyboard_tap_inside_a_pad_hold_does_not_press_after_it.
// A keyboard tap at 200 ms while a pad holds the same button until
// pad_release_ms, the title reading every 32 ms: no read goes up -> down
// once the pad let go.
TEST(taps_a_keyboard_tap_inside_a_pad_hold_does_not_press_after_it) {
  for (const u64 pad_release_ms : {400, 700, 1100}) {
    gi::taps::Taps t;
    bool was = false;
    bool late = false;
    for (u64 ms = 8; ms <= pad_release_ms + 400; ms += 8) {
      const u32 key = ms >= 200 && ms < 216 ? A : 0;
      const gi::PadState keys = t.poll(pad_of(key), true, ms * 1000);
      if (ms % 32 == 0) {
        const gi::PadState merged = pad_of(keys.buttons | (ms < pad_release_ms ? A : 0));
        t.read(merged);
        const bool down = (merged.buttons & A) != 0;
        late = late || (down && !was && ms >= pad_release_ms);
        was = down;
      }
    }
    CHECK(!late);
  }
}

// ---- modules/gameinput.rs ----

// idle_or_disconnected_pads_hand_mapped_input_back_without_stealing_it_from_another_pad
TEST(gameinput_pad_activity) {
  using controls::Mode;
  gi::PadActivity activity;
  gi::PadState pressed;
  pressed.buttons = A;
  gi::PadState drift;
  drift.left_x = 0.1f;
  activity.observe(0, drift, 10);
  CHECK(activity.maps_keys(Mode::Auto, false, 10));
  activity.observe(0, pressed, 100);
  CHECK(!activity.maps_keys(Mode::Auto, true, 101));
  CHECK(activity.maps_keys(Mode::Mnk, true, 101));
  // Polling a held, unchanged packet renews its priority.
  activity.observe(0, pressed, 290'100);
  activity.observe(1, pressed, 300'000);
  activity.gone(0);
  CHECK(!activity.maps_keys(Mode::Auto, true, 599'999));
  CHECK(activity.maps_keys(Mode::Auto, true, 600'000));
  activity.observe(1, pressed, 610'000);
  activity.gone(1);
  CHECK(activity.maps_keys(Mode::Auto, true, 610'001));
  CHECK(!activity.maps_keys(Mode::Pad, true, 610'001));
  CHECK(activity.maps_keys(Mode::Pad, false, 610'001));
}

// menu_poll_state_boundary_between_analog_drift_and_digital_close_button
// (without the menu's `Swallow`, which is the settings menu's: not ported).
TEST(gameinput_menu_poll_state) {
  using Pads = std::array<std::optional<gi::PadState>, gi::PADS>;
  const auto one = [](gi::PadState p) {
    Pads pads{};
    pads[0] = p;
    return pads;
  };
  gi::PadState drifting_close;
  drifting_close.buttons = B;
  drifting_close.left_x = 0.35f;
  drifting_close.right_y = -0.35f;
  drifting_close.left_trigger = 0.35f;
  CHECK(drifting_close.pressed());
  gi::MenuPoll p = gi::menu_poll_state(one(drifting_close), {});
  CHECK(p.held == menu::BACK && p.pad_buttons == B && p.raw_vks.empty());
  // B let go with the drift still past 0.25: pressed, but no action and no
  // digital button.
  gi::PadState drifting_idle = drifting_close;
  drifting_idle.buttons = 0;
  CHECK(drifting_idle.pressed());
  p = gi::menu_poll_state(one(drifting_idle), {});
  CHECK(p.held == 0 && p.pad_buttons == 0);
  // Exactly half way is no direction; past it is, without a digital button.
  gi::PadState at_half;
  at_half.left_x = 0.5f;
  CHECK(at_half.pressed());
  CHECK(gi::menu_poll_state(one(at_half), {}).held == 0);
  gi::PadState past_half;
  past_half.left_x = 0.55f;
  p = gi::menu_poll_state(one(past_half), {});
  CHECK(p.held == menu::RIGHT && p.pad_buttons == 0);
  gi::PadState held_past_close;
  held_past_close.buttons = B;
  held_past_close.left_x = 0.55f;
  p = gi::menu_poll_state(one(held_past_close), {});
  CHECK(p.held == (menu::BACK | menu::RIGHT) && p.pad_buttons == B);
  // The menu's switch on a pad: View + Menu, or both shoulders + View.
  gi::PadState chord;
  chord.buttons = gi::VIEW | gi::MENU;
  chord.left_x = 0.35f;
  p = gi::menu_poll_state(one(chord), {});
  CHECK(p.held == menu::TOGGLE && p.pad_buttons == (gi::VIEW | gi::MENU));
  gi::PadState view_only;
  view_only.buttons = gi::VIEW;
  CHECK(gi::menu_poll_state(one(view_only), {}).held == 0);
  gi::PadState bumpers;
  bumpers.buttons = LEFT_SHOULDER | RIGHT_SHOULDER | gi::VIEW;
  CHECK(gi::menu_poll_state(one(bumpers), {}).held == (menu::TOGGLE | menu::PREV_PAGE | menu::NEXT_PAGE));

  // The keys: F10, F7, the arrows, Enter, Escape, Tab, the page keys, Q, E,
  // Space and F; every key's virtual key is passed on.
  const std::vector<gi::KeyState> keys = {ks(0x79), ks(0x76), ks(0x26), ks(0x0D), ks(0x22)};
  p = gi::menu_poll_state(Pads{}, keys);
  CHECK(p.held == (menu::TOGGLE | menu::FIRST_PERSON | menu::UP | menu::CONFIRM | menu::NEXT_PAGE));
  CHECK((p.raw_vks == std::vector<u8>{0x79, 0x76, 0x26, 0x0D, 0x22}));
  const std::vector<gi::KeyState> more = {ks(0x1B), ks(0x09), ks(0x21), ks(0x25), ks(0x27), ks(0x28)};
  CHECK(gi::menu_poll_state(Pads{}, more).held ==
        (menu::BACK | menu::NEXT_PAGE | menu::PREV_PAGE | menu::LEFT | menu::RIGHT | menu::DOWN));
  const std::vector<gi::KeyState> tabs = {ks('Q'), ks('E'), ks(0x20), ks('F')};
  CHECK(gi::menu_poll_state(Pads{}, tabs).held ==
        (menu::PREV_PAGE | menu::NEXT_PAGE | menu::RESET | menu::RESET_ALL));
  // Two pads: either's buttons.
  Pads two{};
  gi::PadState pa;
  pa.buttons = gi::X;
  gi::PadState pb;
  pb.buttons = gi::Y | gi::DOWN;
  two[1] = pa;
  two[3] = pb;
  p = gi::menu_poll_state(two, {});
  CHECK(p.held == (menu::RESET | menu::RESET_ALL | menu::DOWN) && p.pad_buttons == (gi::X | gi::Y | gi::DOWN));
  // The actions' values are the menu's.
  static_assert(menu::UP == 1 && menu::BACK == 0x20 && menu::TOGGLE == 0x100 && menu::RESET_ALL == 0x800);
}

// the_trainer_switch_ignores_surrounding_whitespace (modules/mod.rs),
// key_states_preserve_order_and_virtual_keys
TEST(gameinput_trainer_switch_and_key_states) {
  CHECK(gi::trainer_said("1") && gi::trainer_said(" 1 ") && gi::trainer_said("1\r\n"));
  CHECK(!gi::trainer_said(std::nullopt) && !gi::trainer_said("") && !gi::trainer_said("0") &&
        !gi::trainer_said("true"));
  const u8 held[] = {'A', 'B', 'Z'};
  const std::vector<gi::KeyState> keys = gi::host::key_states(held);
  REQUIRE(keys.size() == 3);
  CHECK(keys[0].virtual_key == 'A' && keys[1].virtual_key == 'B' && keys[2].virtual_key == 'Z');
  for (const gi::KeyState& k : keys) CHECK(k.code_point == 0 && !k.dead_key);
}

TEST(gameinput_playstation_stand_ins) {
  CHECK(!gi::playstation_pad_present());
  CHECK(!gi::playstation_touchpad_map_enabled());
  CHECK(!gi::stop_playstation_rumble());
  CHECK(!gi::set_dualsense_haptics("on"));
  CHECK(!gi::dualsense_haptics_live());
  static_assert(gi::FALLBACK == 4 && gi::KEYBOARD == 5 && gi::DEVICES == 6);
}

// ---- modules/gameinput/mouse.rs: the pure parts ----

// gamepad_cursor_hides_only_over_foreground_client_area
TEST(mouse_pad_cursor_hides_over_the_client_area) {
  constexpr iptr kClient = 1;   // HTCLIENT
  constexpr iptr kCaption = 2;  // HTCAPTION
  constexpr iptr kLeft = 10;    // HTLEFT
  CHECK(md::should_hide_pad_cursor(kSetCursor, kClient, true));
  CHECK(!md::should_hide_pad_cursor(kSetCursor, kCaption, true));
  CHECK(!md::should_hide_pad_cursor(kSetCursor, kLeft, true));
  CHECK(!md::should_hide_pad_cursor(kSetCursor, kClient, false));
  CHECK(!md::should_hide_pad_cursor(kMouseMove, kClient, true));
}

// walk_stick_keeps_direction_and_shortens,
// ads_sensitivity_scales_only_while_aiming_armed
TEST(mouse_walk_stick_and_ads_sensitivity) {
  auto [x, y] = md::walk_stick(1.0f, 1.0f, 0.4f);
  CHECK(close_to(std::hypot(x, y), 0.4f) && std::fabs(x - y) < 1e-6f);
  std::tie(x, y) = md::walk_stick(0.0f, -1.0f, 0.4f);
  CHECK(std::fabs(x) < 1e-6f && std::fabs(y + 0.4f) < 1e-6f);
  CHECK((md::walk_stick(0.0f, 0.0f, 0.4f) == std::pair<float, float>{0.0f, 0.0f}));
  CHECK(close_to(md::effective_look_sensitivity(0.8f, 0.5f, false), 0.8f, 1e-6f));
  CHECK(close_to(md::effective_look_sensitivity(0.8f, 0.5f, true), 0.4f, 1e-6f));
}

// on_the_map_the_wheel_mode_keeps_the_mouse_and_gives_the_map_the_wheel_alone
TEST(mouse_map_route) {
  using md::map_route;
  using md::MapRoute;
  const u32 buttons[] = {kLDown, kLUp, kRDown, kRUp, kMDown, kMUp, kXDown, kXUp};
  CHECK((map_route(true, kWheel) == MapRoute{false, true}));
  for (const u32 m : {kMouseMove, kInput, kKillFocus, kSetFocus, kActivate}) {
    CHECK((map_route(true, m) == MapRoute{false, false}));
  }
  for (const u32 m : buttons) CHECK((map_route(true, m) == MapRoute{false, false}));
  CHECK((map_route(false, kMouseMove) == MapRoute{true, true}));
  CHECK((map_route(false, kWheel) == MapRoute{true, true}));
  for (const u32 m : buttons) CHECK((map_route(false, m) == MapRoute{true, m != kXUp}));
  CHECK((map_route(false, kInput) == MapRoute{true, false}));
}

// lmb_melee_only_on_foot_unarmed_and_when_on
TEST(mouse_lmb_melee) {
  const auto run = [](bool on_foot, bool wheel, u32 mb, bool enabled, std::optional<bool> unarmed) {
    u32 b = 0;
    md::apply_lmb_melee(on_foot, wheel, mb, enabled, unarmed, b);
    return (b & X) != 0;
  };
  CHECK(run(true, false, BUTTON_LEFT, true, true));
  CHECK(!run(true, false, BUTTON_LEFT, false, true));
  CHECK(!run(true, false, BUTTON_LEFT, true, false));
  CHECK(!run(true, false, BUTTON_LEFT, true, std::nullopt));
  CHECK(!run(false, false, BUTTON_LEFT, true, true));
  CHECK(!run(true, true, BUTTON_LEFT, true, true));
  CHECK(!run(true, false, BUTTON_RIGHT, true, true));
}

// modifier_vks_match_left_and_right_host_keys
TEST(mouse_modifier_keys_by_side) {
  const std::vector<gi::KeyState> keys = {ks(0xA0), ks(0xA3), ks(0xA4)};
  CHECK(md::key_held(keys, 0x10));
  CHECK(md::key_held(keys, 0xA0));
  CHECK(!md::key_held(keys, 0xA1));
  CHECK(md::key_held(keys, 0x11));
  CHECK(md::key_held(keys, 0x12));
  CHECK(md::bound_vk_held(keys, BUTTON_X1, 0x05) && !md::bound_vk_held(keys, BUTTON_X1, 0x06));
  CHECK(md::is_mouse_vk(0x01) && md::is_mouse_vk(0x06) && !md::is_mouse_vk(0x03) && !md::is_mouse_vk('A'));
}

// focus_presses_ls_and_rs_and_mouse4_override_suppresses_default_lb,
// melee_alias_and_mouse_button_trigger_binds, melee_adds_a_key_for_x_beside_jump
TEST(mouse_focus_and_melee_bindings) {
  const mouse::Bindings def = bindings_of("");
  CHECK(buttons_of(def, {ks(0x14)}, 0) == (LEFT_STICK | RIGHT_STICK));
  CHECK(buttons_of(def, {}, BUTTON_X1) == LEFT_SHOULDER);
  mouse::Bindings b = bindings_of("focus = Mouse4\n");
  CHECK(buttons_of(b, {}, BUTTON_X1) == (LEFT_STICK | RIGHT_STICK));
  CHECK(buttons_of(b, {}, BUTTON_X2) == RIGHT_SHOULDER);
  // `melee = Mouse4`: Mouse4 presses X (melee), not the LB fallback.
  b = bindings_of("melee = Mouse4\n");
  CHECK(buttons_of(b, {}, BUTTON_X1) == X);
  // `rt = Mouse4`: Mouse4 is claimed by the trigger, no LB fallback.
  b = bindings_of("rt = Mouse4\n");
  CHECK(b.right_trigger == 0x05);
  CHECK(buttons_of(b, {}, BUTTON_X1) == 0);

  b = bindings_of("jump = SPACE\nmelee = Mouse4\n");
  CHECK(buttons_of(b, {}, BUTTON_X1) == X);
  CHECK(buttons_of(b, {ks(0x20)}, 0) == X);
  b = bindings_of("melee = Mouse4\n");
  CHECK(buttons_of(b, {ks(0x20)}, 0) == X);
  b = bindings_of("jump = none\nmelee = Mouse4\n");
  CHECK(buttons_of(b, {}, BUTTON_X1) == X);
  CHECK(buttons_of(b, {ks(0x20)}, 0) == 0);
  b = bindings_of("jump = SPACE\nmelee = none\n");
  CHECK(buttons_of(b, {ks(0x20)}, 0) == X);
}

// driving_space_maps_to_a_handbrake_without_on_foot_binding,
// driving_rmb_does_not_strobe_lb_while_lmb_fires_rb,
// driving_preserves_gas_brake_and_motorcycle_lean,
// driving_handbrake_sends_a_normally_and_yields_to_x_in_cinematic_mode
TEST(mouse_driving) {
  const mouse::Bindings cfg = default_bindings();
  u32 buttons = buttons_of(cfg, {ks(0x20)}, 0, true);
  CHECK((buttons & A) != 0);
  CHECK((buttons & X) == 0);

  buttons = 0;
  float lt = 1.0f;
  float rt = 0.0f;
  float ly = 0.0f;
  md::apply_driving_overrides(cfg, {}, BUTTON_RIGHT, false, false, buttons, lt, rt, ly);
  CHECK((buttons & LEFT_SHOULDER) == 0);
  CHECK(lt == 0.0f);
  md::apply_driving_overrides(cfg, {}, BUTTON_LEFT, false, false, buttons, lt, rt, ly);
  CHECK((buttons & RIGHT_SHOULDER) != 0);
  u32 wheel_buttons = 0;
  md::apply_driving_overrides(cfg, {}, BUTTON_LEFT, true, false, wheel_buttons, lt, rt, ly);
  CHECK((wheel_buttons & RIGHT_SHOULDER) == 0);
  // With the cinematic camera the buttons stay the triggers.
  u32 cin_buttons = 0;
  float cin_lt = 1.0f;
  float cin_rt = 1.0f;
  float cin_ly = 0.0f;
  md::apply_driving_overrides(cfg, {}, BUTTON_LEFT | BUTTON_RIGHT, false, true, cin_buttons, cin_lt, cin_rt, cin_ly);
  CHECK(cin_buttons == 0 && cin_lt == 1.0f && cin_rt == 1.0f);

  const std::vector<gi::KeyState> keys = {ks('W'), ks(0xA0)};
  buttons = buttons_of(cfg, keys, 0, true);
  lt = rt = ly = 0.0f;
  md::apply_driving_overrides(cfg, keys, 0, false, false, buttons, lt, rt, ly);
  CHECK(lt == 0.0f && rt == 1.0f && ly == 1.0f);
  CHECK((buttons & A) == 0);

  mouse::Bindings more = default_bindings();
  more.buttons.emplace_back(u8{'G'}, X);
  CHECK(buttons_of(more, {ks(0x20)}, 0) == X);
  CHECK(buttons_of(more, {ks(0x20)}, 0, true) == A);
  CHECK(buttons_of(more, {ks(0x20), ks('G')}, 0, true) == (A | X));
  CHECK(buttons_of(more, {ks(0x20)}, 0, true, true) == X);
  mouse::Bindings mb_cfg = default_bindings();
  mb_cfg.handbrake = 0x05;
  CHECK(buttons_of(mb_cfg, {}, BUTTON_X1) == LEFT_SHOULDER);
  CHECK(buttons_of(mb_cfg, {}, BUTTON_X1, true) == A);
}

// pilot_seat_keys_map_to_console_pad_flight_controls
TEST(mouse_pilot_seat_keys) {
  const mouse::Bindings b = classic_bindings();
  for (const u8 vk : {u8{'W'}, u8{0x68}}) CHECK((fly(b, {ks(vk)}, 0) == Flown{0, 0.0f, 0.0f, 0.0f, 1.0f}));
  for (const u8 vk : {u8{'S'}, u8{0x65}}) CHECK((fly(b, {ks(vk)}, 0) == Flown{0, 0.0f, 0.0f, 0.0f, -1.0f}));
  for (const u8 vk : {u8{'A'}, u8{0x64}}) CHECK((fly(b, {ks(vk)}, 0) == Flown{0, 0.0f, 0.0f, -1.0f, 0.0f}));
  for (const u8 vk : {u8{'D'}, u8{0x66}}) CHECK((fly(b, {ks(vk)}, 0) == Flown{0, 0.0f, 0.0f, 1.0f, 0.0f}));
  for (const u8 vk : {u8{'Q'}, u8{0x67}}) CHECK((fly(b, {ks(vk)}, 0) == Flown{X, 0.0f, 0.0f, 0.0f, 0.0f}));
  for (const u8 vk : {u8{'E'}, u8{0x69}}) CHECK((fly(b, {ks(vk)}, 0) == Flown{B, 0.0f, 0.0f, 0.0f, 0.0f}));
  CHECK((fly(b, {ks(0x6B)}, 0) == Flown{0, 0.0f, 1.0f, 0.0f, 0.0f}));
  CHECK((fly(b, {ks(0x6D)}, 0) == Flown{0, 1.0f, 0.0f, 0.0f, 0.0f}));
  for (const u8 vk : {u8{0x20}, u8{0x60}}) CHECK(fly(b, {ks(vk)}, 0).buttons == RIGHT_SHOULDER);
  CHECK(fly(b, {ks('G')}, 0).buttons == LEFT_STICK);
  // The triggers the buttons set are not cleared.
  u32 buttons = 0;
  float lt = 1.0f;
  float rt = 1.0f;
  float lx = 0.0f;
  float ly = 0.0f;
  md::apply_flight_overrides(b, {}, BUTTON_LEFT | BUTTON_RIGHT, buttons, lt, rt, lx, ly);
  CHECK(lt == 1.0f && rt == 1.0f);
  const Flown diagonal = fly(b, {ks(0x65), ks(0x66)}, 0);
  CHECK(diagonal.lx == 1.0f && diagonal.ly == -1.0f);
  CHECK(fly(b, {ks('W'), ks(0x68)}, 0).ly == 1.0f);
}

// flight_keys_win_over_their_on_foot_button_and_free_move_keys_still_steer
TEST(mouse_flight_keys_win_over_buttons) {
  const mouse::Bindings b = bindings_of("dpad_up = NUM8\nflight_pitch_down = NUM8\nflight_yaw_left = Q\n");
  const Flown f = fly(b, {ks(0x68)}, 0);
  CHECK((f.buttons & gi::UP) == 0);
  CHECK(f.ly == 1.0f && f.rt == 0.0f);
  CHECK(fly(b, {ks('Q')}, 0).buttons == X);
  CHECK(fly(b, {ks('W')}, 0).ly == 1.0f);
  CHECK(buttons_of(b, {ks(0x68)}, 0) == gi::UP);
  CHECK(buttons_of(b, {ks('Q')}, 0) == RIGHT_SHOULDER);
}

// flight_claimed_mouse_trigger_and_ijkl_do_not_bleed_into_throttle_or_camera
TEST(mouse_flight_claims_triggers_and_ijkl) {
  const mouse::Bindings cfg = bindings_of("flight_throttle_up = W\n"
                                          "flight_pitch_down = I\n"
                                          "flight_pitch_up = K\n"
                                          "flight_roll_left = A, J\n"
                                          "flight_roll_right = D, L\n"
                                          "flight_yaw_left = X\n"
                                          "flight_fire = SPACE, MOUSE1\n");
  using md::trigger_for_seat;
  const std::vector<gi::KeyState> x = {ks('X')};
  CHECK(trigger_for_seat({}, BUTTON_LEFT, cfg.right_trigger, BUTTON_LEFT, 0x01, false, cfg.flight) == 1.0f);
  CHECK(trigger_for_seat(x, 0, cfg.right_trigger, BUTTON_LEFT, 0x01, false, cfg.flight) == 1.0f);
  CHECK(trigger_for_seat({}, BUTTON_LEFT, cfg.right_trigger, BUTTON_LEFT, 0x01, true, cfg.flight) == 0.0f);
  CHECK(trigger_for_seat(x, 0, cfg.right_trigger, BUTTON_LEFT, 0x01, true, cfg.flight) == 0.0f);
  CHECK(trigger_for_seat({}, BUTTON_RIGHT, cfg.left_trigger, BUTTON_RIGHT, 0x02, true, cfg.flight) == 1.0f);
  using S = std::pair<float, float>;
  const auto ijkl = [&](u8 vk, bool flying) {
    const std::vector<gi::KeyState> keys = {ks(vk)};
    return md::ijkl_right_stick(keys, flying, cfg.flight);
  };
  CHECK((ijkl('I', false) == S{0.0f, 1.0f}));
  for (const u8 vk : {u8{'I'}, u8{'J'}, u8{'K'}, u8{'L'}}) CHECK((ijkl(vk, true) == S{0.0f, 0.0f}));
  CHECK(md::stronger(0.3f, -0.8f) == -0.8f && md::stronger(1.0f, 0.2f) == 1.0f);
}

// puzzle_drag_holds_its_place_and_turns_round_the_rim,
// puzzle_drag_recenters_on_release_and_starts_from_the_center,
// side_buttons_bound_to_a_drag_do_not_press_lb_rb_or_show_in_prompts
TEST(mouse_puzzle_drag) {
  using S = std::pair<float, float>;
  const float range = 400.0f;
  const S p = md::drag_step({0.0f, 0.0f}, 200.0f, 0.0f, range, false);
  CHECK(std::fabs(p.first - 0.5f) < 1e-6f && p.second == 0.0f);
  CHECK(md::drag_step(p, 0.0f, 0.0f, range, false) == p);
  CHECK(md::drag_step({0.0f, 0.0f}, 0.0f, -400.0f, range, false).second > 0.99f);
  CHECK(md::drag_step({0.0f, 0.0f}, 0.0f, -400.0f, range, true).second < -0.99f);
  const S rim = md::drag_step({0.0f, 0.0f}, 4000.0f, 0.0f, range, false);
  CHECK(std::fabs(rim.first - 1.0f) < 1e-6f);
  const S turned = md::drag_step(rim, 0.0f, -400.0f, range, false);
  CHECK(close_to(std::hypot(turned.first, turned.second), 1.0f));
  CHECK(turned.second > 0.5f);
  CHECK((md::drag_output({0.01f, 0.0f}) == S{0.0f, 0.0f}));
  const S o = md::drag_output({0.1f, 0.1f});
  CHECK(std::fabs(o.first - o.second) < 1e-6f && std::hypot(o.first, o.second) > md::DRAG_DEAD_ZONE);
  CHECK(std::fabs(md::drag_output({1.0f, 0.0f}).first - 1.0f) < 1e-6f);

  std::optional<S> slot;
  CHECK(md::advance_drag(slot, true, 400.0f, 0.0f, 400.0f, false).has_value());
  const auto held = md::advance_drag(slot, true, 0.0f, 0.0f, 400.0f, false);
  REQUIRE(held.has_value());
  CHECK(close_to(held->first, 1.0f) && held->second == 0.0f);
  CHECK(!md::advance_drag(slot, false, 50.0f, 0.0f, 400.0f, false).has_value());
  CHECK(!slot.has_value());
  CHECK((md::advance_drag(slot, true, 0.0f, 0.0f, 400.0f, false) == std::optional(S{0.0f, 0.0f})));

  // Classic: the side buttons are the drag's; Modern: LB and RB.
  const mouse::Bindings classic = classic_bindings();
  CHECK(buttons_of(classic, {}, BUTTON_X1, false, false, true) == 0);
  CHECK(buttons_of(classic, {}, BUTTON_X2, false, false, true) == 0);
  const mouse::Bindings d = default_bindings();
  CHECK(buttons_of(d, {}, BUTTON_X1, false, false, true) == LEFT_SHOULDER);
  CHECK(buttons_of(d, {}, BUTTON_X2, false, false, true) == RIGHT_SHOULDER);
}

// raw_input_retarget_and_capture_ownership_policies (the pure policies)
TEST(mouse_capture_policies) {
  using md::active_capture_matches;
  using md::needs_raw_input_registration;
  using md::owns_window_focus;
  CHECK(!needs_raw_input_registration(0, 0, false));
  CHECK(!needs_raw_input_registration(0, 0, true));
  CHECK(!needs_raw_input_registration(0x1000, 0, true));
  CHECK(needs_raw_input_registration(0, 0x1000, false));
  CHECK(needs_raw_input_registration(0, 0x1000, true));
  CHECK(!needs_raw_input_registration(0x1000, 0x1000, false));
  CHECK(!needs_raw_input_registration(0x1000, 0x1000, true));
  CHECK(!needs_raw_input_registration(0x1000, 0x2000, false));
  CHECK(needs_raw_input_registration(0x1000, 0x2000, true));
  CHECK(!active_capture_matches(false, 0, 0));
  CHECK(!active_capture_matches(false, 0x2000, 0x2000));
  CHECK(!active_capture_matches(true, 0, 0));
  CHECK(!active_capture_matches(true, 0, 0x1000));
  CHECK(!active_capture_matches(true, 0x2000, 0));
  CHECK(!active_capture_matches(true, 0x2000, 0x1000));
  CHECK(active_capture_matches(true, 0x2000, 0x2000));
  // The focus is the capturing window's; without a capture, the raw input
  // window's, or anyone's while none is registered.
  CHECK(!owns_window_focus(0, 0, 0));
  CHECK(owns_window_focus(0x2000, 0x1000, 0x2000));
  CHECK(!owns_window_focus(0x2000, 0x1000, 0x1000));
  CHECK(owns_window_focus(0, 0x1000, 0x1000));
  CHECK(!owns_window_focus(0, 0x1000, 0x2000));
  CHECK(owns_window_focus(0, 0, 0x2000));
}

TEST(mouse_look_filter) {
  using namespace std::chrono_literals;
  md::LookFilter f;
  const gi::Instant t0{};
  // No motion yet: at rest.
  CHECK((f.step(0.0f, 0.0f, 1.0f, false, t0) == std::pair<float, float>{0.0f, 0.0f}));
  // Motion right: a stick past the dead zone, on the x axis; mouse down is
  // stick down unless inverted.
  const auto right = f.step(10.0f, 0.0f, 1.0f, false, t0 + 4ms);
  CHECK(right.first > 0.24f && right.first <= 1.0f && right.second == 0.0f);
  md::LookFilter g;
  CHECK(g.step(0.0f, 10.0f, 1.0f, false, t0 + 4ms).second < -0.24f);
  md::LookFilter h;
  CHECK(h.step(0.0f, 10.0f, 1.0f, true, t0 + 4ms).second > 0.24f);
  // 40 ms without motion: at rest again.
  CHECK((f.step(0.0f, 0.0f, 1.0f, false, t0 + 50ms) == std::pair<float, float>{0.0f, 0.0f}));
  CHECK(f.vx == 0.0f && f.vy == 0.0f);
  f.rest();
  CHECK(!f.last.has_value() && !f.last_motion.has_value());
  CHECK((md::normalize_unit_circle(3.0f, 4.0f) == std::pair<float, float>{0.6f, 0.8f}));
  CHECK((md::normalize_unit_circle(0.3f, 0.4f) == std::pair<float, float>{0.3f, 0.4f}));
}

// ---- modules/gameinput/mouse.rs: the capture, on the mock ----

// raw_input_retarget_and_capture_ownership_policies (set_capture's part),
// failed_raw_input_retarget_preserves_prior_capture_and_wm_input_ignores_non_owner
TEST(mouse_capture_on_the_mock) {
  using md::OsCall;
  using md::OsOp;
  {
    const Mocked mocked(true);
    CHECK(mouse::mnk_enabled() && !mouse::mouse_captured());
    // No window: nothing is taken.
    CHECK(!mouse::set_capture(nullptr, true));
    CHECK(md::take_mock_ops().empty());
    CHECK(mouse::set_capture(window(0x1000), true));
    CHECK(mouse::mouse_captured());
    CHECK((md::take_mock_ops() == std::vector<OsCall>{{OsOp::RegisterRaw, 0x1000},
                                                      {OsOp::ClipCenter, 0x1000},
                                                      {OsOp::HideCursor, 0}}));
    // Again on the same window: nothing more is asked of the system.
    CHECK(mouse::set_capture(window(0x1000), true));
    CHECK(md::take_mock_ops().empty());
    // Another window takes it over on this thread: raw input follows, the
    // cursor is clipped there and not hidden twice.
    CHECK(mouse::set_capture(window(0x2000), true));
    CHECK((md::take_mock_ops() == std::vector<OsCall>{{OsOp::RegisterRaw, 0x2000}, {OsOp::ClipCenter, 0x2000}}));
    // Letting go by a window that does not hold it changes nothing.
    CHECK(!mouse::set_capture(window(0x1000), false));
    CHECK(mouse::mouse_captured());
    CHECK(md::take_mock_ops().empty());
    CHECK(!mouse::set_capture(window(0x2000), false));
    CHECK(!mouse::mouse_captured());
    CHECK((md::take_mock_ops() == std::vector<OsCall>{{OsOp::Unclip, 0}, {OsOp::ShowCursor, 0}}));
  }
  {
    // Raw input cannot be registered: whoever had the capture keeps it.
    const Mocked mocked(true);
    CHECK(mouse::set_capture(window(0x1000), true));
    (void)md::take_mock_ops();
    md::mock_os(true, false);
    CHECK(!mouse::set_capture(window(0x2000), true));
    CHECK(mouse::mouse_captured());
    CHECK((md::take_mock_ops() == std::vector<OsCall>{{OsOp::RegisterRaw, 0x2000}}));
    // Raw motion of a window that does not hold the capture is not taken.
    md::mock_os(true, true, std::pair<i32, i32>{7, -3});
    CHECK(!mouse::handle_window_message(window(0x2000), kInput, 0, 0));
    CHECK(!mouse::handle_window_message(window(0x1000), kInput, 0, 0));
    // The owner's went to the look: a pad with the right stick off its rest.
    const gi::PadState pad = mouse::mnk_pad({});
    CHECK(pad.right_x > 0.0f && pad.right_y > 0.0f);
    CHECK(!mouse::set_capture(window(0x1000), false));
  }
}

// disabled_mnk_releases_capture_only_for_owning_hwnd (the off part)
TEST(mouse_off_takes_nothing) {
  const Mocked mocked(false);
  CHECK(!mouse::mnk_enabled());
  CHECK(!mouse::set_capture(window(0x1000), true));
  CHECK(!mouse::mouse_captured());
  CHECK(!mouse::handle_window_message(window(0x1000), kLDown, 0, 0));
  CHECK(!mouse::handle_window_message(window(0x1000), kMouseMove, 0, 0));
  CHECK(!mouse::mouse_captured());
  CHECK(md::take_mock_ops().empty());
}

// syskeydown_f10_releases_mouse_capture_without_releasing_on_other_syskeys
TEST(mouse_f10_lets_the_capture_go_and_takes_it_back) {
  const Mocked mocked(true);
  void* const hwnd = window(0x1001);
  CHECK(mouse::set_capture(hwnd, true));
  // Another system key (Alt) leaves the capture.
  CHECK(!mouse::handle_window_message(hwnd, kSysKeyDown, 0x12, 0));
  CHECK(mouse::mouse_captured());
  CHECK(md::menu_capture() == 0);
  // F10 comes as WM_SYSKEYDOWN: the capture is let go and marked.
  CHECK(!mouse::handle_window_message(hwnd, kSysKeyDown, 0x79, 0));
  CHECK(!mouse::mouse_captured());
  CHECK(md::menu_capture() == 1);
  // Motion before the poll opens the menu does not take it back early.
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  CHECK(!mouse::mouse_captured());
  // The menu seen open: still let go.
  gi::set_f10_open_for_test(true);
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  CHECK(!mouse::mouse_captured());
  CHECK(md::menu_capture() == 2);
  // The menu closed: the next mouse message takes the capture back.
  gi::set_f10_open_for_test(false);
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  CHECK(mouse::mouse_captured());
  CHECK(md::menu_capture() == 0);

  // Not captured before F10 (F6, say): the menu does not take it.
  CHECK(!mouse::set_capture(hwnd, false));
  CHECK(!mouse::handle_window_message(hwnd, kKeyDown, 0x79, 0));
  gi::set_f10_open_for_test(true);
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  gi::set_f10_open_for_test(false);
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  CHECK(!mouse::mouse_captured());

  // The focus lost while the menu is open: nothing is taken back.
  CHECK(mouse::set_capture(hwnd, true));
  CHECK(!mouse::handle_window_message(hwnd, kSysKeyDown, 0x79, 0));
  gi::set_f10_open_for_test(true);
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  CHECK(!mouse::handle_window_message(hwnd, kKillFocus, 0, 0));
  gi::set_f10_open_for_test(false);
  CHECK(!mouse::handle_window_message(hwnd, kMouseMove, 0, 0));
  CHECK(!mouse::mouse_captured());
}

TEST(mouse_keys_and_buttons_on_the_mock) {
  const Mocked mocked(true);
  void* const hwnd = window(0x1002);
  // F6 takes the capture and lets it go; both are taken from the window.
  CHECK(mouse::handle_window_message(hwnd, kKeyDown, 0x75, 0));
  CHECK(mouse::mouse_captured());
  // A repeat of the key is not.
  CHECK(!mouse::handle_window_message(hwnd, kKeyDown, 0x75, iptr{1} << 30));
  CHECK(mouse::mouse_captured());
  // The buttons and the wheel while captured: the pad's triggers, D-pad left.
  CHECK(!mouse::handle_window_message(hwnd, kLDown, 0, 0));
  CHECK(!mouse::handle_window_message(hwnd, kRDown, 0, 0));
  CHECK(!mouse::handle_window_message(hwnd, kWheel, uptr{120} << 16, 0));
  const std::vector<gi::KeyState> keys = {ks('W'), ks(0xA0)};
  gi::PadState pad = mouse::mnk_pad(keys);
  CHECK(pad.left_trigger == 1.0f && pad.right_trigger == 1.0f);
  CHECK(pad.buttons == (A | gi::LEFT));
  CHECK(pad.left_y == 1.0f && pad.left_x == 0.0f);
  // The wheel's turn is one poll's press.
  CHECK(!mouse::handle_window_message(hwnd, kLUp, 0, 0));
  CHECK(!mouse::handle_window_message(hwnd, kRUp, 0, 0));
  pad = mouse::mnk_pad({});
  CHECK(pad == gi::PadState{});
  // `]` and `[` change the sensitivity while captured, inside its range.
  const float before = mouse::look_sensitivity();
  CHECK(mouse::handle_window_message(hwnd, kKeyDown, 0xDD, 0));
  CHECK(close_to(mouse::look_sensitivity(), before * 1.15f));
  CHECK(mouse::handle_window_message(hwnd, kKeyDown, 0xDB, 0));
  CHECK(close_to(mouse::look_sensitivity(), before));
  CHECK(mouse::adjust_sensitivity(1000.0f) == mouse::MAX_SENS);
  CHECK(mouse::adjust_sensitivity(0.0001f) == mouse::MIN_SENS);
  // F5: on-foot bindings in a seat too.
  CHECK(!md::force_on_foot());
  CHECK(mouse::handle_window_message(hwnd, kKeyDown, 0x74, 0));
  CHECK(md::force_on_foot());
  // The focus lost: the capture goes, and the buttons with it.
  CHECK(!mouse::handle_window_message(hwnd, kLDown, 0, 0));
  CHECK(!mouse::handle_window_message(hwnd, kKillFocus, 0, 0));
  CHECK(!mouse::mouse_captured());
  CHECK(mouse::mnk_pad({}).right_trigger == 0.0f);
  // F6 again: taken back; and let go.
  CHECK(mouse::handle_window_message(hwnd, kKeyDown, 0x75, 0));
  CHECK(mouse::mouse_captured());
  CHECK(mouse::handle_window_message(hwnd, kKeyDown, 0x75, 0));
  CHECK(!mouse::mouse_captured());
  // The settings menu's wait for a button to bind takes the middle button.
  mouse::set_capturing_rebind(true);
  CHECK(mouse::handle_window_message(hwnd, kMDown, 0, 0));
  CHECK(mouse::take_rebind_mouse_vk() == std::optional<u8>(0x04));
  CHECK(!mouse::take_rebind_mouse_vk().has_value());
  CHECK(mouse::handle_window_message(hwnd, kXDown, uptr{2} << 16, 0));
  CHECK(mouse::take_rebind_mouse_vk() == std::optional<u8>(0x06));
  mouse::set_capturing_rebind(false);
}

TEST(mouse_store_and_seat_stand_in) {
  controls::Controls c;
  c.keys = default_bindings();
  c.sensitivity = 2.0f;
  c.invert_y = true;
  c.wheel_invert = true;
  c.keyboard_driving = true;
  c.ads_sensitivity = 0.5f;
  c.vehicle_auto_center = larp::hle::vehicle::AutoCenterMode::Auto;
  md::mock_os(true);
  md::reset_for_test(c);
  CHECK(mouse::look_sensitivity() == 2.0f);
  // Not aiming a weapon (the weapon read is not ported): the base's.
  CHECK(mouse::camera_look_sensitivity() == 2.0f);
  CHECK(mouse::look_invert_y() && mouse::wheel_invert() && mouse::live_enabled());
  CHECK(mouse::keyboard_driving_wanted() && mouse::weapon_read_wanted() && !mouse::flight_keys_wanted());
  CHECK(mouse::vehicle_auto_center_mode() == larp::hle::vehicle::AutoCenterMode::Auto && mouse::vehicle_auto_center());
  CHECK(controls::active() != nullptr && controls::active()->sensitivity == 2.0f);
  // The seat's stand-in: on foot, weapon unknown, no auto-centre hook.
  CHECK(larp::hle::vehicle::seat() == larp::hle::vehicle::Seat::None);
  CHECK(!larp::hle::vehicle::keyboard_driving() && !larp::hle::vehicle::is_unarmed().has_value());
  CHECK(!larp::hle::vehicle::auto_center_hook_active());
  md::reset_for_test(controls::Controls{});
  md::mock_os(false);
}

// The prompt style's choice (apps/larp/prompts.h) and the keys the key caps
// show (larp/hle/modules/gameinput/bound_keys.h): the tests of the released
// Rust build's run.rs (`prompt_style_tests`) and of `bound_keys_of` in
// larp-hle modules/gameinput/mouse.rs (06c7b857).
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "../../../apps/larp/prompts.h"
#include "check.h"
#include "larp/hle/modules/gameinput/bound_keys.h"

using namespace larp;
namespace ap = larp::app::prompts;
namespace controls = larp::hle::gameinput::controls;
using ap::Asked;
using ap::ControlsMode;
using ap::Style;
using pad::PadControl;

namespace {

Asked forced(Style style) { return Asked{.kind = Asked::Kind::Forced, .style = style}; }

bool yes() { return true; }
bool no() { return false; }

using Bound = std::vector<std::pair<PadControl, std::vector<u8>>>;

std::vector<u8> keys_of(const Bound& bound, PadControl control) {
  for (const auto& [bound_to, keys] : bound) {
    if (bound_to == control) return keys;
  }
  return {};
}

bool has(const std::vector<u8>& keys, u8 vk) { return std::ranges::find(keys, vk) != keys.end(); }

using Keys = std::vector<u8>;

}  // namespace

TEST(prompts_variable_maps_each_word_to_its_style) {
  CHECK(ap::prompts_asked(std::nullopt) == Asked{});
  CHECK(ap::prompts_asked("auto") == Asked{});
  CHECK(ap::prompts_asked("xbox") == Asked{.kind = Asked::Kind::Xbox});
  for (const std::string_view v : {"playstation", "ps", "dualsense", " PS "})
    CHECK(ap::prompts_asked(v) == forced(Style::PlayStation));
  for (const std::string_view v : {"keys", "keycaps", "keyboard", "kb", "Keys\r"})
    CHECK(ap::prompts_asked(v) == forced(Style::KeyCaps));
}

TEST(prompts_variable_reads_empty_and_unknown_as_auto) {
  for (const std::string_view v : {"", "key", "playstation5", "1"}) CHECK(ap::prompts_asked(v) == Asked{});
}

TEST(prompts_mouse_and_keyboard_asked_for_shows_key_caps_even_with_pads) {
  CHECK(ap::pick_prompt_style(ControlsMode::Mnk, &yes, &yes) == std::optional<Style>(Style::KeyCaps));
}

TEST(prompts_playstation_pad_shows_playstation_symbols) {
  CHECK(ap::pick_prompt_style(ControlsMode::Auto, &yes, &no) == std::optional<Style>(Style::PlayStation));
  CHECK(ap::pick_prompt_style(ControlsMode::Pad, &yes, &no) == std::optional<Style>(Style::PlayStation));
}

TEST(prompts_xbox_pad_or_pad_mode_keeps_xbox_prompts) {
  CHECK(!ap::pick_prompt_style(ControlsMode::Auto, &no, &yes).has_value());
  CHECK(!ap::pick_prompt_style(ControlsMode::Pad, &no, &no).has_value());
}

TEST(prompts_no_controller_shows_key_caps) {
  CHECK(ap::pick_prompt_style(ControlsMode::Auto, &no, &no) == std::optional<Style>(Style::KeyCaps));
}

TEST(prompts_mnk_never_asks_about_pads) {
  int asked = 0;
  const auto counting = [&asked] {
    ++asked;
    return true;
  };
  CHECK(ap::pick_prompt_style(ControlsMode::Mnk, counting, counting) == std::optional<Style>(Style::KeyCaps));
  CHECK(asked == 0);
  // Pad mode asks about a PlayStation pad, and with none about no other.
  const auto none = [&asked] {
    ++asked;
    return false;
  };
  CHECK(!ap::pick_prompt_style(ControlsMode::Pad, none, counting).has_value());
  CHECK(asked == 1);
}

TEST(prompts_a_device_path_names_a_playstation_pad_by_its_ids) {
  // USB and Bluetooth forms of a DualSense, a DualShock 4 and its adapter.
  CHECK(ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_0ce6&mi_03#8&1a2b3c&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030})"));
  CHECK(ap::playstation_pad_in_path(R"(\\?\HID#{00001124-0000-1000-8000-00805f9b34fb}_VID&0002054c_PID&0ce6#9&abc&0&0000#{4d1e55b2})"));
  CHECK(ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_09cc#x)"));
  CHECK(ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_05c4#x)"));
  CHECK(ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_0ba0#x)"));
  CHECK(ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_0df2#x)"));
  // Another vendor's pad, another product of the vendor, a path cut short.
  CHECK(!ap::playstation_pad_in_path(R"(\\?\hid#vid_045e&pid_0b13#x)"));
  CHECK(!ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_0268#x)"));
  CHECK(!ap::playstation_pad_in_path(R"(\\?\hid#vid_054c&pid_0c)"));
  CHECK(!ap::playstation_pad_in_path(""));
}

// ---- bound_keys_of ----

// Upstream ebc98d2b: a mouse button on a move key is that key's in the
// prompts, not its default pad button's.
TEST(prompts_a_mouse_button_on_a_move_key_is_only_that_keys) {
  const Bound bound = controls::bound_keys_of(controls::build(controls::parse_ini("move_up = W, Mouse4\n")));
  CHECK(!std::ranges::contains(keys_of(bound, PadControl::LeftShoulder), u8{0x05}));
  CHECK((keys_of(bound, PadControl::LeftStickUp) == Keys{'W', 0x05}));
}

TEST(prompts_get_the_keys_that_drive_each_control) {
  // The built-in layout (a file that names no key).
  const Bound bound = controls::bound_keys_of(controls::build(controls::Entries{}));
  // The prompts named the stand-in pad's keys (Y, X, C, F, ...) while mouse
  // and keyboard reads these.
  CHECK((keys_of(bound, PadControl::Y) == Keys{'F'}));
  CHECK((keys_of(bound, PadControl::X) == Keys{0x20}));
  CHECK((keys_of(bound, PadControl::A) == Keys{0x10, 0x0D}));
  // (The Rust's test builds its bindings by hand, without the weapon keys: there `4` is not among these.)
  CHECK((keys_of(bound, PadControl::Right) == Keys{'E', 0x27, '4'}));
  CHECK((keys_of(bound, PadControl::LeftStick) == Keys{0x11}));
  CHECK((keys_of(bound, PadControl::RightStick) == Keys{'C', 0x04}));
  CHECK((keys_of(bound, PadControl::LeftShoulder) == Keys{0x09, 0x05}));
  CHECK((keys_of(bound, PadControl::RightTrigger) == Keys{0x01, 'X'}));
  CHECK((keys_of(bound, PadControl::LeftTrigger) == Keys{0x02, 'Z'}));
  CHECK((keys_of(bound, PadControl::LeftStickUp) == Keys{'W'}));
  // The mouse is the right stick: no keys, so its prompts stay a stick.
  CHECK(keys_of(bound, PadControl::RightStickUp).empty());
  // Twenty controls, in the order declared, the right stick's four left out.
  REQUIRE(bound.size() == 20);
  for (usize i = 0; i < bound.size(); ++i) CHECK(bound[i].first == pad::ALL_CONTROLS[i]);
}

TEST(prompts_a_key_bound_twice_to_one_control_is_listed_once) {
  controls::Keys cfg = controls::build(controls::Entries{});
  cfg.buttons.emplace_back(u8{'F'}, hle::gameinput::Y);
  cfg.right_trigger = 0x01;
  const Bound bound = controls::bound_keys_of(cfg);
  CHECK((keys_of(bound, PadControl::Y) == Keys{'F'}));
  CHECK((keys_of(bound, PadControl::RightTrigger) == Keys{0x01}));
  // An unbound trigger key (0) is not a key.
  cfg.left_trigger = 0;
  CHECK((keys_of(controls::bound_keys_of(cfg), PadControl::LeftTrigger) == Keys{0x02}));
}

TEST(prompts_directional_controls_show_their_comma_separated_alternatives) {
  const controls::Entries custom = controls::parse_ini(
      "move_up = W, Up, W\nmove_down = S, Down\nmove_left = A, Left\nmove_right = D, Right\n");
  const Bound bound = controls::bound_keys_of(controls::build(custom));
  CHECK((keys_of(bound, PadControl::LeftStickUp) == Keys{'W', 0x26}));
  CHECK((keys_of(bound, PadControl::LeftStickDown) == Keys{'S', 0x28}));
  CHECK((keys_of(bound, PadControl::LeftStickLeft) == Keys{'A', 0x25}));
  CHECK((keys_of(bound, PadControl::LeftStickRight) == Keys{'D', 0x27}));
}

TEST(prompts_side_buttons_bound_to_a_drag_do_not_show_in_prompts) {
  controls::Entries classic;
  for (const auto& [key, value] : controls::classic_preset()) classic[std::string(key)] = std::string(value);
  const Bound bound = controls::bound_keys_of(controls::build(classic));
  CHECK(!has(keys_of(bound, PadControl::LeftShoulder), 0x05));
  CHECK(!has(keys_of(bound, PadControl::RightShoulder), 0x06));
  // The built-in layout: the side buttons are still LB and RB.
  const Bound modern = controls::bound_keys_of(controls::build(controls::Entries{}));
  CHECK(has(keys_of(modern, PadControl::LeftShoulder), 0x05));
  CHECK(has(keys_of(modern, PadControl::RightShoulder), 0x06));
}

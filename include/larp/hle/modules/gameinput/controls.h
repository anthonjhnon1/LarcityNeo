// `controls.ini`: the mouse and keyboard file of the released Rust build
// (larp-hle modules/gameinput/mouse.rs at 06c7b857), read the way that build
// reads it. This is the settings half of that file's port; the engine half
// (capture, the window's messages, the pad the keys and mouse make) is
// gameinput/mouse.h, which holds what `resolve` gives.
//
// Ported: where the file is looked for, its encoding (UTF-16 by its byte
// order mark, else UTF-8 with any other byte replaced), its `key = value`
// lines, the key names, every binding key with its aliases and built-in
// default, the Classic PC preset and how a file's profile is told, and the
// options `sensitivity`, `invert_y`, `wheel_invert`, `enabled`,
// `keyboard_driving`, `vehicle_auto_center`, `lmb_melee`, `ads_sensitivity`,
// `walk_scale`, `flight_mouse` and `stick_drag_range` with their environment
// variables.
//
// Read, held and acted on by the engine, but without effect until the seat
// and weapon reads of larp-hle vehicle.rs are ported (larp/hle/vehicle.h is
// their stand-in; `not_applied` names them in the log): keyboard driving
// (gas and brake on the move keys, handbrake, horn, radio, headlights), the
// pilot-seat flight keys and `flight_mouse`, `lmb_melee`, `ads_sensitivity`
// and `vehicle_auto_center`.
//
// Not ported: writing the file (the released build saves a filled-in
// profile and the options its menu's Controls tab and the `[` / `]` keys
// change: `upsert_ini_key`, `save_atomic`, `mutate_and_save`, `set_*`,
// `rebind_control`, `clear_control`, `import_controls`, `set_profile`,
// `reset_defaults`; the menu is not ported).
#pragma once

#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/vehicle.h"

namespace larp::hle::gameinput::controls {

/// A `controls.ini`'s bytes as UTF-8 text: UTF-16 by its byte order mark (LE
/// or BE), else UTF-8 with any byte that is not replaced by U+FFFD. The keys
/// and values are ASCII, so no binding is lost to the encoding. The settings
/// file is decoded the same way.
[[nodiscard]] std::string decode(std::span<const u8> bytes);

/// The file's entries: key (lower case) to value, both trimmed; the last
/// line of a key counts. `;` and `#` start a comment, `[section]` lines and
/// lines without a key or a value are skipped.
using Entries = std::map<std::string, std::string, std::less<>>;
[[nodiscard]] Entries parse_ini(std::string_view text);

/// A key's or mouse button's virtual key by its name in the file (trimmed,
/// any case): a letter or digit, `0x..`, MOUSE1..MOUSE5 (LMB, RMB, MMB,
/// XBUTTON1, XBUTTON2), SPACE, SHIFT, CTRL, ALT and their sides, the arrows,
/// F1..F12, the numpad and the punctuation keys.
[[nodiscard]] std::optional<u8> parse_vk(std::string_view name);

/// The name `parse_vk` reads back, as the log shows a key.
[[nodiscard]] std::string vk_name(u8 vk);

/// The keys that fly an aircraft from the pilot's seat (`flight_*`).
struct FlightBinds {
  std::vector<u8> throttle_up, throttle_down, yaw_left, yaw_right, pitch_down, pitch_up, roll_left, roll_right,
      fire, gear;

  /// Any flight key is bound: only then is the pilot's seat read and flown.
  [[nodiscard]] bool any() const noexcept;
  /// `vk` is bound to flying.
  [[nodiscard]] bool claims(u8 vk) const noexcept;
  friend bool operator==(const FlightBinds&, const FlightBinds&) = default;
};

/// What the file binds, as the released build holds it.
struct Keys {
  /// (virtual key, pad button bit).
  std::vector<std::pair<u8, u32>> buttons;
  /// Keys or mouse buttons that press LS + RS together (focus).
  std::vector<u8> focus;
  /// 0: unbound.
  u8 left_trigger = 0;
  u8 right_trigger = 0;
  std::vector<u8> move_up, move_down, move_left, move_right;
  u8 handbrake = 0;
  u8 right_stick_mouse = 0;
  std::vector<u8> walk, horn, radio, headlights, left_drag, right_drag;
  FlightBinds flight;

  friend bool operator==(const Keys&, const Keys&) = default;
};

/// The bindings of `entries`, each key at its built-in default where the
/// file does not name it. `walk_env`: `LARP_WALK_KEY`, taken where the file
/// has no `walk`.
[[nodiscard]] Keys build(const Entries& entries, std::optional<std::string_view> walk_env = std::nullopt);

/// A set of bindings: `Modern` is the built-in layout (a file without
/// binding keys set to it), `Classic` the classic PC action-game layout
/// (the default), `Custom` whatever the file says.
enum class Profile : u8 { Modern, Classic, Custom };
[[nodiscard]] std::string_view profile_name(Profile p) noexcept;
[[nodiscard]] std::optional<Profile> parse_profile(std::string_view text);

/// The entries the Classic PC profile sets.
[[nodiscard]] std::span<const std::pair<std::string_view, std::string_view>> classic_preset() noexcept;

/// The file's profile: by its `profile` key where the bindings are that
/// profile's, by the bindings alone without the key; a file with no binding
/// keys is Classic.
[[nodiscard]] Profile infer_profile(const Entries& entries);

/// `infer_profile`, and for Classic the preset's entries put into `entries`
/// (all of them, or only the keys added after the profile first shipped
/// where the file already is that profile).
Profile load_profile(Entries& entries);

/// `LARP_CONTROLS`: `mnk` (kbm, kb, mouse, keyboard), `pad` (controller,
/// gamepad), anything else auto.
enum class Mode : u8 { Auto, Mnk, Pad };
[[nodiscard]] Mode parse_mode(std::string_view text);

/// The environment's part, each as the variable's text if set.
struct Env {
  std::optional<std::string> controls;          // LARP_CONTROLS
  std::optional<std::string> mouse_sens;        // LARP_MOUSE_SENS
  std::optional<std::string> mouse_invert_y;    // LARP_MOUSE_INVERT_Y
  std::optional<std::string> wheel_invert;      // LARP_WHEEL_SCROLL_INVERT
  std::optional<std::string> walk_key;          // LARP_WALK_KEY
  std::optional<std::string> keyboard_driving;  // LARP_KEYBOARD_DRIVING
  std::optional<std::string> vehicle_auto_center;  // LARP_VEHICLE_AUTO_CENTER
  std::optional<std::string> lmb_melee;            // LARP_LMB_MELEE
  std::optional<std::string> ads_sens;             // LARP_ADS_SENS
  std::optional<std::string> walk_scale;           // LARP_WALK_SCALE
  std::optional<std::string> flight_mouse;         // LARP_FLIGHT_MOUSE
  std::optional<std::string> stick_drag_range;     // LARP_STICK_DRAG_RANGE
};

/// Vehicle camera auto-centre (`vehicle_auto_center`): "on" / "auto" / "off"
/// for the log, "1" / "auto" / "0" in the file.
using vehicle::AutoCenterMode;
[[nodiscard]] std::string_view auto_center_name(AutoCenterMode mode) noexcept;
[[nodiscard]] std::string_view auto_center_ini_value(AutoCenterMode mode) noexcept;
/// `auto` | `delay` | `pc`; `0` | `off` | `false` | `no`; `1` | `on` |
/// `true` | `yes` (trimmed, any case).
[[nodiscard]] std::optional<AutoCenterMode> parse_auto_center(std::string_view text);

inline constexpr float DEFAULT_WALK_SCALE = 0.4f;
inline constexpr float DEFAULT_DRAG_RANGE = 400.0f;

/// A file (or none) and the environment, resolved.
struct Controls {
  Keys keys;
  Profile profile = Profile::Classic;
  /// Mouse and keyboard is on (`enabled`, `LARP_CONTROLS`).
  bool enabled = true;
  float sensitivity = 1.0f;
  bool invert_y = false;
  bool wheel_invert = false;
  bool keyboard_driving = false;
  /// `LARP_CONTROLS`.
  Mode mode = Mode::Auto;
  AutoCenterMode vehicle_auto_center = AutoCenterMode::On;
  /// On foot and unarmed, the left mouse button also presses X (melee).
  bool lmb_melee = false;
  /// The look sensitivity's multiplier while aiming a weapon on foot (0.1..2).
  float ads_sensitivity = 1.0f;
  /// The left stick's length while the walk key is held (0.1..0.95).
  float walk_scale = DEFAULT_WALK_SCALE;
  /// In the pilot's seat the mouse flies (pitch and roll on the left stick).
  bool flight_mouse = false;
  /// Mouse counts from the centre to a full stick in a puzzle drag (50..5000).
  float drag_range = DEFAULT_DRAG_RANGE;
  /// What the file asks for that has no effect yet (see the header's note),
  /// by name.
  std::vector<std::string> not_applied;
};
[[nodiscard]] Controls resolve(Entries entries, const Env& env);

/// What `controls.ini` (or, without one, the defaults) and the environment
/// gave this run, read at the first call (gameinput/mouse.h's store);
/// never null. Implemented with the engine (mouse_win.cpp).
[[nodiscard]] const Controls* active();

/// The places a `controls.ini` is looked for, in order: `explicit_path`
/// (`LARP_CONTROLS_INI`), the folder above the executable's, its
/// `data\7952987A`, the executable's folder, the working folder, then the
/// folder of the title's settings file; each place once.
[[nodiscard]] std::vector<Path> candidates(const std::optional<Path>& explicit_path, const std::optional<Path>& exe,
                                           const std::optional<Path>& cwd, const Path& settings);

/// Collapses left/right modifier virtual keys (`LShift`/`RShift`, `LCtrl`/`RCtrl`,
/// `LAlt`/`RAlt`) to their generic side-agnostic forms (`Shift`, `Ctrl`, `Alt`).
[[nodiscard]] u8 normalize_rebind_vk(u8 vk) noexcept;

/// Updates `key = value` inside an INI text in place while preserving comments,
/// sections, line endings, and unrelated lines. Removes duplicate `aliases` so
/// old alias keys cannot shadow a newly edited value.
[[nodiscard]] std::string upsert_ini_key(std::string_view text, std::string_view key,
                                         std::span<const std::string_view> aliases,
                                         std::string_view value);

/// Writes `text` atomically to `path` (creating parent directories, writing to
/// `<stem>.ini.new`, then renaming into place).
[[nodiscard]] std::expected<void, std::string> save_atomic(const Path& path, std::string_view text);

}  // namespace larp::hle::gameinput::controls

// What the released Rust build's package files give this build: the settings
// file with the output size and the renamed keys (larp-hle settings.rs and
// settings/file.rs at 06c7b857) and `controls.ini` (modules/gameinput/
// mouse.rs there). The expectations of the tests marked "as the Rust's" are
// that source's own tests'.
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/core/base.h"
#include "larp/core/flavor.h"
#include "larp/core/log.h"
#include "larp/game/builds.h"
#include "larp/game/settings.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "larp/hle/settings.h"
#include "larp/hle/settings_file.h"

using namespace larp;
namespace controls = larp::hle::gameinput::controls;
namespace gi = larp::hle::gameinput;
namespace settings = larp::hle::settings;
namespace sfile = larp::hle::settings::file;
namespace gs = larp::game::settings;

namespace {

std::span<const u8> bytes_of(std::string_view s) {
  return std::span<const u8>(reinterpret_cast<const u8*>(s.data()), s.size());
}

std::vector<u8> utf16le(std::string_view ascii) {
  std::vector<u8> out = {0xFF, 0xFE};
  for (const char c : ascii) {
    out.push_back(static_cast<u8>(c));
    out.push_back(0);
  }
  return out;
}

u32 bits_of(const std::vector<std::pair<u8, u32>>& buttons, u8 vk) {
  u32 bits = 0;
  for (const auto& [key, bit] : buttons)
    if (key == vk) bits |= bit;
  return bits;
}

// The package's controls.ini as the released build wrote it (Classic PC).
constexpr std::string_view kPackageControls =
    "# Mouse & Keyboard controls for larp (editable live via F10 -> Controls)\n"
    "vehicle_auto_center = 0\n"
    "move_up = W\nmove_down = S\nmove_left = A\nmove_right = D\n"
    "walk = G\nsprint = SPACE\njump = B\ncrouch = SHIFT\nreload = CTRL\n"
    "enter_vehicle = F, E\ninteract = none\nweapon_wheel = TAB\ncover = Q, MOUSE3\n"
    "look_behind = C\nfocus = CAPSLOCK\nconfirm = ENTER\ncancel = BACKSPACE\nview = V, M\n"
    "menu = ESC\npause = P\nmap = none\ndpad_up = UP, T\ndpad_down = DOWN\ndpad_left = LEFT\n"
    "dpad_right = RIGHT\naim_key = Z\nshoot_key = X\nhandbrake = SPACE\nright_stick_mouse = ALT\n"
    "horn = G\nradio_wheel = Q\nheadlights = H\nleft_stick_drag = MOUSE4\nright_stick_drag = R, MOUSE5\n"
    "flight_throttle_up = NUMADD\nflight_throttle_down = NUMSUBTRACT\nflight_yaw_left = Q, NUM7\n"
    "flight_yaw_right = E, NUM9\nflight_pitch_down = W, NUM8\nflight_pitch_up = S, NUM5\n"
    "flight_roll_left = A, NUM4\nflight_roll_right = D, NUM6\nflight_fire = SPACE, NUM0\nflight_gear = G\n"
    "profile = classic\nkeyboard_driving = 1\n";

const gs::Setting* setting(std::string_view key) {
  for (const gs::Setting& s : gs::SETTINGS)
    if (s.key == key) return &s;
  return nullptr;
}

u32 read_field(const u8* block, usize at) {
  u32 v;
  std::memcpy(&v, block + at, 4);
  return v;
}

struct Dir {
  std::filesystem::path path;
  explicit Dir(const char* name)
      : path(std::filesystem::temp_directory_path() / (std::string(name) + std::to_string(GetCurrentProcessId()))) {
    std::filesystem::create_directories(path);
  }
  ~Dir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void write(const std::filesystem::path& path, std::string_view text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void clear_settings_env() {
  for (const gs::Setting& s : gs::SETTINGS)
    if (s.env) _putenv_s(std::string(*s.env).c_str(), "");
  _putenv_s("LARP_NATIVE_OUTPUT", "");
  _putenv_s("LARP_NATIVE_SIZE", "");
}

}  // namespace

// ---- the settings table

TEST(release_settings_table_has_the_released_options) {
  // The AMD flavor has the AMD line's Anti-Lag 2 option too (core/flavor.h), after Reflex.
  CHECK(gs::SETTINGS.size() == (larp::flavor::kAmd ? 104u : 103u));
  {
    const auto antilag = std::ranges::find_if(gs::SETTINGS, [](const gs::Setting& s) { return s.key == "antilag2"; });
    CHECK((antilag != gs::SETTINGS.end()) == larp::flavor::kAmd);
    if (antilag != gs::SETTINGS.end()) {
      CHECK(antilag->env == std::string_view("LARP_ANTILAG2") && antilag->choices.size() == 2);
      CHECK((antilag - 1)->key == "reflex" && antilag->target.layer_default() == std::string_view("off"));
    }
    const auto rate = std::ranges::find_if(gs::SETTINGS, [](const gs::Setting& s) { return s.key == "frame_rate"; });
    CHECK(rate != gs::SETTINGS.end() && rate->choices.size() == (larp::flavor::kAmd ? 5u : 3u));
  }
  CHECK(gs::SETTINGS[0].key == "language");
  CHECK(gs::SETTINGS[1].key == "resolution");
  for (const std::string_view key :
       {"hud_placement", "hud_scale", "exposure", "nvapi_cvv", "first_person", "texture_distance_far_4"})
    CHECK(setting(key) != nullptr);
  // As the Rust's: a renamed key leads to an option, its old key is none.
  for (const gs::RenamedKey& r : gs::RENAMED_KEYS) {
    CHECK(setting(r.key) != nullptr);
    CHECK(setting(r.old_key) == nullptr);
    CHECK(gs::renamed_key(r.old_key) == r.key);
  }
  CHECK(!gs::renamed_key("texture_distance_all").has_value());
  // As the Rust's: a texture distance key spells its label.
  for (const gs::Setting& s : gs::SETTINGS) {
    constexpr std::string_view head = "Texture distance, ";
    if (!s.label.starts_with(head)) continue;
    std::string tail;
    for (const char c : s.label.substr(head.size())) {
      const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
      tail.push_back(alnum ? (c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c) : '_');
    }
    while (!tail.empty() && tail.back() == '_') tail.pop_back();
    while (!tail.empty() && tail.front() == '_') tail.erase(0, 1);
    CHECK(s.key == "texture_distance_" + tail);
  }
  const game::KnownBuild* build =
      game::identify("B99F876B74D4A77F03AF5F878223B27BD647B5C35A79D5DECD9F716504239E93");
  REQUIRE(build != nullptr);
  CHECK(build->label == "Xbox Series master");
}

// ---- the settings file (as the Rust's tests of settings/file.rs)

TEST(release_settings_file_byte_order_mark) {
  const sfile::File file = sfile::File::parse("\xEF\xBB\xBFupscaler = fsr ; comment\n[picture]\nreflex = on\n");
  const auto entries = file.entries();
  REQUIRE(entries.size() == 2);
  CHECK(entries[0].key == "upscaler" && entries[0].value == "fsr");
  CHECK(entries[1].key == "reflex" && entries[1].value == "on");
  CHECK(file.strays().empty());
  CHECK(sfile::File::parse("\xEF\xBB\xBF; The settings\n[picture]\n").strays().empty());
}

TEST(release_settings_file_old_key_read_and_saved_as_current) {
  sfile::File file = sfile::File::parse("[untested]\ntex_lod_scale_buildings = 0.75 ; mine\nlod_scale = 2\n");
  {
    const auto entries = file.entries();
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].key == "texture_distance_buildings" && entries[0].value == "0.75");
    CHECK(entries[1].key == "object_detail_distance" && entries[1].value == "2");
  }
  file.set("texture_distance_buildings", "1", gs::Page::Untested);
  CHECK(file.text() == "[untested]\ntexture_distance_buildings = 1 ; mine\nobject_detail_distance = 2\n");
}

TEST(release_settings_file_changed_value_keeps_its_comment) {
  sfile::File file =
      sfile::File::parse("[picture]\nupscaler = fsr ; best on my card\nreflex = on # boost stutters\nsharpening = 0.5\n");
  file.set("upscaler", "dlss", gs::Page::Picture);
  file.set("reflex", "off", gs::Page::Picture);
  file.set("sharpening", "0.2", gs::Page::Picture);
  CHECK(file.text() ==
        "[picture]\nupscaler = dlss ; best on my card\nreflex = off # boost stutters\nsharpening = 0.2\n");
  const auto entries = file.entries();
  REQUIRE(entries.size() == 3);
  CHECK(entries[0].value == "dlss" && entries[1].value == "off" && entries[2].value == "0.2");
}

TEST(release_settings_layer_keys) {
  // As the Rust's: a layer key is read as written whatever its section; the
  // last line counts; a missing key is none.
  CHECK(settings::layer_value_in(
            "[picture]\nresolution = default\n\n[layer]\npipeline_cache_dir = D:\\larp cache\\pipelines ; mine\n",
            "pipeline_cache_dir") == std::string("D:\\larp cache\\pipelines"));
  CHECK(settings::layer_value_in("pipeline_cache_dir = D:\\a\npipeline_cache_dir = default\n",
                                 "pipeline_cache_dir") == std::string("default"));
  CHECK(!settings::layer_value_in("[picture]\n", "pipeline_cache_dir").has_value());
  const std::string text = sfile::default_text();
  for (const std::string_view key : settings::LAYER_KEYS) {
    CHECK(setting(key) == nullptr);
    CHECK(settings::layer_value_in(text, key) == std::string("default"));
  }
  // A file that is not UTF-8 is read: UTF-16, a code page's byte in a
  // comment; a value with such a byte is taken as not written.
  const Dir dir("larp_layer_keys_");
  const std::filesystem::path path = dir.path / "settings.ini";
  {
    const std::vector<u8> b = utf16le("keep_graphics_pipelines = 0\r\npipeline_cache_dir = D:\\cache\r\n");
    write(path, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
  }
  CHECK(settings::layer_value(path, "keep_graphics_pipelines") == std::string("0"));
  CHECK(settings::layer_value(path, "pipeline_cache_dir") == std::string("D:\\cache"));
  write(path, "; r\xE9glages\npipeline_cache_dir = D:\\cache\n");
  CHECK(settings::layer_value(path, "pipeline_cache_dir") == std::string("D:\\cache"));
  write(path, "pipeline_cache_dir = D:\\cach\xE9\n");
  CHECK(!settings::layer_value(path, "pipeline_cache_dir").has_value());
}

// ---- the settings file into the title's block

TEST(release_settings_resolution_comes_from_the_file) {
  const gs::Setting* resolution = setting("resolution");
  const gs::Setting* detail = setting("object_detail_distance");
  REQUIRE(resolution != nullptr && detail != nullptr);
  clear_settings_env();
  const Dir dir("larp_release_settings_");
  const std::filesystem::path path = dir.path / "settings.ini";
  // As the package's file has them: the size and the switch appended to the
  // picture section, an old key in the untested one, a layer key, and a
  // byte order mark in front.
  write(path,
        "\xEF\xBB\xBF; settings\n[picture]\nupscaler = dlss\nresolution = 2560x1440\nfirst_person = off\n"
        "exposure = +0.5\n[untested]\nlod_scale = 2\n[layer]\nkeep_graphics_pipelines = default\n");
  settings::detail::reset_for_test();
  settings::set_layer({});
  settings::load(path);
  REQUIRE(settings::output_size().has_value());
  CHECK(settings::output_size()->first == 2560 && settings::output_size()->second == 1440);

  std::vector<u8> block(gs::BLOCK_SIZE, 0);
  const u32 w = 3840, h = 2160;
  std::memcpy(block.data() + resolution->target.width_at, &w, 4);
  std::memcpy(block.data() + resolution->target.height_at, &h, 4);
  settings::applying(block.data());
  CHECK(read_field(block.data(), resolution->target.width_at) == 2560);
  CHECK(read_field(block.data(), resolution->target.height_at) == 1440);
  // Below 4K the title's UI plane is on, at 4K.
  CHECK(block[0x638] == 1 && read_field(block.data(), 0x63C) == 3840 && read_field(block.data(), 0x640) == 2160);
  float scale = 0.0f;
  std::memcpy(&scale, block.data() + detail->target.at, 4);
  CHECK(scale == 2.0f);

  // The shorthand, and the environment over the file (its older names too).
  write(path, "[picture]\nresolution = 1080p\n");
  settings::detail::reset_for_test();
  settings::load(path);
  REQUIRE(settings::output_size().has_value());
  CHECK(settings::output_size()->first == 1920 && settings::output_size()->second == 1080);
  _putenv_s("LARP_RESOLUTION", "720p");
  settings::detail::reset_for_test();
  settings::load(path);
  REQUIRE(settings::output_size().has_value());
  CHECK(settings::output_size()->first == 1280 && settings::output_size()->second == 720);
  _putenv_s("LARP_NATIVE_OUTPUT", "3440x1440");
  settings::detail::reset_for_test();
  settings::load(path);
  REQUIRE(settings::output_size().has_value());
  CHECK(settings::output_size()->first == 3440 && settings::output_size()->second == 1440);
  clear_settings_env();

  // `default` leaves the title's own size.
  write(path, "[picture]\nresolution = default\n");
  settings::detail::reset_for_test();
  settings::load(path);
  CHECK(!settings::output_size().has_value());
  settings::detail::reset_for_test();
}

// ---- controls.ini

// settings.rs `the_lod_hold_corrects_only_a_differing_value_and_says_it_sixteen_times`,
// `legacy_ui_size_only_uses_active_virtual_hud`.
TEST(release_settings_lod_hold_and_legacy_ui_size) {
  const auto bits = [](f32 v) {
    u32 b = 0;
    std::memcpy(&b, &v, 4);
    return b;
  };
  u32 cell = bits(1.0f);
  const uptr at = reinterpret_cast<uptr>(&cell);
  // The title's LOD start-up stored 1.0: the asked 2.0 goes back, once.
  CHECK(settings::detail::lod_hold(bits(2.0f), at) == bits(1.0f));
  CHECK(cell == bits(2.0f));
  // Already the asked value; nothing asked for; no global installed yet.
  CHECK(!settings::detail::lod_hold(bits(2.0f), at).has_value());
  CHECK(!settings::detail::lod_hold(0, at).has_value() && cell == bits(2.0f));
  CHECK(!settings::detail::lod_hold(bits(2.0f), 0).has_value());
  std::atomic<u8> said{0};
  for (int i = 0; i < 16; ++i) CHECK(settings::detail::lod_say(said));
  CHECK(!settings::detail::lod_say(said) && said.load() == 16);

  // Through the calls the hooks make: the frame's ask holds the scale.
  settings::detail::reset_for_test();
  cell = bits(0.0f);
  settings::lod_scale_at(at);
  settings::lod_scale_once();
  CHECK(cell == bits(0.0f));  // nothing asked
  settings::detail::lod_want(1.5);
  settings::asking(0);
  CHECK(cell == bits(1.5f));
  CHECK(!settings::live());
  settings::detail::reset_for_test();

  // Upstream 68ea643b: the hold follows `object_detail_distance` (the key
  // since the rename from `lod_scale`) through the title's apply.
  {
    const gs::Setting* detail = setting("object_detail_distance");
    REQUIRE(detail != nullptr);
    clear_settings_env();
    const Dir dir("larp_release_lod_");
    const std::filesystem::path path = dir.path / "settings.ini";
    write(path, "[untested]\nobject_detail_distance = 0.5\n");
    settings::detail::reset_for_test();
    settings::set_layer({});
    settings::load(path);
    std::vector<u8> block(gs::BLOCK_SIZE, 0);
    settings::applying(block.data());
    cell = bits(1.0f);
    settings::lod_scale_at(at);
    settings::asking(0);
    CHECK(cell == bits(0.5f));
    settings::detail::reset_for_test();
  }

  CHECK(settings::detail::legacy_ui_size(std::nullopt) == (std::pair<u32, u32>{3840, 2160}));
  CHECK(settings::detail::legacy_ui_size(std::pair<u32, u32>{5120, 2160}) == (std::pair<u32, u32>{5120, 2160}));
}

TEST(release_controls_text_and_key_names) {
  // As the Rust's decode: UTF-16 by its mark, other bytes replaced.
  const std::vector<u8> wide = utf16le("sprint = Q\r\n");
  CHECK(controls::decode(wide) == "sprint = Q\r\n");
  const std::vector<u8> big = {0xFE, 0xFF, 0x00, 'a', 0x00, '='};
  CHECK(controls::decode(big) == "a=");
  CHECK(controls::decode(bytes_of("; caf\xE9\nwalk = G\n")) == "; caf\xEF\xBF\xBD\nwalk = G\n");
  CHECK(controls::decode(bytes_of("; caf\xC3\xA9\n")) == "; caf\xC3\xA9\n");

  const controls::Entries e =
      controls::parse_ini("\xEF\xBB\xBF[keys]\n Sprint = Space ; comment\nJUMP=b#x\nempty =\n= v\nwalk = G\nwalk = H\n");
  CHECK(e.size() == 3);
  CHECK(e.at("sprint") == "Space" && e.at("jump") == "b" && e.at("walk") == "H");

  using controls::parse_vk;
  CHECK(parse_vk("w") == u8{'W'} && parse_vk(" 7 ") == u8{'7'});
  CHECK(parse_vk("MOUSE3") == u8{0x04} && parse_vk("xbutton2") == u8{0x06} && parse_vk("LMB") == u8{0x01});
  CHECK(parse_vk("CapsLock") == u8{0x14} && parse_vk("NUMADD") == u8{0x6B} && parse_vk("num7") == u8{0x67});
  CHECK(parse_vk("SHIFT") == u8{0x10} && parse_vk("RCtrl") == u8{0xA3} && parse_vk("0x41") == u8{0x41});
  CHECK(parse_vk("F12") == u8{0x7B} && parse_vk("backslash") == u8{0xDC} && parse_vk("`") == u8{0xC0});
  CHECK(!parse_vk("nope").has_value() && !parse_vk("").has_value() && !parse_vk("0x1FF").has_value());
  for (unsigned vk = 1; vk < 256; ++vk) {
    // Every name the log shows reads back as its key.
    CHECK(parse_vk(controls::vk_name(static_cast<u8>(vk))) == static_cast<u8>(vk));
  }
}

TEST(release_controls_built_in_defaults) {
  const controls::Keys k = controls::build({});
  CHECK(bits_of(k.buttons, 0x1B) == gi::MENU && bits_of(k.buttons, 'P') == gi::MENU);
  CHECK(bits_of(k.buttons, 'V') == gi::VIEW && bits_of(k.buttons, 'M') == gi::MENU);
  CHECK(bits_of(k.buttons, 0x10) == gi::A && bits_of(k.buttons, 0x0D) == gi::A);
  CHECK(bits_of(k.buttons, 0x20) == gi::X && bits_of(k.buttons, 'R') == gi::B && bits_of(k.buttons, 0x08) == gi::B);
  CHECK(bits_of(k.buttons, 'F') == gi::Y && bits_of(k.buttons, 'E') == gi::RIGHT);
  CHECK(bits_of(k.buttons, 0x09) == gi::LEFT_SHOULDER && bits_of(k.buttons, 'Q') == gi::RIGHT_SHOULDER);
  CHECK(bits_of(k.buttons, 0x11) == gi::LEFT_STICK && bits_of(k.buttons, 'C') == gi::RIGHT_STICK);
  CHECK(bits_of(k.buttons, '1') == gi::UP && bits_of(k.buttons, '4') == gi::RIGHT);
  CHECK(k.buttons.size() == 23);
  CHECK(k.focus == std::vector<u8>{0x14});
  CHECK(k.left_trigger == 'Z' && k.right_trigger == 'X' && k.handbrake == 0x20 && k.right_stick_mouse == 0x12);
  CHECK(k.move_up == std::vector<u8>{'W'} && k.move_left == std::vector<u8>{'A'});
  CHECK(k.walk.empty() && k.horn.empty() && k.left_drag.empty() && !k.flight.any());

  // `none` unbinds, a list binds each key, an alias is read, a value that
  // does not read leaves the default, `LARP_WALK_KEY` where no `walk` is.
  controls::Entries e;
  e["interact"] = "none";
  e["cover"] = "Q, MOUSE3";
  e["a"] = "Enter";
  e["jump"] = "nokey";
  e["aim_key"] = "unbound";
  e["move_up"] = "W, UP, W";
  const controls::Keys c = controls::build(e, "G, H");
  CHECK(bits_of(c.buttons, 'E') == 0);
  CHECK(bits_of(c.buttons, 0x04) == gi::RIGHT_SHOULDER && bits_of(c.buttons, 'Q') == gi::RIGHT_SHOULDER);
  CHECK(bits_of(c.buttons, 0x0D) == gi::A && bits_of(c.buttons, 0x10) == 0);
  CHECK(bits_of(c.buttons, 0x20) == gi::X);
  CHECK(c.left_trigger == 0);
  CHECK((c.move_up == std::vector<u8>{'W', 0x26}));
  CHECK((c.walk == std::vector<u8>{'G', 'H'}));
}

TEST(release_controls_profiles) {
  using controls::Profile;
  CHECK(controls::parse_profile(" Classic ") == Profile::Classic);
  CHECK(controls::parse_profile("default") == Profile::Modern && !controls::parse_profile("x").has_value());
  // A file with no binding keys is the Classic PC profile; so is no file.
  CHECK(controls::infer_profile({}) == Profile::Classic);
  controls::Entries options;
  options["sensitivity"] = "1.5";
  CHECK(controls::infer_profile(options) == Profile::Classic);
  // The package's file is the preset, key for key.
  controls::Entries package = controls::parse_ini(kPackageControls);
  CHECK(package.size() == 47);
  CHECK(controls::infer_profile(package) == Profile::Classic);
  controls::Entries preset;
  for (const auto& [k, v] : controls::classic_preset()) preset[std::string(k)] = std::string(v);
  CHECK(controls::build(package) == controls::build(preset));
  // A Classic file from before the puzzle and flight keys is still Classic,
  // and gets them.
  controls::Entries older = preset;
  for (const std::string_view key : {"left_stick_drag", "right_stick_drag", "flight_fire", "flight_gear"})
    older.erase(std::string(key));
  older["profile"] = "classic";
  CHECK(controls::load_profile(older) == Profile::Classic);
  CHECK(older.at("right_stick_drag") == "R, MOUSE5" && older.at("flight_gear") == "G");
  // One key changed by hand: Custom, whatever the file calls itself.
  controls::Entries edited = preset;
  edited["jump"] = "J";
  CHECK(controls::infer_profile(edited) == Profile::Custom);
  edited["profile"] = "classic";
  CHECK(controls::infer_profile(edited) == Profile::Custom);
  // `profile = modern` over the built-in keys alone.
  controls::Entries modern;
  modern["profile"] = "modern";
  modern["sprint"] = "SHIFT";
  CHECK(controls::infer_profile(modern) == Profile::Modern);
  controls::Entries custom;
  custom["profile"] = "custom";
  CHECK(controls::infer_profile(custom) == Profile::Custom);
}

TEST(release_controls_into_the_pad) {
  using controls::Mode;
  CHECK(controls::parse_mode(" MnK ") == Mode::Mnk && controls::parse_mode("gamepad") == Mode::Pad);
  CHECK(controls::parse_mode("") == Mode::Auto && controls::parse_mode("auto") == Mode::Auto);

  // The package's file, with no variable set.
  const controls::Controls c = controls::resolve(controls::parse_ini(kPackageControls), {});
  CHECK(c.enabled && c.profile == controls::Profile::Classic && c.keyboard_driving);
  CHECK(c.sensitivity == 1.0f && !c.invert_y && !c.wheel_invert);
  CHECK(c.keys.buttons.size() == 25);
  // What has no effect yet (the seat and weapon reads are not ported) is
  // named, not dropped silently; what the engine does is not.
  CHECK(!c.not_applied.empty());
  const auto named = [&](std::string_view what) {
    return std::any_of(c.not_applied.begin(), c.not_applied.end(),
                       [&](const std::string& n) { return n.starts_with(what); });
  };
  CHECK(named("keyboard_driving") && named("flight_") && named("vehicle_auto_center"));
  CHECK(!named("walk") && !named("right_stick_drag") && !named("left_stick_drag") && !named("focus"));
  CHECK(c.vehicle_auto_center == controls::AutoCenterMode::Off);
  CHECK(c.mode == Mode::Auto && !c.lmb_melee && c.ads_sensitivity == 1.0f && !c.flight_mouse);
  CHECK(c.walk_scale == controls::DEFAULT_WALK_SCALE && c.drag_range == controls::DEFAULT_DRAG_RANGE);

  const controls::Keys& b = c.keys;
  // Classic: Space A, B X, Shift the left stick's click, Ctrl B, F and E Y,
  // Tab LB, Q and the middle button RB, C RS, Caps Lock both clicks.
  CHECK(bits_of(b.buttons, 0x20) == gi::A && bits_of(b.buttons, 'B') == gi::X);
  CHECK(bits_of(b.buttons, 0x10) == gi::LEFT_STICK && bits_of(b.buttons, 0x11) == gi::B);
  CHECK(bits_of(b.buttons, 'F') == gi::Y && bits_of(b.buttons, 'E') == gi::Y);
  CHECK(bits_of(b.buttons, 0x09) == gi::LEFT_SHOULDER);
  CHECK(bits_of(b.buttons, 'Q') == gi::RIGHT_SHOULDER && bits_of(b.buttons, 0x04) == gi::RIGHT_SHOULDER);
  CHECK(bits_of(b.buttons, 'C') == gi::RIGHT_STICK);
  CHECK(b.focus == std::vector<u8>{0x14});
  CHECK(bits_of(b.buttons, 0x0D) == gi::A && bits_of(b.buttons, 0x08) == gi::B);
  CHECK(bits_of(b.buttons, 0x1B) == gi::MENU && bits_of(b.buttons, 'V') == gi::VIEW);
  CHECK(bits_of(b.buttons, 'T') == gi::UP && bits_of(b.buttons, 0x26) == gi::UP);
  // The side buttons are the puzzle drag's in this profile: not LB and RB.
  CHECK(bits_of(b.buttons, 0x05) == 0 && bits_of(b.buttons, 0x06) == 0);
  CHECK(!b.left_drag.empty() && !b.right_drag.empty());
  // Triggers: Z aims, X shoots (the mouse buttons are theirs by the engine).
  CHECK(b.left_trigger == 'Z' && b.right_trigger == 'X');
  CHECK(b.move_left == std::vector<u8>{'A'} && b.move_right == std::vector<u8>{'D'});
  CHECK(b.move_down == std::vector<u8>{'S'} && b.move_up == std::vector<u8>{'W'});

  // The pad those bindings make in the engine (gameinput/mouse.h), on foot:
  // W held with Shift and the left mouse button; the side buttons do not
  // press the shoulders, Caps Lock clicks both sticks.
  namespace md = gi::mouse::detail;
  const gi::KeyState keys[] = {gi::KeyState{.scan_code = 0, .code_point = 0, .virtual_key = 'W', .dead_key = false},
                               gi::KeyState{.scan_code = 0, .code_point = 0, .virtual_key = 0xA0, .dead_key = false}};
  CHECK(md::eval_buttons(b, keys, md::BUTTON_LEFT, false, false, false) == gi::LEFT_STICK);
  CHECK(md::trigger_for_seat(keys, md::BUTTON_LEFT, b.right_trigger, md::BUTTON_LEFT, 0x01, false, b.flight) == 1.0f);
  CHECK(md::trigger_for_seat(keys, md::BUTTON_LEFT, b.left_trigger, md::BUTTON_RIGHT, 0x02, false, b.flight) == 0.0f);
  CHECK(md::eval_buttons(b, {}, md::BUTTON_X1 | md::BUTTON_X2, false, false, false) == 0);
  const gi::KeyState caps[] = {gi::KeyState{.scan_code = 0, .code_point = 0, .virtual_key = 0x14, .dead_key = false}};
  CHECK(md::eval_buttons(b, caps, 0, false, false, false) == (gi::LEFT_STICK | gi::RIGHT_STICK));

  // The file's options and the environment's; the file wins.
  controls::Env env;
  env.mouse_sens = "2.0";
  env.mouse_invert_y = "1";
  controls::Entries e;
  e["sensitivity"] = "0.5";
  e["wheel_invert"] = "on";
  e["shoot_key"] = "MOUSE2";
  const controls::Controls o = controls::resolve(e, env);
  CHECK(o.sensitivity == 0.5f && o.invert_y && o.wheel_invert && o.profile == controls::Profile::Custom);
  // A trigger on a mouse button frees its own hard button.
  CHECK(o.keys.right_trigger == 0x02);
  CHECK(gi::mouse::detail::trigger_for_seat({}, gi::mouse::detail::BUTTON_LEFT, o.keys.right_trigger,
                                            gi::mouse::detail::BUTTON_LEFT, 0x01, false, o.keys.flight) == 0.0f);
  // The release's other options, from the file or the environment, clamped.
  controls::Env more;
  more.lmb_melee = "1";
  more.ads_sens = "5";
  more.walk_scale = "0.01";
  more.flight_mouse = " on ";
  more.stick_drag_range = "10";
  more.vehicle_auto_center = "off";
  more.controls = "pad";
  const controls::Controls m = controls::resolve({}, more);
  CHECK(m.lmb_melee && m.ads_sensitivity == 2.0f && m.walk_scale == 0.1f && m.flight_mouse);
  CHECK(m.drag_range == 50.0f && m.vehicle_auto_center == controls::AutoCenterMode::Off);
  CHECK(m.mode == Mode::Pad && !m.enabled);
  controls::Entries f;
  f["ads_sensitivity"] = "0.5";
  f["walk_scale"] = "0.6";
  f["stick_drag_range"] = "800";
  f["vehicle_auto_center"] = "auto";
  f["lmb_melee"] = "0";
  const controls::Controls fm = controls::resolve(f, more);
  CHECK(fm.ads_sensitivity == 0.5f && fm.walk_scale == 0.6f && fm.drag_range == 800.0f && !fm.lmb_melee);
  CHECK(fm.vehicle_auto_center == controls::AutoCenterMode::Auto);
  CHECK(controls::parse_auto_center(" PC ") == controls::AutoCenterMode::Auto &&
        controls::parse_auto_center("no") == controls::AutoCenterMode::Off &&
        controls::parse_auto_center("yes") == controls::AutoCenterMode::On && !controls::parse_auto_center("maybe"));
  CHECK(controls::auto_center_name(controls::AutoCenterMode::Auto) == "auto" &&
        controls::auto_center_ini_value(controls::AutoCenterMode::Off) == "0");
  // Nothing claims the side buttons: LB and RB, the middle one RS.
  CHECK(gi::mouse::detail::eval_buttons(o.keys, {}, gi::mouse::detail::BUTTON_X1, false, false, false) ==
        gi::LEFT_SHOULDER);
  CHECK(gi::mouse::detail::eval_buttons(o.keys, {}, gi::mouse::detail::BUTTON_X2, false, false, false) ==
        gi::RIGHT_SHOULDER);
  CHECK(gi::mouse::detail::eval_buttons(o.keys, {}, gi::mouse::detail::BUTTON_MIDDLE, false, false, false) ==
        gi::RIGHT_STICK);

  // Off: `enabled = 0`, or the pad asked for; `mnk` asked for wins over the file.
  controls::Entries off;
  off["enabled"] = "0";
  CHECK(!controls::resolve(off, {}).enabled);
  controls::Env pad_env;
  pad_env.controls = "pad";
  CHECK(!controls::resolve({}, pad_env).enabled);
  controls::Env mnk_env;
  mnk_env.controls = "mnk";
  CHECK(controls::resolve(off, mnk_env).enabled);
}

TEST(release_controls_places) {
  const Path settings = Path(L"D:\\Larp\\data\\7952987A\\settings.ini");
  const auto places = controls::candidates(Path(L"E:\\mine.ini"), Path(L"D:\\Larp\\bin\\larp.exe"),
                                           Path(L"d:/larp"), settings);
  REQUIRE(places.size() == 4);
  CHECK(places[0] == Path(L"E:\\mine.ini"));
  CHECK(places[1] == Path(L"D:\\Larp\\controls.ini"));
  CHECK(places[2] == Path(L"D:\\Larp\\data\\7952987A\\controls.ini"));
  CHECK(places[3] == Path(L"D:\\Larp\\bin\\controls.ini"));
  // The working folder and the settings folder were named already.
  const auto bare = controls::candidates(std::nullopt, std::nullopt, std::nullopt, settings);
  REQUIRE(bare.size() == 1);
  CHECK(bare[0] == Path(L"D:\\Larp\\data\\7952987A\\controls.ini"));
}

// ---- the log's line

TEST(release_log_line_layout) {
  const Path dir = check::work_dir();
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const Path p = dir / "layout.log";
  std::filesystem::remove(p, ec);
  log_init({.file = p, .cap = Level::Info, .json = false, .echo_stderr = false});
  LARP_LOG(Info, "larp_gpu::host", "host device: selected", log_arg("vram_mb", 8017));
  log_text(Level::Warn, "larp_hle::settings", "settings: a line");
  log_flush();
  log_shutdown();
  std::ifstream in(p, std::ios::binary);
  std::string a, b;
  std::getline(in, a);
  std::getline(in, b);
  // The two calls reach the file by different ways; their order is not fixed.
  if (a.find(" WARN ") != std::string::npos) std::swap(a, b);
  // `2026-12-08T15:57:36.383854Z  INFO larp_gpu::host: message key=value`,
  // as the Rust's (tracing-subscriber's) line without its colours.
  const auto stamped = [](const std::string& line) {
    if (line.size() < 28) return false;
    const std::string_view shape = "dddd-dd-ddTdd:dd:dd.ddddddZ ";
    for (usize i = 0; i < shape.size(); ++i) {
      const char c = line[i];
      if (shape[i] == 'd' ? !(c >= '0' && c <= '9') : c != shape[i]) return false;
    }
    return true;
  };
  CHECK(stamped(a) && stamped(b));
  CHECK(a.substr(28) == " INFO larp_gpu::host: host device: selected vram_mb=8017");
  CHECK(b.substr(28) == " WARN larp_hle::settings: settings: a line");
  CHECK(a.find('[') == std::string::npos);
}

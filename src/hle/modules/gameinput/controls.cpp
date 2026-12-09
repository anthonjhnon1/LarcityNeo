// `controls.ini` as the released Rust build reads it (port of the reading
// half of larp-hle modules/gameinput/mouse.rs at 06c7b857; see the header).
#include "larp/hle/modules/gameinput/controls.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>

namespace larp::hle::gameinput::controls {

namespace {

constexpr bool is_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

constexpr char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
constexpr char upper(char c) noexcept { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

bool ieq(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i)
    if (lower(a[i]) != lower(b[i])) return false;
  return true;
}

std::string lowered(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = lower(c);
  return out;
}

constexpr std::string_view BOM = "\xEF\xBB\xBF";

std::string_view without_boms(std::string_view s) noexcept {
  while (s.starts_with(BOM)) s.remove_prefix(BOM.size());
  return s;
}

void push_utf8(std::string& out, u32 cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::string from_utf16(std::span<const u8> rest, bool little) {
  std::string out;
  out.reserve(rest.size() / 2);
  const auto word = [&](usize i) -> u32 {
    return little ? static_cast<u32>(rest[i] | (rest[i + 1] << 8)) : static_cast<u32>((rest[i] << 8) | rest[i + 1]);
  };
  const usize n = rest.size() & ~usize{1};
  for (usize i = 0; i < n; i += 2) {
    const u32 w = word(i);
    if (w >= 0xD800 && w <= 0xDBFF) {
      if (i + 4 <= n) {
        const u32 low = word(i + 2);
        if (low >= 0xDC00 && low <= 0xDFFF) {
          push_utf8(out, 0x10000 + ((w - 0xD800) << 10) + (low - 0xDC00));
          i += 2;
          continue;
        }
      }
      push_utf8(out, 0xFFFD);
    } else if (w >= 0xDC00 && w <= 0xDFFF) {
      push_utf8(out, 0xFFFD);
    } else {
      push_utf8(out, w);
    }
  }
  return out;
}

// The length of the well-formed UTF-8 sequence at `s[i]`; 0 if it is none.
usize utf8_len(std::span<const u8> s, usize i) noexcept {
  const u8 c = s[i];
  if (c < 0x80) return 1;
  usize len = 0;
  u32 cp = 0;
  if ((c & 0xE0) == 0xC0) {
    len = 2;
    cp = c & 0x1Fu;
  } else if ((c & 0xF0) == 0xE0) {
    len = 3;
    cp = c & 0x0Fu;
  } else if ((c & 0xF8) == 0xF0) {
    len = 4;
    cp = c & 0x07u;
  } else {
    return 0;
  }
  if (i + len > s.size()) return 0;
  for (usize k = 1; k < len; ++k) {
    const u8 t = s[i + k];
    if ((t & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (t & 0x3Fu);
  }
  static constexpr std::array<u32, 5> lowest = {0, 0, 0x80, 0x800, 0x10000};
  if (cp < lowest[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
  return len;
}

// A number as Rust's `str::parse::<f32>` takes it (a leading `+` allowed).
std::optional<float> number(std::string_view s) noexcept {
  if (!s.empty() && s.front() == '+') {
    s.remove_prefix(1);
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) return std::nullopt;
  }
  if (s.empty()) return std::nullopt;
  float v = 0.0f;
  const char* const end = s.data() + s.size();
  const auto r = std::from_chars(s.data(), end, v);
  if (r.ec != std::errc{} || r.ptr != end) return std::nullopt;
  return v;
}

bool unbound(std::string_view v) noexcept { return ieq(v, "none") || ieq(v, "unbound"); }

// `1`, `true` or `on`.
bool on_off(std::string_view v) noexcept { return v == "1" || ieq(v, "true") || ieq(v, "on"); }

// Every key of a comma-separated list that reads.
std::vector<u8> keys_of(std::string_view list, bool once) {
  std::vector<u8> out;
  usize at = 0;
  for (;;) {
    const usize comma = list.find(',', at);
    const std::string_view part =
        list.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
    if (const auto vk = parse_vk(part)) {
      if (!once || std::find(out.begin(), out.end(), *vk) == out.end()) out.push_back(*vk);
    }
    if (comma == std::string_view::npos) break;
    at = comma + 1;
  }
  return out;
}

using Names = std::initializer_list<std::string_view>;

// The keys of the first of `names` the file binds (none for `none`), else
// `fallback`. A value none of whose keys reads leaves the next name.
std::vector<u8> key_for(const Entries& e, Names names, u8 fallback, bool once = false) {
  for (const std::string_view name : names) {
    const auto it = e.find(name);
    if (it == e.end()) continue;
    const std::string_view v = trim(it->second);
    if (unbound(v)) return {};
    std::vector<u8> parsed = keys_of(v, once);
    if (!parsed.empty()) return parsed;
  }
  return {fallback};
}

u8 single_key(const Entries& e, Names names, u8 fallback) {
  for (const std::string_view name : names) {
    const auto it = e.find(name);
    if (it == e.end()) continue;
    const std::string_view v = trim(it->second);
    if (unbound(v)) return 0;
    const std::vector<u8> parsed = keys_of(v, false);
    if (!parsed.empty()) return parsed.front();
  }
  return fallback;
}

// Keys that are unbound unless the file names them.
std::vector<u8> optional_keys(const Entries& e, Names names) {
  std::vector<u8> out = key_for(e, names, 0);
  std::erase(out, u8{0});
  return out;
}

// The walk keys: `walk` in the file, else `LARP_WALK_KEY`, else none.
std::vector<u8> walk_keys(const Entries& e, std::optional<std::string_view> walk_env) {
  std::string_view raw;
  if (const auto it = e.find(std::string_view("walk")); it != e.end()) raw = it->second;
  else if (walk_env) raw = *walk_env;
  const std::string_view v = trim(raw);
  if (v.empty() || unbound(v)) return {};
  return keys_of(v, true);
}

struct Control {
  std::string_view key;
  std::array<std::string_view, 2> aliases;
};
// Every control of the released build's Controls tab, with its aliases (the
// pinned reference's `bindings.ini` names).
constexpr Control CONTROLS[] = {
    {"move_up", {"moveup"}},
    {"move_down", {"movedown"}},
    {"move_left", {"moveleft"}},
    {"move_right", {"moveright"}},
    {"sprint", {"a"}},
    {"jump", {"x"}},
    {"reload", {"b"}},
    {"enter_vehicle", {"y"}},
    {"interact", {}},
    {"weapon_wheel", {"lb"}},
    {"cover", {"rb"}},
    {"crouch", {"ls"}},
    {"look_behind", {"rs"}},
    {"focus", {}},
    {"menu", {"start"}},
    {"view", {"back", "select"}},
    {"dpad_up", {"dpadup"}},
    {"dpad_down", {"dpaddown"}},
    {"dpad_left", {"dpadleft"}},
    {"dpad_right", {"dpadright"}},
    {"shoot_key", {"rt"}},
    {"aim_key", {"lt"}},
    {"handbrake", {}},
    {"right_stick_mouse", {"rightstickmouse"}},
    {"walk", {}},
    {"horn", {}},
    {"radio_wheel", {}},
    {"headlights", {}},
    {"left_stick_drag", {}},
    {"right_stick_drag", {}},
    {"flight_throttle_up", {}},
    {"flight_throttle_down", {}},
    {"flight_yaw_left", {}},
    {"flight_yaw_right", {}},
    {"flight_pitch_down", {}},
    {"flight_pitch_up", {}},
    {"flight_roll_left", {}},
    {"flight_roll_right", {}},
    {"flight_fire", {}},
    {"flight_gear", {}},
};
constexpr std::string_view MORE_BINDING_KEYS[] = {"melee", "confirm", "cancel", "pause", "map"};

// Whether `key` binds a key or mouse button (a control, an alias, or one of
// the keys beside them).
bool binding_key(std::string_view key) noexcept {
  for (const Control& c : CONTROLS) {
    if (c.key == key) return true;
    for (const std::string_view alias : c.aliases)
      if (!alias.empty() && alias == key) return true;
  }
  return std::find(std::begin(MORE_BINDING_KEYS), std::end(MORE_BINDING_KEYS), key) != std::end(MORE_BINDING_KEYS);
}

using PresetEntry = std::pair<std::string_view, std::string_view>;
// The Classic PC layout, mapped onto the title's default pad scheme: the
// file's names follow the pad buttons (`sprint` is A, `jump` X, `reload` B,
// `crouch` the left stick's click, `enter_vehicle` Y).
constexpr PresetEntry CLASSIC_PRESET[] = {
    {"move_up", "W"},
    {"move_down", "S"},
    {"move_left", "A"},
    {"move_right", "D"},
    {"walk", "G"},
    {"sprint", "SPACE"},
    {"jump", "B"},
    {"crouch", "SHIFT"},
    {"reload", "CTRL"},
    {"enter_vehicle", "F, E"},
    {"interact", "none"},
    {"weapon_wheel", "TAB"},
    {"cover", "Q, MOUSE3"},
    {"look_behind", "C"},
    {"focus", "CAPSLOCK"},
    {"confirm", "ENTER"},
    {"cancel", "BACKSPACE"},
    {"view", "V, M"},
    {"menu", "ESC"},
    {"pause", "P"},
    {"map", "none"},
    {"dpad_up", "UP, T"},
    {"dpad_down", "DOWN"},
    {"dpad_left", "LEFT"},
    {"dpad_right", "RIGHT"},
    {"aim_key", "Z"},
    {"shoot_key", "X"},
    {"handbrake", "SPACE"},
    {"right_stick_mouse", "ALT"},
    {"horn", "G"},
    {"radio_wheel", "Q"},
    {"headlights", "H"},
    {"left_stick_drag", "MOUSE4"},
    {"right_stick_drag", "R, MOUSE5"},
    {"flight_throttle_up", "NUMADD"},
    {"flight_throttle_down", "NUMSUBTRACT"},
    {"flight_yaw_left", "Q, NUM7"},
    {"flight_yaw_right", "E, NUM9"},
    {"flight_pitch_down", "W, NUM8"},
    {"flight_pitch_up", "S, NUM5"},
    {"flight_roll_left", "A, NUM4"},
    {"flight_roll_right", "D, NUM6"},
    {"flight_fire", "SPACE, NUM0"},
    {"flight_gear", "G"},
};
// Preset keys added after `profile = classic` files were already written: a
// file that names the profile but not these keys is still that profile.
constexpr std::string_view PRESET_ADDITIONS[] = {
    "left_stick_drag",   "right_stick_drag", "flight_throttle_up", "flight_throttle_down",
    "flight_yaw_left",   "flight_yaw_right", "flight_pitch_down",  "flight_pitch_up",
    "flight_roll_left",  "flight_roll_right", "flight_fire",       "flight_gear",
};

bool addition(std::string_view key) noexcept {
  return std::find(std::begin(PRESET_ADDITIONS), std::end(PRESET_ADDITIONS), key) != std::end(PRESET_ADDITIONS);
}

std::span<const PresetEntry> preset(Profile p) noexcept {
  if (p == Profile::Classic) return CLASSIC_PRESET;
  return {};
}

Entries preset_entries(Profile p) {
  Entries out;
  for (const auto& [k, v] : preset(p)) out.insert_or_assign(std::string(k), std::string(v));
  return out;
}

// `entries` with every later-added key it lacks set to `p`'s value.
Entries with_preset_additions(const Entries& entries, Profile p) {
  Entries filled = entries;
  for (const auto& [k, v] : preset(p))
    if (addition(k) && filled.find(k) == filled.end()) filled.emplace(std::string(k), std::string(v));
  return filled;
}

bool matches_preset(const Entries& entries, Profile p, std::optional<std::string_view> walk_env) {
  return build(preset_entries(p), walk_env) == build(with_preset_additions(entries, p), walk_env);
}

// The preset as earlier releases had it, so that their files stay Classic.
bool matches_previous_classic(const Entries& entries, std::optional<std::string_view> walk_env) {
  Entries previous = preset_entries(Profile::Classic);
  previous.insert_or_assign("right_stick_drag", "MOUSE5");
  Entries old_entries = with_preset_additions(entries, Profile::Classic);
  if (entries.find(std::string_view("right_stick_drag")) == entries.end())
    old_entries.insert_or_assign("right_stick_drag", "MOUSE5");
  const Keys actual = build(old_entries, walk_env);
  if (actual == build(previous, walk_env)) return true;
  previous.insert_or_assign("cover", "Q");
  previous.insert_or_assign("jump", "MOUSE3, B");
  if (actual == build(previous, walk_env)) return true;
  // Some older files set the same keys in the separate melee entry.
  previous.insert_or_assign("jump", "none");
  previous.insert_or_assign("melee", "MOUSE3, B");
  return actual == build(previous, walk_env);
}

Profile infer(const Entries& entries, std::optional<std::string_view> walk_env) {
  const auto classic = [&] {
    const bool no_bindings =
        std::none_of(entries.begin(), entries.end(), [](const auto& e) { return binding_key(e.first); });
    return no_bindings || matches_preset(entries, Profile::Classic, walk_env) ||
           matches_previous_classic(entries, walk_env);
  };
  std::optional<Profile> named;
  if (const auto it = entries.find(std::string_view("profile")); it != entries.end())
    named = parse_profile(it->second);
  if ((!named || *named == Profile::Classic) && classic()) return Profile::Classic;
  if ((!named || *named == Profile::Modern) && matches_preset(entries, Profile::Modern, walk_env))
    return Profile::Modern;
  return Profile::Custom;
}

Profile load(Entries& entries, std::optional<std::string_view> walk_env) {
  const Profile profile = infer(entries, walk_env);
  if (profile != Profile::Classic) return profile;
  if (matches_preset(entries, profile, walk_env)) {
    // Older Classic files may omit the puzzle and flight keys.
    for (const auto& [k, v] : preset(profile))
      if (addition(k) && entries.find(k) == entries.end()) entries.emplace(std::string(k), std::string(v));
  } else {
    // The preset replaces every binding (options such as sensitivity stay).
    std::erase_if(entries, [](const auto& e) { return binding_key(e.first); });
    for (const auto& [k, v] : preset(profile)) entries.insert_or_assign(std::string(k), std::string(v));
    entries.insert_or_assign("profile", std::string(profile_name(profile)));
  }
  return profile;
}

std::string names_of(const std::vector<u8>& keys) {
  std::string out;
  for (const u8 vk : keys) {
    if (!out.empty()) out += ", ";
    out += vk_name(vk);
  }
  return out;
}

}  // namespace

std::string decode(std::span<const u8> bytes) {
  if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) return from_utf16(bytes.subspan(2), true);
  if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) return from_utf16(bytes.subspan(2), false);
  std::string out;
  out.reserve(bytes.size());
  for (usize i = 0; i < bytes.size();) {
    const usize len = utf8_len(bytes, i);
    if (len == 0) {
      push_utf8(out, 0xFFFD);
      ++i;
    } else {
      out.append(reinterpret_cast<const char*>(bytes.data() + i), len);
      i += len;
    }
  }
  return out;
}

Entries parse_ini(std::string_view text) {
  Entries out;
  text = without_boms(text);
  usize pos = 0;
  while (pos < text.size()) {
    const usize nl = text.find('\n', pos);
    std::string_view line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
    pos = nl == std::string_view::npos ? text.size() : nl + 1;
    const std::string_view t = trim(line.substr(0, line.find_first_of(";#")));
    if (t.empty() || t.front() == '[') continue;
    const usize eq = t.find('=');
    if (eq == std::string_view::npos) continue;
    const std::string key = lowered(without_boms(trim(t.substr(0, eq))));
    const std::string_view value = trim(t.substr(eq + 1));
    if (!key.empty() && !value.empty()) out.insert_or_assign(key, std::string(value));
  }
  return out;
}

std::optional<u8> parse_vk(std::string_view name) {
  std::string s(trim(name));
  for (char& c : s) c = upper(c);
  if (s.size() == 1) {
    const char c = s[0];
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return static_cast<u8>(c);
  }
  if (s.size() >= 2 && s[0] == '0' && s[1] == 'X') {
    // As Rust's `u8::from_str_radix(.., 16)`; a name it does not read may
    // still be one of the names below (none starts so).
    std::string_view hex = std::string_view(s).substr(2);
    if (!hex.empty() && hex.front() == '+') hex.remove_prefix(1);
    u32 v = 0;
    bool ok = !hex.empty();
    for (const char c : hex) {
      u32 digit = 0;
      if (c >= '0' && c <= '9') digit = static_cast<u32>(c - '0');
      else if (c >= 'A' && c <= 'F') digit = static_cast<u32>(c - 'A') + 10;
      else ok = false;
      if (!ok) break;
      v = v * 16 + digit;
      if (v > 0xFF) {
        ok = false;
        break;
      }
    }
    if (ok) return static_cast<u8>(v);
  }
  struct Named {
    std::string_view name;
    u8 vk;
  };
  static constexpr Named NAMES[] = {
      {"MOUSE1", 0x01},      {"LMB", 0x01},         {"LEFTMOUSE", 0x01},   {"MOUSE2", 0x02},
      {"RMB", 0x02},         {"RIGHTMOUSE", 0x02},  {"MOUSE3", 0x04},      {"MMB", 0x04},
      {"MOUSE4", 0x05},      {"XBUTTON1", 0x05},    {"MOUSE5", 0x06},      {"XBUTTON2", 0x06},
      {"SPACE", 0x20},       {"SPACEBAR", 0x20},    {"SHIFT", 0x10},       {"LSHIFT", 0xA0},
      {"LEFT_SHIFT", 0xA0},  {"LEFTSHIFT", 0xA0},   {"RSHIFT", 0xA1},      {"RIGHT_SHIFT", 0xA1},
      {"RIGHTSHIFT", 0xA1},  {"CTRL", 0x11},        {"CONTROL", 0x11},     {"LCTRL", 0xA2},
      {"LCONTROL", 0xA2},    {"LEFT_CTRL", 0xA2},   {"LEFTCTRL", 0xA2},    {"RCTRL", 0xA3},
      {"RCONTROL", 0xA3},    {"RIGHT_CTRL", 0xA3},  {"RIGHTCTRL", 0xA3},   {"ALT", 0x12},
      {"MENU", 0x12},        {"LALT", 0xA4},        {"LMENU", 0xA4},       {"LEFT_ALT", 0xA4},
      {"LEFTALT", 0xA4},     {"RALT", 0xA5},        {"RMENU", 0xA5},       {"RIGHT_ALT", 0xA5},
      {"RIGHTALT", 0xA5},    {"TAB", 0x09},         {"ENTER", 0x0D},       {"RETURN", 0x0D},
      {"ESC", 0x1B},         {"ESCAPE", 0x1B},      {"BACKSPACE", 0x08},   {"BACK", 0x08},
      {"UP", 0x26},          {"ARROW_UP", 0x26},    {"DOWN", 0x28},        {"ARROW_DOWN", 0x28},
      {"LEFT", 0x25},        {"ARROW_LEFT", 0x25},  {"RIGHT", 0x27},       {"ARROW_RIGHT", 0x27},
      {"CAPSLOCK", 0x14},    {"CAPS", 0x14},        {"INSERT", 0x2D},      {"INS", 0x2D},
      {"DELETE", 0x2E},      {"DEL", 0x2E},         {"HOME", 0x24},        {"END", 0x23},
      {"PAGEUP", 0x21},      {"PGUP", 0x21},        {"PAGEDOWN", 0x22},    {"PGDN", 0x22},
      {"F1", 0x70},          {"F2", 0x71},          {"F3", 0x72},          {"F4", 0x73},
      {"F5", 0x74},          {"F6", 0x75},          {"F7", 0x76},          {"F8", 0x77},
      {"F9", 0x78},          {"F10", 0x79},         {"F11", 0x7A},         {"F12", 0x7B},
      {"NUM0", 0x60},        {"NUMPAD0", 0x60},     {"NUM1", 0x61},        {"NUMPAD1", 0x61},
      {"NUM2", 0x62},        {"NUMPAD2", 0x62},     {"NUM3", 0x63},        {"NUMPAD3", 0x63},
      {"NUM4", 0x64},        {"NUMPAD4", 0x64},     {"NUM5", 0x65},        {"NUMPAD5", 0x65},
      {"NUM6", 0x66},        {"NUMPAD6", 0x66},     {"NUM7", 0x67},        {"NUMPAD7", 0x67},
      {"NUM8", 0x68},        {"NUMPAD8", 0x68},     {"NUM9", 0x69},        {"NUMPAD9", 0x69},
      {"NUMMULTIPLY", 0x6A}, {"NUMPADMULTIPLY", 0x6A}, {"NUM*", 0x6A},     {"NUMADD", 0x6B},
      {"NUMPADADD", 0x6B},   {"NUMPLUS", 0x6B},     {"NUM+", 0x6B},        {"NUMSUBTRACT", 0x6D},
      {"NUMPADSUBTRACT", 0x6D}, {"NUMMINUS", 0x6D}, {"NUM-", 0x6D},        {"NUMDECIMAL", 0x6E},
      {"NUMPADDECIMAL", 0x6E}, {"NUM.", 0x6E},      {"NUMDIVIDE", 0x6F},   {"NUMPADDIVIDE", 0x6F},
      {"NUM/", 0x6F},        {"MINUS", 0xBD},       {"-", 0xBD},           {"EQUALS", 0xBB},
      {"PLUS", 0xBB},        {"=", 0xBB},           {"COMMA", 0xBC},       {",", 0xBC},
      {"PERIOD", 0xBE},      {"DOT", 0xBE},         {".", 0xBE},           {"SLASH", 0xBF},
      {"/", 0xBF},           {"SEMICOLON", 0xBA},   {";", 0xBA},           {"LBRACKET", 0xDB},
      {"[", 0xDB},           {"RBRACKET", 0xDD},    {"]", 0xDD},           {"BACKSLASH", 0xDC},
      {"\\", 0xDC},          {"GRAVE", 0xC0},       {"TILDE", 0xC0},       {"`", 0xC0},
      {"QUOTE", 0xDE},       {"'", 0xDE},
  };
  for (const Named& n : NAMES)
    if (s == n.name) return n.vk;
  return std::nullopt;
}

std::string vk_name(u8 vk) {
  if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
  if (vk >= 0x70 && vk <= 0x7B) return std::format("F{}", vk - 0x70 + 1);
  if (vk >= 0x60 && vk <= 0x69) return std::format("Num{}", vk - 0x60);
  switch (vk) {
    case 0x01: return "Mouse1";
    case 0x02: return "Mouse2";
    case 0x04: return "Mouse3";
    case 0x05: return "Mouse4";
    case 0x06: return "Mouse5";
    case 0x20: return "Space";
    case 0x10: return "Shift";
    case 0xA0: return "LShift";
    case 0xA1: return "RShift";
    case 0x11: return "Ctrl";
    case 0xA2: return "LCtrl";
    case 0xA3: return "RCtrl";
    case 0x12: return "Alt";
    case 0xA4: return "LAlt";
    case 0xA5: return "RAlt";
    case 0x09: return "Tab";
    case 0x0D: return "Enter";
    case 0x1B: return "Esc";
    case 0x08: return "Backspace";
    case 0x26: return "Up";
    case 0x28: return "Down";
    case 0x25: return "Left";
    case 0x27: return "Right";
    case 0x14: return "CapsLock";
    case 0x2D: return "Insert";
    case 0x2E: return "Delete";
    case 0x24: return "Home";
    case 0x23: return "End";
    case 0x21: return "PageUp";
    case 0x22: return "PageDown";
    case 0x6A: return "NumMultiply";
    case 0x6B: return "NumAdd";
    case 0x6D: return "NumSubtract";
    case 0x6E: return "NumDecimal";
    case 0x6F: return "NumDivide";
    case 0xBD: return "Minus";
    case 0xBB: return "Equals";
    case 0xBC: return "Comma";
    case 0xBE: return "Period";
    case 0xBF: return "Slash";
    case 0xBA: return "Semicolon";
    case 0xDB: return "LBracket";
    case 0xDD: return "RBracket";
    case 0xDC: return "Backslash";
    case 0xC0: return "Grave";
    case 0xDE: return "Quote";
    default: return std::format("0x{:02X}", vk);
  }
}

bool FlightBinds::any() const noexcept {
  return !(throttle_up.empty() && throttle_down.empty() && yaw_left.empty() && yaw_right.empty() &&
           pitch_down.empty() && pitch_up.empty() && roll_left.empty() && roll_right.empty() && fire.empty() &&
           gear.empty());
}

bool FlightBinds::claims(u8 vk) const noexcept {
  for (const std::vector<u8>* keys : {&throttle_up, &throttle_down, &yaw_left, &yaw_right, &pitch_down, &pitch_up,
                                      &roll_left, &roll_right, &fire, &gear}) {
    if (std::find(keys->begin(), keys->end(), vk) != keys->end()) return true;
  }
  return false;
}

std::string_view auto_center_name(AutoCenterMode mode) noexcept {
  switch (mode) {
    case AutoCenterMode::On: return "on";
    case AutoCenterMode::Auto: return "auto";
    case AutoCenterMode::Off: return "off";
  }
  return "on";
}

std::string_view auto_center_ini_value(AutoCenterMode mode) noexcept {
  switch (mode) {
    case AutoCenterMode::On: return "1";
    case AutoCenterMode::Auto: return "auto";
    case AutoCenterMode::Off: return "0";
  }
  return "1";
}

std::optional<AutoCenterMode> parse_auto_center(std::string_view text) {
  const std::string v = lowered(trim(text));
  if (v == "auto" || v == "delay" || v == "pc") return AutoCenterMode::Auto;
  if (v == "0" || v == "off" || v == "false" || v == "no") return AutoCenterMode::Off;
  if (v == "1" || v == "on" || v == "true" || v == "yes") return AutoCenterMode::On;
  return std::nullopt;
}

Keys build(const Entries& e, std::optional<std::string_view> walk_env) {
  Keys k;
  // Both this file's names (sprint, jump, enter_vehicle, ...) and the pad's
  // (A, X, Y, B, LB, RB, LS, RS, Menu, View, DpadUp, MoveUp, ...), with
  // comma-separated keys.
  const auto push = [&](Names names, u8 fallback, u32 bit) {
    for (const u8 vk : key_for(e, names, fallback)) k.buttons.emplace_back(vk, bit);
  };
  push({"menu", "start"}, 0x1B, MENU);
  push({"pause"}, 'P', MENU);
  push({"view", "back", "select"}, 'V', VIEW);
  push({"map"}, 'M', MENU);
  push({"a", "sprint"}, 0x10, A);
  push({"confirm"}, 0x0D, A);
  push({"x", "jump"}, 0x20, X);
  push({"b", "reload"}, 'R', B);
  push({"cancel"}, 0x08, B);
  push({"y", "enter_vehicle"}, 'F', Y);
  push({"interact"}, 'E', RIGHT);
  push({"lb", "weapon_wheel"}, 0x09, LEFT_SHOULDER);
  push({"rb", "cover"}, 'Q', RIGHT_SHOULDER);
  push({"ls", "crouch"}, 0x11, LEFT_STICK);
  push({"rs", "look_behind"}, 'C', RIGHT_STICK);
  push({"dpadup", "dpad_up"}, 0x26, UP);
  push({"dpaddown", "dpad_down"}, 0x28, DOWN);
  push({"dpadleft", "dpad_left"}, 0x25, LEFT);
  push({"dpadright", "dpad_right"}, 0x27, RIGHT);
  // `melee`: more keys for X beside jump's, none by default.
  for (const u8 vk : key_for(e, {"melee"}, 0))
    if (vk != 0) k.buttons.emplace_back(vk, X);
  k.buttons.emplace_back(u8{'1'}, UP);
  k.buttons.emplace_back(u8{'2'}, DOWN);
  k.buttons.emplace_back(u8{'3'}, LEFT);
  k.buttons.emplace_back(u8{'4'}, RIGHT);

  k.focus = key_for(e, {"focus"}, 0x14);
  k.left_trigger = single_key(e, {"lt", "aim_key"}, 'Z');
  k.right_trigger = single_key(e, {"rt", "shoot_key"}, 'X');
  k.move_up = key_for(e, {"moveup", "move_up"}, 'W', true);
  k.move_down = key_for(e, {"movedown", "move_down"}, 'S', true);
  k.move_left = key_for(e, {"moveleft", "move_left"}, 'A', true);
  k.move_right = key_for(e, {"moveright", "move_right"}, 'D', true);
  k.handbrake = single_key(e, {"handbrake"}, 0x20);
  k.right_stick_mouse = single_key(e, {"rightstickmouse", "right_stick_mouse"}, 0x12);
  k.walk = walk_keys(e, walk_env);
  k.horn = optional_keys(e, {"horn"});
  k.radio = optional_keys(e, {"radio_wheel"});
  k.headlights = optional_keys(e, {"headlights"});
  k.left_drag = optional_keys(e, {"left_stick_drag"});
  k.right_drag = optional_keys(e, {"right_stick_drag"});
  k.flight.throttle_up = optional_keys(e, {"flight_throttle_up", "flightthrottleup"});
  k.flight.throttle_down = optional_keys(e, {"flight_throttle_down", "flightthrottledown"});
  k.flight.yaw_left = optional_keys(e, {"flight_yaw_left", "flightyawleft"});
  k.flight.yaw_right = optional_keys(e, {"flight_yaw_right", "flightyawright"});
  k.flight.pitch_down = optional_keys(e, {"flight_pitch_down", "flightpitchdown"});
  k.flight.pitch_up = optional_keys(e, {"flight_pitch_up", "flightpitchup"});
  k.flight.roll_left = optional_keys(e, {"flight_roll_left", "flightrollleft"});
  k.flight.roll_right = optional_keys(e, {"flight_roll_right", "flightrollright"});
  k.flight.fire = optional_keys(e, {"flight_fire", "flightfire"});
  k.flight.gear = optional_keys(e, {"flight_gear", "flightgear"});
  return k;
}

std::string_view profile_name(Profile p) noexcept {
  switch (p) {
    case Profile::Modern: return "modern";
    case Profile::Classic: return "classic";
    case Profile::Custom: return "custom";
  }
  return "custom";
}

std::optional<Profile> parse_profile(std::string_view text) {
  const std::string t = lowered(trim(text));
  if (t == "modern" || t == "default") return Profile::Modern;
  if (t == "classic") return Profile::Classic;
  if (t == "custom") return Profile::Custom;
  return std::nullopt;
}

std::span<const std::pair<std::string_view, std::string_view>> classic_preset() noexcept { return CLASSIC_PRESET; }

Profile infer_profile(const Entries& entries) { return infer(entries, std::nullopt); }

Profile load_profile(Entries& entries) { return load(entries, std::nullopt); }

Mode parse_mode(std::string_view text) {
  const std::string v = lowered(trim(text));
  if (v == "mnk" || v == "kbm" || v == "kb" || v == "mouse" || v == "keyboard") return Mode::Mnk;
  if (v == "pad" || v == "controller" || v == "gamepad") return Mode::Pad;
  return Mode::Auto;
}

Controls resolve(Entries entries, const Env& env) {
  Controls c;
  const auto entry = [&](std::string_view key) -> std::optional<std::string_view> {
    const auto it = entries.find(key);
    if (it == entries.end()) return std::nullopt;
    return std::string_view(it->second);
  };
  if (env.mouse_sens) {
    if (const auto v = number(trim(*env.mouse_sens)); v && std::isfinite(*v) && *v > 0.05f) c.sensitivity = *v;
  }
  c.invert_y = env.mouse_invert_y && trim(*env.mouse_invert_y) == "1";
  c.wheel_invert = env.wheel_invert && trim(*env.wheel_invert) == "1";
  if (env.vehicle_auto_center) {
    if (const auto m = parse_auto_center(*env.vehicle_auto_center)) c.vehicle_auto_center = *m;
  }
  const Mode mode = parse_mode(env.controls.value_or(std::string()));
  c.mode = mode;
  c.enabled = mode != Mode::Pad;

  std::optional<std::string_view> sens = entry("sensitivity");
  if (!sens) sens = entry("mouse_sensitivity");
  if (sens) {
    if (const auto v = number(*sens); v && std::isfinite(*v) && *v >= 0.01f) c.sensitivity = *v;
  }
  if (const auto v = entry("invert_y")) c.invert_y = on_off(*v);
  if (const auto v = entry("wheel_invert")) c.wheel_invert = on_off(*v);
  if (mode == Mode::Auto) {
    if (const auto v = entry("enabled")) c.enabled = !(*v == "0" || ieq(*v, "false") || ieq(*v, "off"));
  }
  const std::optional<std::string_view> walk_env =
      env.walk_key ? std::optional<std::string_view>(*env.walk_key) : std::nullopt;
  c.profile = load(entries, walk_env);
  if (const auto v = entry("keyboard_driving")) c.keyboard_driving = on_off(*v);
  else if (env.keyboard_driving) c.keyboard_driving = trim(*env.keyboard_driving) == "1";
  else c.keyboard_driving = c.profile == Profile::Classic;
  if (const auto v = entry("vehicle_auto_center")) {
    if (const auto m = parse_auto_center(*v)) c.vehicle_auto_center = *m;
  }
  // A number of the environment's: trimmed, finite.
  const auto env_f32 = [](const std::optional<std::string>& text) -> std::optional<float> {
    if (!text) return std::nullopt;
    const auto v = number(trim(*text));
    if (v && std::isfinite(*v)) return v;
    return std::nullopt;
  };
  // A number of the file's, else the environment's, else `fallback`.
  const auto option = [&](std::string_view key, const std::optional<std::string>& env_text, float fallback) {
    if (const auto text = entry(key)) {
      if (const auto v = number(*text); v && std::isfinite(*v)) return *v;
    }
    return env_f32(env_text).value_or(fallback);
  };
  const auto flag = [&](std::string_view key, const std::optional<std::string>& env_text) {
    if (const auto v = entry(key)) return on_off(*v);
    return env_text && on_off(trim(*env_text));
  };
  c.lmb_melee = flag("lmb_melee", env.lmb_melee);
  c.ads_sensitivity = std::clamp(option("ads_sensitivity", env.ads_sens, 1.0f), 0.1f, 2.0f);
  c.walk_scale = std::clamp(option("walk_scale", env.walk_scale, DEFAULT_WALK_SCALE), 0.1f, 0.95f);
  c.flight_mouse = flag("flight_mouse", env.flight_mouse);
  c.drag_range = std::clamp(option("stick_drag_range", env.stick_drag_range, DEFAULT_DRAG_RANGE), 50.0f, 5000.0f);
  c.keys = build(entries, walk_env);

  // What has no effect until vehicle.rs's seat and weapon reads are ported
  // (the header's note).
  const Keys& k = c.keys;
  if (c.keyboard_driving) {
    std::string what = "keyboard_driving (gas and brake on the move keys";
    if (k.handbrake != 0) what += std::format(", handbrake {}", vk_name(k.handbrake));
    if (!k.horn.empty()) what += std::format(", horn {}", names_of(k.horn));
    if (!k.radio.empty()) what += std::format(", radio_wheel {}", names_of(k.radio));
    if (!k.headlights.empty()) what += std::format(", headlights {}", names_of(k.headlights));
    c.not_applied.push_back(what + ")");
  }
  if (k.flight.any()) c.not_applied.emplace_back("flight_* keys");
  if (c.flight_mouse) c.not_applied.emplace_back("flight_mouse");
  if (c.lmb_melee) c.not_applied.emplace_back("lmb_melee");
  if (c.ads_sensitivity != 1.0f) c.not_applied.emplace_back("ads_sensitivity");
  if (c.vehicle_auto_center != AutoCenterMode::On) c.not_applied.emplace_back("vehicle_auto_center");
  return c;
}

std::vector<Path> candidates(const std::optional<Path>& explicit_path, const std::optional<Path>& exe,
                             const std::optional<Path>& cwd, const Path& settings) {
  std::vector<Path> searched;
  if (explicit_path && !explicit_path->empty()) searched.push_back(*explicit_path);
  if (exe) {
    const Path bin = exe->parent_path();
    if (bin.has_parent_path() && bin.parent_path() != bin) {
      const Path root = bin.parent_path();
      searched.push_back(root / L"controls.ini");
      searched.push_back(root / L"data" / L"7952987A" / L"controls.ini");
    }
    if (!bin.empty()) searched.push_back(bin / L"controls.ini");
  }
  if (cwd) searched.push_back(*cwd / L"controls.ini");
  if (const Path dir = settings.parent_path(); !dir.empty()) searched.push_back(dir / L"controls.ini");
  // One place once: Windows paths ignore case and take either slash.
  std::vector<std::wstring> seen;
  std::vector<Path> out;
  for (Path& p : searched) {
    std::wstring key = p.wstring();
    for (wchar_t& ch : key) {
      if (ch == L'/') ch = L'\\';
      else if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
    seen.push_back(std::move(key));
    out.push_back(std::move(p));
  }
  return out;
}

u8 normalize_rebind_vk(u8 vk) noexcept {
  switch (vk) {
    case 0xA0:
    case 0xA1:
      return 0x10;
    case 0xA2:
    case 0xA3:
      return 0x11;
    case 0xA4:
    case 0xA5:
      return 0x12;
    default:
      return vk;
  }
}

std::string upsert_ini_key(std::string_view text, std::string_view key,
                           std::span<const std::string_view> aliases, std::string_view value) {
  auto eq_icase = [](std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
      if (upper(a[i]) != upper(b[i])) return false;
    }
    return true;
  };
  auto matches_target = [&](std::string_view k) noexcept {
    if (eq_icase(k, key)) return true;
    for (std::string_view alias : aliases) {
      if (eq_icase(k, alias)) return true;
    }
    return false;
  };

  const std::string_view eol = (text.find("\r\n") != std::string_view::npos) ? "\r\n" : "\n";
  // Strip leading UTF-8 BOM if present.
  if (text.size() >= 3 && static_cast<u8>(text[0]) == 0xEF && static_cast<u8>(text[1]) == 0xBB &&
      static_cast<u8>(text[2]) == 0xBF) {
    text.remove_prefix(3);
  }

  std::vector<std::string> out_lines;
  bool replaced = false;
  usize pos = 0;
  while (pos < text.size()) {
    const usize nl = text.find('\n', pos);
    std::string_view raw_line =
        text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
    pos = (nl == std::string_view::npos) ? text.size() : nl + 1;
    if (!raw_line.empty() && raw_line.back() == '\r') {
      raw_line.remove_suffix(1);
    }

    const std::string_view trimmed = trim(raw_line);
    const std::string_view code = trim(trimmed.substr(0, trimmed.find_first_of(";#")));
    if (!code.empty() && code.front() != '[') {
      if (const usize eq = code.find('='); eq != std::string_view::npos) {
        if (matches_target(trim(code.substr(0, eq)))) {
          if (!replaced) {
            out_lines.push_back(std::format("{} = {}", key, value));
            replaced = true;
          }
          continue;
        }
      }
    }
    out_lines.emplace_back(raw_line);
  }

  if (!replaced) {
    if (out_lines.empty()) {
      out_lines.emplace_back(
          "# Mouse & Keyboard controls for larp (editable live via F10 -> Controls)");
    }
    out_lines.push_back(std::format("{} = {}", key, value));
  }

  std::string joined;
  for (usize i = 0; i < out_lines.size(); ++i) {
    if (i > 0) joined.append(eol);
    joined.append(out_lines[i]);
  }
  joined.append(eol);
  return joined;
}

std::expected<void, std::string> save_atomic(const Path& path, std::string_view text) {
  std::error_code ec;
  const Path parent = path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return std::unexpected(std::format("create_directories failed: {}", ec.message()));
    }
  }
  Path tmp = path;
  tmp.replace_extension(".ini.new");
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      return std::unexpected(std::format("failed to open {} for writing", tmp.string()));
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) {
      return std::unexpected(std::format("failed to write {}", tmp.string()));
    }
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp, rm_ec);
    return std::unexpected(std::format("failed to rename {} into place: {}", tmp.string(), ec.message()));
  }
  return {};
}

}  // namespace larp::hle::gameinput::controls

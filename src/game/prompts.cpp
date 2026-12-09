// Key caps drawn into the title's icon movie (port of larp-game prompts.rs,
// 06c7b857); see prompts.h. The outline reader of prompts/font.rs is here
// too: it is plain arithmetic, and the GDI calls around it are in
// prompts_font_win.cpp.
#include "larp/game/prompts.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <unordered_set>

// The label's arithmetic is the Rust's, operation by operation: no fused
// multiply-add in its place.
#pragma fp_contract(off)

namespace larp::game::prompts {
namespace {

using C = PadControl;
using gfx::Contour;
using gfx::Edge;
using gfx::Point;

constexpr PadControl LEFT_STICK_ALL[] = {C::LeftStickUp, C::LeftStickLeft, C::LeftStickDown, C::LeftStickRight};
constexpr PadControl RIGHT_STICK_ALL[] = {C::RightStickUp, C::RightStickLeft, C::RightStickDown, C::RightStickRight};
constexpr PadControl PAD_ALL[] = {C::Up, C::Down, C::Left, C::Right};
constexpr PadControl UP[] = {C::Up};
constexpr PadControl DOWN[] = {C::Down};
constexpr PadControl LEFT[] = {C::Left};
constexpr PadControl RIGHT[] = {C::Right};
constexpr PadControl UP_DOWN[] = {C::Up, C::Down};
constexpr PadControl LEFT_RIGHT[] = {C::Left, C::Right};
constexpr PadControl LS_UP[] = {C::LeftStickUp};
constexpr PadControl LS_DOWN[] = {C::LeftStickDown};
constexpr PadControl LS_LEFT[] = {C::LeftStickLeft};
constexpr PadControl LS_RIGHT[] = {C::LeftStickRight};
constexpr PadControl LS_CLICK[] = {C::LeftStick};
constexpr PadControl LS_UP_DOWN[] = {C::LeftStickUp, C::LeftStickDown};
constexpr PadControl LS_LEFT_RIGHT[] = {C::LeftStickLeft, C::LeftStickRight};
constexpr PadControl RS_UP[] = {C::RightStickUp};
constexpr PadControl RS_DOWN[] = {C::RightStickDown};
constexpr PadControl RS_LEFT[] = {C::RightStickLeft};
constexpr PadControl RS_RIGHT[] = {C::RightStickRight};
constexpr PadControl RS_CLICK[] = {C::RightStick};
constexpr PadControl RS_UP_DOWN[] = {C::RightStickUp, C::RightStickDown};
constexpr PadControl RS_LEFT_RIGHT[] = {C::RightStickLeft, C::RightStickRight};
constexpr PadControl BUTTON_A[] = {C::A};
constexpr PadControl BUTTON_B[] = {C::B};
constexpr PadControl BUTTON_X[] = {C::X};
constexpr PadControl BUTTON_Y[] = {C::Y};
constexpr PadControl LB[] = {C::LeftShoulder};
constexpr PadControl LT[] = {C::LeftTrigger};
constexpr PadControl RB[] = {C::RightShoulder};
constexpr PadControl RT[] = {C::RightTrigger};
constexpr PadControl MENU[] = {C::Menu};
constexpr PadControl VIEW[] = {C::View};

constexpr detail::Icon ICONS[] = {
    {4, UP},
    {5, DOWN},
    {6, LEFT},
    {7, RIGHT},
    {8, PAD_ALL},
    {9, PAD_ALL},
    {10, UP_DOWN},
    {11, LEFT_RIGHT},
    {12, LS_UP},
    {13, LS_DOWN},
    {14, LS_LEFT},
    {15, LS_RIGHT},
    {16, LS_CLICK},
    {17, LEFT_STICK_ALL},
    {18, LS_UP_DOWN},
    {19, LS_LEFT_RIGHT},
    {20, LEFT_STICK_ALL},
    {21, RS_UP},
    {22, RS_DOWN},
    {23, RS_LEFT},
    {24, RS_RIGHT},
    {25, RS_CLICK},
    {26, RIGHT_STICK_ALL},
    {27, RS_UP_DOWN},
    {28, RS_LEFT_RIGHT},
    {29, RIGHT_STICK_ALL},
    {30, BUTTON_A},
    {31, BUTTON_B},
    {32, BUTTON_X},
    {33, BUTTON_Y},
    {34, LB},
    {35, LT},
    {36, RB},
    {37, RT},
    {38, MENU},
    {39, VIEW},
    {58, LEFT_STICK_ALL},
    {59, RIGHT_STICK_ALL},
};

/// A movie with fewer icons than this is not the icon movie.
constexpr usize FEWEST_ICONS = 20;
/// Controls whose icons the icon movie has besides.
constexpr PadControl FACE_BUTTONS[] = {C::A, C::B, C::X, C::Y};

/// One icon cell: 64 pixels of 20 twips, the size of the title's own icon
/// pictures.
constexpr i32 CELL_TWIPS = 1280;
/// The cap's distance from the cell's edge and its corner radius.
constexpr i32 CAP_MARGIN_TWIPS = 50;
constexpr i32 CAP_RADIUS_TWIPS = 220;
/// The label's distance from the cell's edge.
constexpr i32 LABEL_MARGIN_TWIPS = 250;
/// The tallest a row of a label is drawn: half the cell, so that a letter
/// and a sign of one key are drawn the same height.
constexpr double TALLEST_ROW_TWIPS = 640.0;
/// The distance between a label's two rows, in ems.
constexpr double ROW_EMS = 1.05;

constexpr std::array<u8, 4> WHITE = {0xFF, 0xFF, 0xFF, 0xFF};
constexpr std::array<u8, 4> BLACK = {0, 0, 0, 0xFF};

/// The letter the player's keyboard prints where the US layout has each of
/// A to Z; unset: the US letters. Set once, never freed.
std::atomic<const std::array<u8, 26>*> g_printed{nullptr};
/// The keys the mouse and keyboard bindings give each control, when they
/// are on. Set once, never freed.
std::atomic<const BoundKeys*> g_bound{nullptr};

/// The characters of UTF-8 `text` (which is ours: the labels).
void characters_of(std::string_view text, std::vector<char32_t>& out) {
  for (usize i = 0; i < text.size();) {
    const u8 lead = static_cast<u8>(text[i]);
    usize more = 0;
    char32_t value = lead;
    if (lead >= 0xF0) {
      more = 3;
      value = lead & 0x07;
    } else if (lead >= 0xE0) {
      more = 2;
      value = lead & 0x0F;
    } else if (lead >= 0xC0) {
      more = 1;
      value = lead & 0x1F;
    }
    ++i;
    for (; more > 0 && i < text.size(); --more, ++i) value = (value << 6) | (static_cast<u8>(text[i]) & 0x3F);
    out.push_back(value);
  }
}

/// `value` rounded half away from zero, as an i32 (saturating, as Rust's
/// `as`; a position inside one icon cell by construction).
i32 rounded(double value) {
  const double r = std::round(value);
  if (std::isnan(r)) return 0;
  if (r <= static_cast<double>(std::numeric_limits<i32>::min())) return std::numeric_limits<i32>::min();
  if (r >= static_cast<double>(std::numeric_limits<i32>::max())) return std::numeric_limits<i32>::max();
  return static_cast<i32>(r);
}

/// The shapes a sprite places, back to front, when it is one still frame of
/// placements; nullopt when it changes over time or masks.
std::optional<std::vector<u16>> still_shapes(const gfx::Sprite& sprite) {
  std::vector<std::pair<u16, u16>> placed;  // depth, character
  placed.reserve(sprite.placements.size());
  for (const gfx::Placement& placement : sprite.placements) {
    if (placement.change.kind != gfx::Change::Kind::Place || placement.frame != 0) return std::nullopt;
    placed.emplace_back(placement.depth, placement.change.character);
  }
  std::ranges::sort(placed);
  for (usize i = 1; i < placed.size(); ++i) {
    if (placed[i - 1].first == placed[i].first) return std::nullopt;
  }
  std::vector<u16> shapes;
  shapes.reserve(placed.size());
  for (const auto& [depth, character] : placed) shapes.push_back(character);
  return shapes;
}

/// How many times each character is placed, anywhere in a movie. nullopt
/// when a placement does not say what it places.
std::optional<std::unordered_map<u16, u32>> uses_of(std::span<const gfx::Sprite> sprites,
                                                    std::span<const gfx::Placement> timeline) {
  std::unordered_map<u16, u32> uses;
  const auto count = [&uses](const gfx::Placement& placement) {
    switch (placement.change.kind) {
      case gfx::Change::Kind::Place:
      case gfx::Change::Kind::Mask:
      case gfx::Change::Kind::Replace:
        ++uses[placement.change.character];
        return true;
      case gfx::Change::Kind::Modify:
      case gfx::Change::Kind::Remove:
        return true;
      case gfx::Change::Kind::Unread:
        return false;
    }
    return false;
  };
  for (const gfx::Sprite& sprite : sprites) {
    for (const gfx::Placement& placement : sprite.placements) {
      if (!count(placement)) return std::nullopt;
    }
  }
  for (const gfx::Placement& placement : timeline) {
    if (!count(placement)) return std::nullopt;
  }
  return uses;
}

}  // namespace

namespace detail {

/// Reads `bytes` as the icon movie.
std::expected<Icons, Refusal> read_icons(std::span<const u8> bytes) {
  std::optional<gfx::Movie> movie = gfx::Movie::parse(bytes);
  if (!movie) return std::unexpected(Refusal::NotIconMovie);
  // The class table first: it alone tells most movies apart. The first
  // class of each known number names that icon's sprite.
  const auto classes = movie->classes();
  if (!classes) return std::unexpected(Refusal::NotIconMovie);
  std::unordered_set<u32> numbers;
  std::unordered_map<u16, u32> wanted;
  for (const auto& [sprite, name] : *classes) {
    const std::optional<u32> number = detail::icon_number(name);
    if (!number || !detail::controls(*number)) continue;
    if (numbers.insert(*number).second) wanted.try_emplace(sprite, *number);
  }
  const auto has_icon = [&numbers](PadControl button) {
    return std::ranges::any_of(ICONS, [&](const detail::Icon& icon) {
      return icon.controls.size() == 1 && icon.controls[0] == button && numbers.contains(icon.number);
    });
  };
  if (numbers.size() < FEWEST_ICONS || !std::ranges::all_of(FACE_BUTTONS, has_icon))
    return std::unexpected(Refusal::NotIconMovie);
  if (movie->defines_buttons()) return std::unexpected(Refusal::Unreadable);
  const auto sprites = movie->sprites();
  if (!sprites) return std::unexpected(Refusal::Unreadable);
  const auto timeline = movie->timeline();
  if (!timeline) return std::unexpected(Refusal::Unreadable);
  const auto uses = uses_of(*sprites, *timeline);
  if (!uses) return std::unexpected(Refusal::Unreadable);
  std::vector<std::pair<u32, std::vector<u16>>> icons;
  for (const gfx::Sprite& sprite : *sprites) {
    const auto found = wanted.find(sprite.id);
    if (found == wanted.end()) continue;
    const u32 number = found->second;
    wanted.erase(found);
    std::optional<std::vector<u16>> shapes = still_shapes(sprite);
    if (!shapes) continue;
    icons.emplace_back(number, std::move(*shapes));
  }
  const auto two_shapes = std::ranges::count_if(icons, [](const auto& icon) { return icon.second.size() >= 2; });
  if (static_cast<usize>(two_shapes) < FEWEST_ICONS) return std::unexpected(Refusal::NotIconMovie);
  const std::unordered_map<u16, usize>& definitions = movie->shape_counts();
  std::erase_if(icons, [&](const auto& icon) {
    return !std::ranges::all_of(icon.second, [&](u16 shape) {
      const auto used = uses->find(shape);
      const auto defined = definitions.find(shape);
      return used != uses->end() && used->second == 1 && defined != definitions.end() && defined->second == 1;
    });
  });
  return Icons{.movie = std::move(*movie), .icons = std::move(icons)};
}

}  // namespace detail

std::optional<std::string_view> key_label(u8 virtual_key) {
  static constexpr std::string_view LETTERS = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
  static constexpr std::string_view DIGITS = "0123456789";
  switch (virtual_key) {
    case 0x01: return "LMB";
    case 0x02: return "RMB";
    case 0x04: return "MMB";
    case 0x05: return "M4";
    case 0x06: return "M5";
    case pad::VK_BACK: return "⌫";
    case pad::VK_TAB: return "Tab";
    case pad::VK_RETURN: return "↵";
    case 0x10: case 0xA0: case 0xA1: return "Shift";
    case 0x11: case 0xA2: case 0xA3: return "Ctrl";
    case 0x12: case 0xA4: case 0xA5: return "Alt";
    case 0x14: return "Caps";
    case pad::VK_ESCAPE: return "Esc";
    case 0x20: return "Space";
    case 0x21: return "PgUp";
    case 0x22: return "PgDn";
    case 0x23: return "End";
    case 0x24: return "Home";
    case pad::VK_LEFT: return "←";
    case pad::VK_UP: return "↑";
    case pad::VK_RIGHT: return "→";
    case pad::VK_DOWN: return "↓";
    case 0x2D: return "Ins";
    case 0x2E: return "Del";
    case 0x70: return "F1";
    case 0x71: return "F2";
    case 0x72: return "F3";
    case 0x73: return "F4";
    case 0x74: return "F5";
    case 0x75: return "F6";
    case 0x76: return "F7";
    case 0x77: return "F8";
    case 0x78: return "F9";
    case 0x79: return "F10";
    case 0x7A: return "F11";
    case 0x7B: return "F12";
    default: break;
  }
  if (virtual_key >= '0' && virtual_key <= '9') return DIGITS.substr(static_cast<usize>(virtual_key - '0'), 1);
  if (virtual_key >= 'A' && virtual_key <= 'Z') {
    // As the player's keyboard prints it (use_printed_letters).
    const std::array<u8, 26>* printed = g_printed.load(std::memory_order_acquire);
    const u8 letter = printed != nullptr ? (*printed)[static_cast<usize>(virtual_key - 'A')] : virtual_key;
    const usize at = static_cast<u8>(letter - 'A');
    if (at >= LETTERS.size()) return std::nullopt;
    return LETTERS.substr(at, 1);
  }
  return std::nullopt;
}

bool use_printed_letters(const std::array<u8, 26>& printed) {
  const auto* mine = new std::array<u8, 26>(printed);
  const std::array<u8, 26>* none = nullptr;
  if (g_printed.compare_exchange_strong(none, mine, std::memory_order_acq_rel)) return true;
  delete mine;
  return false;
}

bool use_bound_keys(BoundKeys keys) {
  const auto* mine = new BoundKeys(std::move(keys));
  const BoundKeys* none = nullptr;
  if (g_bound.compare_exchange_strong(none, mine, std::memory_order_acq_rel)) return true;
  delete mine;
  return false;
}

std::expected<std::vector<u8>, Refusal> key_caps(std::span<const u8> movie, const GlyphSource& glyph) {
  return detail::key_caps_with(movie, glyph, g_bound.load(std::memory_order_acquire));
}

namespace detail {

std::span<const Icon> icons() noexcept { return ICONS; }

std::optional<std::span<const PadControl>> controls(u32 number) noexcept {
  for (const Icon& icon : ICONS) {
    if (icon.number == number) return icon.controls;
  }
  return std::nullopt;
}

std::optional<std::vector<std::string_view>> labels_for(const BoundKeys* bound, std::span<const PadControl> list) {
  std::vector<std::string_view> labels;
  labels.reserve(list.size());
  for (const PadControl control : list) {
    std::optional<std::string_view> found;
    if (bound != nullptr) {
      for (const auto& [bound_to, keys] : *bound) {
        if (bound_to != control) continue;
        for (const u8 key : keys) {
          found = key_label(key);
          if (found) break;
        }
        if (found) break;
      }
    } else {
      found = key_label(pad::fallback_key(control));
    }
    if (!found) return std::nullopt;
    labels.push_back(*found);
  }
  return labels;
}

Contour<Point> cap() {
  const i32 low = CAP_MARGIN_TWIPS, high = CELL_TWIPS - CAP_MARGIN_TWIPS;
  const i32 near_edge = low + CAP_RADIUS_TWIPS, far_edge = high - CAP_RADIUS_TWIPS;
  const auto line = [](i32 x, i32 y) { return Edge<Point>::line(Point{x, y}); };
  const auto corner = [](i32 cx, i32 cy, i32 x, i32 y) { return Edge<Point>::curved(Point{cx, cy}, Point{x, y}); };
  return Contour<Point>{
      .start = Point{near_edge, low},
      .edges =
          {
              line(far_edge, low),
              corner(high, low, high, near_edge),
              line(high, far_edge),
              corner(high, high, far_edge, high),
              line(near_edge, high),
              corner(low, high, low, far_edge),
              line(low, near_edge),
              corner(low, low, near_edge, low),
          },
  };
}

std::optional<std::vector<Contour<Point>>> label(std::span<const std::string_view> keys,
                                                 const std::unordered_map<char32_t, Glyph>& glyphs) {
  std::vector<std::string> rows;
  if (keys.size() == 4) {
    rows.push_back(std::string(keys[0]) + std::string(keys[1]));
    rows.push_back(std::string(keys[2]) + std::string(keys[3]));
  } else {
    std::string all;
    for (const std::string_view key : keys) all += key;
    rows.push_back(std::move(all));
  }
  // Each row's contours, x from the row's start, y down from the first
  // row's baseline.
  std::vector<std::vector<Contour<EmPoint>>> placed;
  double down = 0.0;
  std::vector<char32_t> characters;
  for (const std::string& row : rows) {
    std::vector<Contour<EmPoint>> contours;
    double pen = 0.0;
    characters.clear();
    characters_of(row, characters);
    for (const char32_t character : characters) {
      const auto glyph = glyphs.find(character);
      if (glyph == glyphs.end()) return std::nullopt;
      const auto place = [pen, down](EmPoint p) { return EmPoint{p[0] + pen, down - p[1]}; };
      for (const Contour<EmPoint>& contour : glyph->second.contours) contours.push_back(contour.map(place));
      pen += glyph->second.advance_ems;
    }
    placed.push_back(std::move(contours));
    down += ROW_EMS;
  }
  constexpr double MOST = std::numeric_limits<double>::max();
  constexpr double LEAST = std::numeric_limits<double>::lowest();
  // Rust's f64::min and f64::max: the other one when one is NaN.
  const auto lesser = [](double a, double b) { return std::isnan(a) ? b : std::isnan(b) ? a : (b < a ? b : a); };
  const auto greater = [](double a, double b) { return std::isnan(a) ? b : std::isnan(b) ? a : (b > a ? b : a); };
  const auto extent = [&](const std::vector<Contour<EmPoint>>& contours, usize axis) {
    std::pair<double, double> found{MOST, LEAST};
    for (const Contour<EmPoint>& contour : contours) {
      for (const EmPoint& point : contour.points()) {
        found.first = lesser(found.first, point[axis]);
        found.second = greater(found.second, point[axis]);
      }
    }
    return found;
  };
  std::vector<std::pair<double, double>> widths, heights;
  for (const auto& row : placed) {
    widths.push_back(extent(row, 0));
    heights.push_back(extent(row, 1));
  }
  double widest = 0.0, tallest_row = 0.0;
  for (const auto& [low, high] : widths) widest = greater(widest, high - low);
  for (const auto& [low, high] : heights) tallest_row = greater(tallest_row, high - low);
  double top = MOST, bottom = LEAST;
  for (const auto& [low, high] : heights) {
    top = lesser(top, low);
    bottom = greater(bottom, high);
  }
  if (!(widest > 0.0 && tallest_row > 0.0)) return std::nullopt;
  const double room = static_cast<double>(CELL_TWIPS - 2 * LABEL_MARGIN_TWIPS);
  const double scale = lesser(lesser(room / widest, room / (bottom - top)), TALLEST_ROW_TWIPS / tallest_row);
  const double middle = static_cast<double>(CELL_TWIPS) / 2.0;
  std::vector<Contour<Point>> contours;
  for (usize row = 0; row < placed.size(); ++row) {
    const double low = widths[row].first, high = widths[row].second;
    const auto twips = [=](EmPoint p) {
      return Point{rounded(middle + (p[0] - (low + high) / 2.0) * scale),
                   rounded(middle + (p[1] - (top + bottom) / 2.0) * scale)};
    };
    for (const Contour<EmPoint>& contour : placed[row]) contours.push_back(contour.map(twips));
  }
  return contours;
}

std::optional<u32> icon_number(std::span<const u8> name) {
  usize underscore = name.size();
  while (underscore > 0 && name[underscore - 1] != '_') --underscore;
  if (underscore == 0) return std::nullopt;
  const std::span<const u8> digits = name.subspan(underscore);
  if (digits.empty()) return std::nullopt;
  u64 value = 0;
  for (const u8 digit : digits) {
    if (digit < '0' || digit > '9') return std::nullopt;
    value = value * 10 + static_cast<u64>(digit - '0');
    if (value > std::numeric_limits<u32>::max()) return std::nullopt;
  }
  return static_cast<u32>(value);
}

std::expected<std::vector<u8>, Refusal> key_caps_with(std::span<const u8> bytes, const GlyphSource& glyph,
                                                      const BoundKeys* bound) {
  std::expected<Icons, Refusal> read = read_icons(bytes);
  if (!read) return std::unexpected(read.error());
  const gfx::Movie& movie = read->movie;
  const auto& icons = read->icons;
  // The font is asked for each character once.
  std::unordered_set<char32_t> asked;
  std::unordered_map<char32_t, Glyph> glyphs;
  std::vector<char32_t> characters;
  for (const auto& [number, shapes] : icons) {
    const auto list = controls(number);
    if (!list) continue;
    const auto labels = labels_for(bound, *list);
    if (!labels) continue;
    characters.clear();
    for (const std::string_view text : *labels) characters_of(text, characters);
    for (const char32_t character : characters) {
      if (!asked.insert(character).second) continue;
      if (std::optional<Glyph> found = glyph ? glyph(character) : std::nullopt)
        glyphs.emplace(character, std::move(*found));
    }
  }
  std::vector<gfx::ShapeBody> bodies;
  const auto drawn = [](u16 id, std::array<u8, 4> rgba, std::span<const Contour<Point>> contours) {
    return gfx::shape(id, rgba, contours);
  };
  for (const auto& [number, shapes] : icons) {
    // The back shape becomes the cap, the next one the label, and any
    // further ones nothing.
    if (shapes.size() < 2) continue;
    const auto list = controls(number);
    if (!list) continue;
    const auto keys = labels_for(bound, *list);
    if (!keys) continue;
    const auto outlines = label(*keys, glyphs);
    if (!outlines) continue;
    std::optional<gfx::ShapeBody> front = drawn(shapes[1], BLACK, *outlines);
    if (!front) continue;
    // Fill style 0, as the title's own shapes have it: with the cap's
    // colour as style 1, the first screen stayed black in one run.
    const Contour<Point> key_cap = cap();
    std::optional<gfx::ShapeBody> back = drawn(shapes[0], WHITE, std::span<const Contour<Point>>(&key_cap, 1));
    if (!back) return std::unexpected(Refusal::Unreadable);
    bodies.push_back(std::move(*back));
    bodies.push_back(std::move(*front));
    for (usize i = 2; i < shapes.size(); ++i) {
      std::optional<gfx::ShapeBody> empty = drawn(shapes[i], BLACK, {});
      if (!empty) return std::unexpected(Refusal::Unreadable);
      bodies.push_back(std::move(*empty));
    }
  }
  if (bodies.empty()) return std::unexpected(Refusal::NothingDrawn);
  std::optional<std::vector<u8>> replaced = movie.replace_shapes(bodies);
  if (!replaced) return std::unexpected(Refusal::Unreadable);
  return std::move(*replaced);
}

std::optional<std::vector<Contour<EmPoint>>> outline_contours(std::span<const u8> bytes) {
  constexpr u32 TT_PRIM_LINE = 1;
  constexpr u32 TT_PRIM_QSPLINE = 2;
  const auto word = [&](usize at) -> std::optional<u16> {
    if (at > bytes.size() || bytes.size() - at < 2) return std::nullopt;
    return static_cast<u16>(bytes[at] | (bytes[at + 1] << 8));
  };
  const auto dword = [&](usize at) -> std::optional<u32> {
    if (at > bytes.size() || bytes.size() - at < 4) return std::nullopt;
    return static_cast<u32>(bytes[at]) | (static_cast<u32>(bytes[at + 1]) << 8) |
           (static_cast<u32>(bytes[at + 2]) << 16) | (static_cast<u32>(bytes[at + 3]) << 24);
  };
  const auto fixed = [&](usize at) -> std::optional<double> {
    const std::optional<u32> raw = dword(at);
    if (!raw) return std::nullopt;
    return static_cast<double>(static_cast<i32>(*raw)) / 65536.0 / static_cast<double>(EM_PIXELS);
  };
  const auto point = [&](usize at) -> std::optional<EmPoint> {
    const std::optional<double> x = fixed(at);
    if (!x) return std::nullopt;
    const std::optional<double> y = fixed(at + 4);
    if (!y) return std::nullopt;
    return EmPoint{*x, *y};
  };
  std::vector<Contour<EmPoint>> found;
  usize at = 0;
  while (at < bytes.size()) {
    const std::optional<u32> size = dword(at);
    if (!size || *size < 16 || *size > bytes.size() - at) return std::nullopt;
    const usize end = at + *size;
    const std::optional<EmPoint> start = point(at + 8);
    if (!start) return std::nullopt;
    std::vector<Edge<EmPoint>> edges;
    EmPoint from = *start;
    usize record = at + 16;
    while (record < end) {
      const std::optional<u16> kind = word(record);
      if (!kind) return std::nullopt;
      const std::optional<u16> count = word(record + 2);
      if (!count) return std::nullopt;
      const usize next = record + 4 + static_cast<usize>(*count) * 8;
      if (next > end) return std::nullopt;
      std::vector<EmPoint> points;
      points.reserve(*count);
      for (usize i = 0; i < *count; ++i) {
        const std::optional<EmPoint> p = point(record + 4 + i * 8);
        if (!p) return std::nullopt;
        points.push_back(*p);
      }
      if (*kind == TT_PRIM_LINE) {
        for (const EmPoint& to : points) edges.push_back(Edge<EmPoint>::line(to));
      } else if (*kind == TT_PRIM_QSPLINE) {
        // A spline's points are controls, each curve ending midway to the
        // next control, and the last point is the last end.
        for (usize i = 0; i + 1 < points.size(); ++i) {
          const EmPoint control = points[i], following = points[i + 1];
          const EmPoint to = i + 2 == points.size()
                                 ? following
                                 : EmPoint{(control[0] + following[0]) / 2.0, (control[1] + following[1]) / 2.0};
          edges.push_back(Edge<EmPoint>::curved(control, to));
        }
      } else {
        return std::nullopt;
      }
      if (!edges.empty()) from = edges.back().to;
      record = next;
    }
    if (from != *start) edges.push_back(Edge<EmPoint>::line(*start));
    found.push_back(Contour<EmPoint>{.start = *start, .edges = std::move(edges)});
    at = end;
  }
  return found;
}

}  // namespace detail

}  // namespace larp::game::prompts

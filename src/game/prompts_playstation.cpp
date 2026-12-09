// PlayStation prompts in place of the title's Xbox button pictures (port of
// larp-game prompts/playstation.rs of the released Rust build, 06c7b857).
//
// A, B, X and Y become cross, circle, square and triangle outlines. Shoulders
// and triggers become tags reading L1, R1, L2 and R2. Stick clicks read L3 and
// R3 in a plain disc. View becomes the touchpad, Menu the Options button, and
// the direction pad four separate arrows (pressed bright, idle dim).
#include "larp/game/prompts.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "larp/core/log.h"

namespace larp::game::prompts {

namespace {

using Twips = std::array<double, 2>;
using Room = std::array<double, 4>;  // left, top, right, bottom
using Rgba = std::array<u8, 4>;

constexpr i32 kCellTwips = 1280;
constexpr Twips kCellMiddle = {static_cast<double>(kCellTwips) / 2.0, static_cast<double>(kCellTwips) / 2.0};

constexpr double kFrac1Sqrt2 = 1.0 / std::numbers::sqrt2;
constexpr double kTau = 2.0 * std::numbers::pi;

constexpr double kLetterInDisc = 0.46;
constexpr std::array<double, 2> kCircle = {0.715, 0.105};
constexpr std::array<double, 2> kTriangle = {0.755, 0.12};
constexpr std::array<double, 2> kSquare = {0.62, 0.10};
constexpr std::array<double, 2> kCross = {0.63, 0.12};
constexpr double kTriangleHeight = 0.9;
constexpr double kTriangleRaise = 0.11;
constexpr std::array<double, 2> kStickLettering = {0.71, 0.46};
constexpr double kTouchpadTop = 1.2;
constexpr double kTouchpadBottom = 1.0;
constexpr double kTouchpadHeight = 0.5;
constexpr double kTouchpadBow = 0.06;
constexpr std::array<double, 2> kOptionsPill = {0.32, 0.544};
constexpr std::array<double, 3> kOptionsLines = {0.48, 0.096, 0.08};
constexpr double kOptionsGap = 0.112;
constexpr double kTagHeight = 1.0 / 0.56;
constexpr double kTagWidth = 1.2;
constexpr double kTagCorner = 0.2;
constexpr std::array<double, 2> kTagLettering = {0.76, 0.56};
constexpr double kBumperTag = 1.5;
constexpr double kDpadReach = 0.45;
constexpr double kDpadWidth = 0.28;
constexpr double kDpadGap = 0.05;
constexpr Rgba kDpadPressed = {0xFF, 0xFF, 0xFF, 0xFF};
constexpr Rgba kDpadIdle = {0x8A, 0x8A, 0x8A, 0xFF};
constexpr double kTagRing = 0.09;
constexpr double kTouchpadRing = 0.06;
constexpr double kReadable = 96.0;

enum class Symbol : u8 { Cross, Circle, Square, Triangle };

struct Redraw {
  enum class Kind : u8 { Face, Bumper, Trigger, Stick, Touchpad, Options, Dpad };
  Kind kind = Kind::Face;
  Symbol face = Symbol::Cross;
  std::string_view text;
  std::span<const PadControl> dpad;
};

std::optional<Redraw> redraw_of(std::span<const PadControl> ctrls) noexcept {
  using C = PadControl;
  if (ctrls.size() == 1) {
    switch (ctrls[0]) {
      case C::A: return Redraw{.kind = Redraw::Kind::Face, .face = Symbol::Cross};
      case C::B: return Redraw{.kind = Redraw::Kind::Face, .face = Symbol::Circle};
      case C::X: return Redraw{.kind = Redraw::Kind::Face, .face = Symbol::Square};
      case C::Y: return Redraw{.kind = Redraw::Kind::Face, .face = Symbol::Triangle};
      case C::LeftShoulder: return Redraw{.kind = Redraw::Kind::Bumper, .text = "L1"};
      case C::RightShoulder: return Redraw{.kind = Redraw::Kind::Bumper, .text = "R1"};
      case C::LeftTrigger: return Redraw{.kind = Redraw::Kind::Trigger, .text = "L2"};
      case C::RightTrigger: return Redraw{.kind = Redraw::Kind::Trigger, .text = "R2"};
      case C::LeftStick: return Redraw{.kind = Redraw::Kind::Stick, .text = "L3"};
      case C::RightStick: return Redraw{.kind = Redraw::Kind::Stick, .text = "R3"};
      case C::View: return Redraw{.kind = Redraw::Kind::Touchpad};
      case C::Menu: return Redraw{.kind = Redraw::Kind::Options};
      default: break;
    }
  }
  const auto is_dpad = [](PadControl c) {
    return c == C::Up || c == C::Down || c == C::Left || c == C::Right;
  };
  if (!ctrls.empty() && std::ranges::all_of(ctrls, is_dpad)) {
    return Redraw{.kind = Redraw::Kind::Dpad, .dpad = ctrls};
  }
  return std::nullopt;
}

double turning(std::span<const Twips> pts) noexcept {
  double sum = 0.0;
  for (usize i = 0; i < pts.size(); ++i) {
    const Twips a = pts[i];
    const Twips b = pts[(i + 1) % pts.size()];
    sum += a[0] * b[1] - b[0] * a[1];
  }
  return sum;
}

gfx::Contour<Twips> polygon(std::span<const Twips> input, bool filled) {
  std::vector<Twips> pts(input.begin(), input.end());
  if ((turning(pts) > 0.0) != filled) std::reverse(pts.begin(), pts.end());
  gfx::Contour<Twips> c;
  c.start = pts[0];
  c.edges.reserve(pts.size());
  for (usize i = 1; i < pts.size(); ++i) c.edges.push_back(gfx::Edge<Twips>::line(pts[i]));
  c.edges.push_back(gfx::Edge<Twips>::line(pts[0]));
  return c;
}

gfx::Contour<Twips> circle(Twips middle, double radius, bool filled) {
  constexpr u32 kCurves = 8;
  const double step = kTau / static_cast<double>(kCurves) * (filled ? 1.0 : -1.0);
  const double reach = radius / std::cos(step / 2.0);
  const auto at = [&](double angle, double from) -> Twips {
    return {middle[0] + from * std::cos(angle), middle[1] + from * std::sin(angle)};
  };
  gfx::Contour<Twips> c;
  c.start = at(0.0, radius);
  c.edges.reserve(kCurves);
  for (u32 i = 1; i <= kCurves; ++i) {
    const Twips ctrl = at((static_cast<double>(i) - 0.5) * step, reach);
    const Twips to = (i == kCurves) ? c.start : at(static_cast<double>(i) * step, radius);
    c.edges.push_back(gfx::Edge<Twips>::curved(ctrl, to));
  }
  return c;
}

std::array<Twips, 3> triangle_corners(Twips middle, double width) noexcept {
  const double height = width * kTriangleHeight;
  const double x = middle[0];
  const double y = middle[1] - height * kTriangleRaise;
  return {{
      {x, y - height / 2.0},
      {x + width / 2.0, y + height / 2.0},
      {x - width / 2.0, y + height / 2.0},
  }};
}

std::array<Twips, 3> inset_triangle(const std::array<Twips, 3>& corners, double by) noexcept {
  const auto len = [](Twips a, Twips b) { return std::hypot(a[0] - b[0], a[1] - b[1]); };
  const std::array<double, 3> sides = {len(corners[1], corners[2]), len(corners[2], corners[0]),
                                       len(corners[0], corners[1])};
  const double perim = sides[0] + sides[1] + sides[2];
  Twips centre = {0.0, 0.0};
  for (usize axis = 0; axis < 2; ++axis) {
    centre[axis] = (sides[0] * corners[0][axis] + sides[1] * corners[1][axis] + sides[2] * corners[2][axis]) / perim;
  }
  const double inradius = std::fabs(turning(corners)) / perim;
  const double scale = (inradius - by) / inradius;
  std::array<Twips, 3> out{};
  for (usize i = 0; i < 3; ++i) {
    out[i][0] = centre[0] + (corners[i][0] - centre[0]) * scale;
    out[i][1] = centre[1] + (corners[i][1] - centre[1]) * scale;
  }
  return out;
}

std::vector<gfx::Contour<Twips>> face_symbol(Symbol sym, Twips middle, double disc) {
  const auto shares = sym == Symbol::Cross     ? kCross
                      : sym == Symbol::Circle  ? kCircle
                      : sym == Symbol::Square  ? kSquare
                                               : kTriangle;
  const double size = shares[0] * disc;
  const double stroke = shares[1] * disc;
  const double x = middle[0], y = middle[1];

  switch (sym) {
    case Symbol::Cross: {
      const double half = stroke / 2.0;
      const double reach = size * kFrac1Sqrt2 - half;
      const std::array<Twips, 12> plus = {{
          {half, reach},    {half, half},    {reach, half},  {reach, -half},
          {half, -half},    {half, -reach},  {-half, -reach}, {-half, -half},
          {-reach, -half},  {-reach, half},  {-half, half},  {-half, reach},
      }};
      std::array<Twips, 12> turned{};
      for (usize i = 0; i < 12; ++i) {
        turned[i] = {x + (plus[i][0] - plus[i][1]) * kFrac1Sqrt2, y + (plus[i][0] + plus[i][1]) * kFrac1Sqrt2};
      }
      return {polygon(turned, true)};
    }
    case Symbol::Circle: {
      const double r = size / 2.0;
      return {circle(middle, r, true), circle(middle, r - stroke, false)};
    }
    case Symbol::Square: {
      const auto sq = [&](double h) -> std::array<Twips, 4> {
        return {{{x - h, y - h}, {x + h, y - h}, {x + h, y + h}, {x - h, y + h}}};
      };
      return {polygon(sq(size / 2.0), true), polygon(sq(size / 2.0 - stroke), false)};
    }
    case Symbol::Triangle: {
      const auto corners = triangle_corners(middle, size);
      return {polygon(corners, true), polygon(inset_triangle(corners, stroke), false)};
    }
  }
  return {};
}

gfx::Contour<Twips> touchpad_grown(Twips middle, double frame, double grow) {
  const double x = middle[0], y = middle[1];
  const double top = y - frame * kTouchpadHeight / 2.0 - grow;
  const double bottom = y + frame * kTouchpadHeight / 2.0 + grow;
  const double wide = frame * kTouchpadTop / 2.0 + grow;
  const double narrow = frame * kTouchpadBottom / 2.0 + grow;
  const Twips start = {x - wide, top};
  return gfx::Contour<Twips>{
      .start = start,
      .edges = {
          gfx::Edge<Twips>::line({x + wide, top}),
          gfx::Edge<Twips>::line({x + narrow, bottom}),
          gfx::Edge<Twips>::curved({x, bottom + 2.0 * frame * kTouchpadBow}, {x - narrow, bottom}),
          gfx::Edge<Twips>::line(start),
      },
  };
}

gfx::Contour<Twips> reversed(const gfx::Contour<Twips>& c) {
  std::vector<Twips> pts;
  pts.reserve(c.edges.size() + 1);
  pts.push_back(c.start);
  for (const auto& e : c.edges) pts.push_back(e.to);

  gfx::Contour<Twips> out;
  out.start = pts.back();
  out.edges.reserve(c.edges.size());
  for (usize i = c.edges.size(); i-- > 0;) {
    const auto& e = c.edges[i];
    if (e.curve) {
      out.edges.push_back(gfx::Edge<Twips>::curved(e.control, pts[i]));
    } else {
      out.edges.push_back(gfx::Edge<Twips>::line(pts[i]));
    }
  }
  return out;
}

std::vector<gfx::Contour<Twips>> ring(gfx::Contour<Twips> outline, const gfx::Contour<Twips>& shrunk) {
  return {std::move(outline), reversed(shrunk)};
}

gfx::Contour<Twips> rounded_box(Twips middle, std::array<double, 2> half, double radius) {
  const double x = middle[0], y = middle[1];
  const double left = x - half[0], right = x + half[0], top = y - half[1], bottom = y + half[1];
  const Twips start = {left + radius, top};
  return gfx::Contour<Twips>{
      .start = start,
      .edges = {
          gfx::Edge<Twips>::line({right - radius, top}),
          gfx::Edge<Twips>::curved({right, top}, {right, top + radius}),
          gfx::Edge<Twips>::line({right, bottom - radius}),
          gfx::Edge<Twips>::curved({right, bottom}, {right - radius, bottom}),
          gfx::Edge<Twips>::line({left + radius, bottom}),
          gfx::Edge<Twips>::curved({left, bottom}, {left, bottom - radius}),
          gfx::Edge<Twips>::line({left, top + radius}),
          gfx::Edge<Twips>::curved({left, top}, start),
      },
  };
}

std::vector<gfx::Contour<Twips>> options_button(Twips middle, double frame) {
  const double x = middle[0], y = middle[1];
  const double pill_w = kOptionsPill[0] * frame, pill_h = kOptionsPill[1] * frame;
  const double w = kOptionsLines[0] * frame, t = kOptionsLines[1] * frame, g = kOptionsLines[2] * frame;
  const double lines_h = 3.0 * t + 2.0 * g;
  const double top = y - (lines_h + kOptionsGap * frame + pill_h) / 2.0;
  std::vector<gfx::Contour<Twips>> out;
  out.reserve(4);
  for (u32 i = 0; i < 3; ++i) {
    const double upper = top + static_cast<double>(i) * (t + g);
    const std::array<Twips, 4> bar = {{{x - w / 2.0, upper}, {x + w / 2.0, upper}, {x + w / 2.0, upper + t},
                                       {x - w / 2.0, upper + t}}};
    out.push_back(polygon(bar, true));
  }
  const Twips pill_mid = {x, top + lines_h + kOptionsGap * frame + pill_h / 2.0};
  out.push_back(rounded_box(pill_mid, {pill_w / 2.0, pill_h / 2.0}, pill_w / 2.0));
  return out;
}

gfx::Contour<Twips> dpad_arrow(Twips middle, double frame, PadControl dir) {
  const double reach = kDpadReach * frame;
  const double half = kDpadWidth * frame / 2.0;
  const double gap = kDpadGap * frame;
  const std::array<Twips, 5> up = {{{-half, -reach}, {half, -reach}, {half, -gap - half}, {0.0, -gap},
                                    {-half, -gap - half}}};
  std::array<Twips, 5> pts{};
  for (usize i = 0; i < 5; ++i) {
    const double u = up[i][0], v = up[i][1];
    Twips r = {u, v};
    if (dir == PadControl::Right) r = {-v, u};
    else if (dir == PadControl::Down) r = {-u, -v};
    else if (dir == PadControl::Left) r = {v, -u};
    pts[i] = {middle[0] + r[0], middle[1] + r[1]};
  }
  return polygon(pts, true);
}

Twips room_middle(Room r) noexcept { return {(r[0] + r[2]) / 2.0, (r[1] + r[3]) / 2.0}; }

struct SetRow {
  std::vector<std::vector<gfx::Contour<EmPoint>>> chars;
  Room room{};
};

std::optional<SetRow> set_row(std::string_view text, const std::unordered_map<char32_t, Glyph>& glyphs) {
  double pen = 0.0;
  SetRow out;
  Room room = {std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
               std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest()};
  for (const char ch : text) {
    const auto it = glyphs.find(static_cast<char32_t>(static_cast<unsigned char>(ch)));
    if (it == glyphs.end()) return std::nullopt;
    const auto place = [pen](EmPoint p) -> EmPoint { return {p[0] + pen, -p[1]}; };
    std::vector<gfx::Contour<EmPoint>> placed;
    placed.reserve(it->second.contours.size());
    for (const auto& c : it->second.contours) {
      auto moved = c.map(place);
      for (const EmPoint& p : moved.points()) {
        room[0] = std::min(room[0], p[0]);
        room[1] = std::min(room[1], p[1]);
        room[2] = std::max(room[2], p[0]);
        room[3] = std::max(room[3], p[1]);
      }
      placed.push_back(std::move(moved));
    }
    out.chars.push_back(std::move(placed));
    pen += it->second.advance_ems;
  }
  if (room[2] <= room[0] || room[3] <= room[1]) return std::nullopt;
  out.room = room;
  return out;
}

std::optional<std::vector<std::vector<gfx::Contour<Twips>>>> lettering(
    std::string_view text, const std::unordered_map<char32_t, Glyph>& glyphs, Room room) {
  const auto row = set_row(text, glyphs);
  if (!row) return std::nullopt;
  const double scale =
      std::min((room[2] - room[0]) / (row->room[2] - row->room[0]), (room[3] - room[1]) / (row->room[3] - row->room[1]));
  const Twips to = room_middle(room), from = room_middle(row->room);
  const auto place = [=](EmPoint p) -> Twips {
    return {to[0] + (p[0] - from[0]) * scale, to[1] + (p[1] - from[1]) * scale};
  };
  std::vector<std::vector<gfx::Contour<Twips>>> out;
  out.reserve(row->chars.size());
  for (const auto& ch : row->chars) {
    std::vector<gfx::Contour<Twips>> moved;
    moved.reserve(ch.size());
    for (const auto& c : ch) moved.push_back(c.map(place));
    out.push_back(std::move(moved));
  }
  return out;
}

std::vector<gfx::Contour<gfx::Point>> rounded(std::span<const gfx::Contour<Twips>> contours) {
  std::vector<gfx::Contour<gfx::Point>> out;
  out.reserve(contours.size());
  for (const auto& c : contours) {
    out.push_back(c.map([](Twips p) {
      return gfx::Point{static_cast<i32>(std::llround(p[0])), static_cast<i32>(std::llround(p[1]))};
    }));
  }
  return out;
}

struct TagLayout {
  gfx::Contour<Twips> box;
  Room letter_room{};
  gfx::Contour<Twips> shrunk;
};

TagLayout make_tag(Room frame, double letters, double scale) {
  const double base_h = std::min(letters * kTagHeight, frame[3] - frame[1]);
  const double base_w = std::min(base_h * kTagWidth, frame[2] - frame[0]);
  const double width = base_w * scale;
  const double height = base_h * scale;
  const Twips mid = room_middle(frame);
  const double corner = height * kTagCorner;
  const double band = height * kTagRing;
  const double w = width * kTagLettering[0] / 2.0;
  const double h = height * kTagLettering[1] / 2.0;
  return TagLayout{
      .box = rounded_box(mid, {width / 2.0, height / 2.0}, corner),
      .letter_room = {mid[0] - w, mid[1] - h, mid[0] + w, mid[1] + h},
      .shrunk = rounded_box(mid, {width / 2.0 - band, height / 2.0 - band}, std::max(corner - band, 0.0)),
  };
}

double lightness(Rgba c) noexcept {
  return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]);
}

Rgba tag_fill(Rgba letters, std::span<const Rgba> colours) noexcept {
  Rgba best = letters;
  double best_diff = -1.0;
  for (const Rgba c : colours) {
    const double diff = std::fabs(lightness(c) - lightness(letters));
    if (diff > best_diff) {
      best_diff = diff;
      best = c;
    }
  }
  if (best_diff >= kReadable) return best;
  return lightness(letters) < 128.0 ? Rgba{0xFF, 0xFF, 0xFF, 0xFF} : Rgba{0, 0, 0, 0xFF};
}

std::optional<std::pair<Room, Rgba>> shape_look(const gfx::Movie& movie, u16 id) {
  const auto look = movie.shape_look(id);
  if (!look || !look->rgba) return std::nullopt;
  const Room r = {static_cast<double>(look->low.x), static_cast<double>(look->low.y),
                  static_cast<double>(look->high.x), static_cast<double>(look->high.y)};
  if (r[2] <= r[0] || r[3] <= r[1]) return std::nullopt;
  return std::make_pair(r, *look->rgba);
}

std::vector<gfx::Contour<Twips>> concat_chars(const std::vector<std::vector<gfx::Contour<Twips>>>& chars) {
  std::vector<gfx::Contour<Twips>> out;
  for (const auto& ch : chars) out.insert(out.end(), ch.begin(), ch.end());
  return out;
}

std::optional<std::vector<gfx::ShapeBody>> redrawn(const gfx::Movie& movie, const Redraw& r,
                                                   std::span<const u16> shapes,
                                                   const std::unordered_map<char32_t, Glyph>& glyphs,
                                                   std::optional<double> stick_disc) {
  if (shapes.size() < 2) return std::nullopt;
  const u16 back = shapes.front(), front = shapes.back();
  const auto back_look = shape_look(movie, back);
  const auto front_look = shape_look(movie, front);
  if (!back_look || !front_look) return std::nullopt;
  const auto& [frame, frame_rgba] = *back_look;
  const auto& [room, rgba] = *front_look;

  const double disc = (room[3] - room[1]) / kLetterInDisc;
  const double across = std::min(frame[2] - frame[0], frame[3] - frame[1]);

  const auto append_empty_between = [&](std::vector<gfx::ShapeBody>& dst, usize start, usize end) -> bool {
    for (usize i = start; i < end; ++i) {
      auto body = gfx::shape(shapes[i], rgba, {});
      if (!body) return false;
      dst.push_back(std::move(*body));
    }
    return true;
  };

  std::vector<gfx::ShapeBody> bodies;
  switch (r.kind) {
    case Redraw::Kind::Face: {
      const auto sym = face_symbol(r.face, room_middle(frame), disc);
      auto b = gfx::shape(front, rgba, rounded(sym));
      if (!b) return std::nullopt;
      bodies.push_back(std::move(*b));
      return bodies;
    }
    case Redraw::Kind::Stick: {
      const double d = stick_disc.value_or(across);
      const double w = kStickLettering[0] * d / 2.0, h = kStickLettering[1] * d / 2.0;
      const Room lroom = {kCellMiddle[0] - w, kCellMiddle[1] - h, kCellMiddle[0] + w, kCellMiddle[1] + h};
      const auto chars = lettering(r.text, glyphs, lroom);
      if (!chars) return std::nullopt;
      const std::array<gfx::Contour<Twips>, 1> disc_c = {circle(kCellMiddle, d / 2.0, true)};
      auto b0 = gfx::shape(back, frame_rgba, rounded(disc_c));
      auto b1 = gfx::shape(front, rgba, rounded(concat_chars(*chars)));
      if (!b0 || !b1) return std::nullopt;
      bodies.push_back(std::move(*b0));
      bodies.push_back(std::move(*b1));
      if (!append_empty_between(bodies, 1, shapes.size() - 1)) return std::nullopt;
      return bodies;
    }
    case Redraw::Kind::Touchpad: {
      const auto sil = touchpad_grown(room_middle(frame), across, 0.0);
      const auto shrunk = touchpad_grown(room_middle(frame), across, -across * kTouchpadRing);
      const auto outline = ring(sil, shrunk);
      const std::array<gfx::Contour<Twips>, 1> sil_arr = {sil};
      auto b0 = gfx::shape(back, frame_rgba, rounded(sil_arr));
      if (!b0) return std::nullopt;
      bodies.push_back(std::move(*b0));
      if (!append_empty_between(bodies, 1, shapes.size() - 1)) return std::nullopt;
      auto b1 = gfx::shape(front, rgba, rounded(outline));
      if (!b1) return std::nullopt;
      bodies.push_back(std::move(*b1));
      return bodies;
    }
    case Redraw::Kind::Options: {
      const auto btn = options_button(room_middle(frame), across);
      auto b0 = gfx::shape(back, frame_rgba, rounded(btn));
      if (!b0) return std::nullopt;
      bodies.push_back(std::move(*b0));
      if (!append_empty_between(bodies, 1, shapes.size() - 1)) return std::nullopt;
      auto b1 = gfx::shape(front, rgba, {});
      if (!b1) return std::nullopt;
      bodies.push_back(std::move(*b1));
      return bodies;
    }
    case Redraw::Kind::Dpad: {
      constexpr std::array<PadControl, 4> kDirs = {PadControl::Up, PadControl::Right, PadControl::Down,
                                                   PadControl::Left};
      std::vector<gfx::Contour<Twips>> idle, active;
      for (const PadControl dir : kDirs) {
        const bool on = std::ranges::find(r.dpad, dir) != r.dpad.end();
        (on ? active : idle).push_back(dpad_arrow(kCellMiddle, static_cast<double>(kCellTwips), dir));
      }
      auto b0 = gfx::shape(back, kDpadIdle, rounded(idle));
      if (!b0) return std::nullopt;
      bodies.push_back(std::move(*b0));
      if (!append_empty_between(bodies, 1, shapes.size() - 1)) return std::nullopt;
      auto b1 = gfx::shape(front, kDpadPressed, rounded(active));
      if (!b1) return std::nullopt;
      bodies.push_back(std::move(*b1));
      return bodies;
    }
    case Redraw::Kind::Bumper: {
      const TagLayout t = make_tag(frame, room[3] - room[1], kBumperTag);
      const auto chars = lettering(r.text, glyphs, t.letter_room);
      if (!chars) return std::nullopt;
      const auto outline = ring(t.box, t.shrunk);
      const std::array<gfx::Contour<Twips>, 1> box_arr = {t.box};
      auto b0 = gfx::shape(back, frame_rgba, rounded(box_arr));
      auto b1 = gfx::shape(front, rgba, rounded(concat_chars(*chars)));
      if (!b0 || !b1) return std::nullopt;
      bodies.push_back(std::move(*b0));
      bodies.push_back(std::move(*b1));
      if (shapes.size() > 2) {
        auto b2 = gfx::shape(shapes[1], rgba, rounded(outline));
        if (!b2) return std::nullopt;
        bodies.push_back(std::move(*b2));
        if (!append_empty_between(bodies, 2, shapes.size() - 1)) return std::nullopt;
      }
      return bodies;
    }
    case Redraw::Kind::Trigger: {
      if (shapes.size() < 3) return std::nullopt;
      const u16 next = shapes[shapes.size() - 2];
      const auto next_look = shape_look(movie, next);
      if (!next_look) return std::nullopt;
      struct Slot {
        u16 id;
        Room r;
        Rgba c;
      };
      std::array<Slot, 2> pair = {{{next, next_look->first, next_look->second}, {front, room, rgba}}};
      if (room_middle(pair[1].r)[0] < room_middle(pair[0].r)[0]) std::swap(pair[0], pair[1]);
      const double letters = std::max(next_look->first[3], room[3]) - std::min(next_look->first[1], room[1]);
      const TagLayout t = make_tag(frame, letters, 1.0);
      const auto chars = lettering(r.text, glyphs, t.letter_room);
      if (!chars || chars->size() != 2) return std::nullopt;

      const usize rest_count = shapes.size() - 3;
      const std::array<gfx::Contour<Twips>, 1> box_arr = {t.box};
      if (rest_count > 0) {
        const u16 body_id = shapes[1];
        const auto body_look = shape_look(movie, body_id);
        const Rgba body_rgba = body_look ? body_look->second : frame_rgba;
        const std::array<Rgba, 2> pal = {body_rgba, frame_rgba};
        const Rgba fill = tag_fill(pair[0].c, pal);
        const Rgba edge = (fill == frame_rgba) ? body_rgba : frame_rgba;
        const std::array<gfx::Contour<Twips>, 1> shrunk_arr = {t.shrunk};
        auto b0 = gfx::shape(back, edge, rounded(box_arr));
        auto b1 = gfx::shape(body_id, fill, rounded(shrunk_arr));
        if (!b0 || !b1) return std::nullopt;
        bodies.push_back(std::move(*b0));
        bodies.push_back(std::move(*b1));
      } else {
        const std::array<Rgba, 1> pal = {frame_rgba};
        auto b0 = gfx::shape(back, tag_fill(pair[0].c, pal), rounded(box_arr));
        if (!b0) return std::nullopt;
        bodies.push_back(std::move(*b0));
      }
      auto bl = gfx::shape(pair[0].id, pair[0].c, rounded((*chars)[0]));
      auto br = gfx::shape(pair[1].id, pair[1].c, rounded((*chars)[1]));
      if (!bl || !br) return std::nullopt;
      bodies.push_back(std::move(*bl));
      bodies.push_back(std::move(*br));
      if (rest_count > 1 && !append_empty_between(bodies, 2, shapes.size() - 2)) return std::nullopt;
      return bodies;
    }
  }
  return std::nullopt;
}

}  // namespace

std::expected<std::vector<u8>, Refusal> playstation(std::span<const u8> movie, const GlyphSource& glyph) {
  auto read = detail::read_icons(movie);
  if (!read) return std::unexpected(read.error());

  std::unordered_map<char32_t, Glyph> glyphs;
  for (const char ch : std::string_view("LR123")) {
    const char32_t cp = static_cast<char32_t>(ch);
    if (auto g = glyph(cp)) glyphs.emplace(cp, std::move(*g));
  }

  std::optional<double> stick_disc;
  for (const auto& [number, shapes] : read->icons) {
    const auto ctrls = detail::controls(number);
    if (!ctrls || ctrls->size() != 4) continue;
    if (std::ranges::find(*ctrls, PadControl::LeftStickUp) == ctrls->end()) continue;
    if (!shapes.empty()) {
      if (const auto lk = shape_look(read->movie, shapes.front())) {
        const Room& r = lk->first;
        stick_disc = std::min(r[2] - r[0], r[3] - r[1]);
      }
    }
    break;
  }

  std::vector<gfx::ShapeBody> bodies;
  for (const auto& [number, shapes] : read->icons) {
    const auto ctrls = detail::controls(number);
    if (!ctrls) continue;
    const auto r = redraw_of(*ctrls);
    if (!r) continue;
    if (auto drawn = redrawn(read->movie, *r, shapes, glyphs, stick_disc)) {
      bodies.insert(bodies.end(), std::make_move_iterator(drawn->begin()), std::make_move_iterator(drawn->end()));
    }
  }
  if (bodies.empty()) return std::unexpected(Refusal::NothingDrawn);
  auto out = read->movie.replace_shapes(bodies);
  if (!out) return std::unexpected(Refusal::Unreadable);
  return *out;
}

}  // namespace larp::game::prompts

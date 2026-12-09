#include <array>
#include <cstring>
#include <format>
#include <string>
#include <vector>

#include "check.h"
#include "larp/formats/gfx.h"
#include "larp/game/prompts.h"

using namespace larp;
namespace prompts = larp::game::prompts;
namespace pd = larp::game::prompts::detail;
using gfx::Contour;
using gfx::Edge;
using gfx::Point;
using pad::PadControl;
using prompts::EmPoint;
using prompts::Glyph;
using prompts::Refusal;

namespace {

using Bytes = std::vector<u8>;

void put_u16(Bytes& out, u16 v) {
  out.push_back(static_cast<u8>(v));
  out.push_back(static_cast<u8>(v >> 8));
}

Bytes tag(u16 code, const Bytes& body) {
  Bytes bytes;
  put_u16(bytes, static_cast<u8>(0));  // placeholder
  bytes.clear();
  put_u16(bytes, static_cast<u16>((code << 6) | 0x3F));
  for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<u8>(body.size() >> shift));
  bytes.insert(bytes.end(), body.begin(), body.end());
  return bytes;
}

Bytes place(u16 depth, u16 shape) {
  Bytes body = {0b110};
  put_u16(body, depth);
  put_u16(body, shape);
  return tag(gfx::PLACE_OBJECT_2, body);
}

Contour<Point> rect_contour(i32 l, i32 t, i32 r, i32 b) {
  return Contour<Point>{
      .start = {l, t},
      .edges = {Edge<Point>::line({r, t}), Edge<Point>::line({r, b}), Edge<Point>::line({l, b}),
                Edge<Point>::line({l, t})},
  };
}

Bytes solid_rect_shape(u16 id, i32 l, i32 t, i32 r, i32 b, std::array<u8, 4> rgba) {
  const std::array<Contour<Point>, 1> cs = {rect_contour(l, t, r, b)};
  const auto body = gfx::shape(id, rgba, cs);
  CHECK(body.has_value());
  return body ? body->bytes : Bytes{};
}

Glyph box_glyph() {
  return Glyph{
      .contours = {Contour<EmPoint>{
          .start = {0.1, 0.8},
          .edges = {Edge<EmPoint>::line({0.6, 0.8}), Edge<EmPoint>::line({0.6, 0.0}), Edge<EmPoint>::line({0.1, 0.0}),
                    Edge<EmPoint>::line({0.1, 0.8})},
      }},
      .advance_ems = 0.7,
  };
}

struct MovieBuilder {
  std::vector<Bytes> shape_bodies;
  std::vector<std::pair<u16, std::vector<Bytes>>> sprites;
  std::vector<std::pair<u16, std::string>> classes;
  u16 next_shape = 1;
  u16 next_sprite = 60'000;

  u16 add_rect(i32 l, i32 t, i32 r, i32 b, std::array<u8, 4> rgba) {
    const u16 id = next_shape++;
    shape_bodies.push_back(solid_rect_shape(id, l, t, r, b, rgba));
    return id;
  }

  void add_icon(u32 number, std::initializer_list<u16> shapes) {
    const u16 sid = next_sprite++;
    std::vector<Bytes> own;
    u16 depth = 1;
    for (const u16 sh : shapes) own.push_back(place(depth++, sh));
    sprites.emplace_back(sid, std::move(own));
    classes.emplace_back(sid, std::format("icon_{}", number));
  }

  Bytes build() const {
    Bytes bytes = {'G', 'F', 'X', 0x0b, 0, 0, 0, 0, 0, 0, 0x1e, 0x01, 0};
    const auto add = [&bytes](const Bytes& more) { bytes.insert(bytes.end(), more.begin(), more.end()); };
    for (const Bytes& sb : shape_bodies) add(tag(gfx::DEFINE_SHAPE_3, sb));
    for (const auto& [id, own] : sprites) {
      Bytes body;
      put_u16(body, id);
      put_u16(body, 0);
      for (const Bytes& t : own) body.insert(body.end(), t.begin(), t.end());
      const Bytes end = tag(gfx::END, {});
      body.insert(body.end(), end.begin(), end.end());
      add(tag(gfx::DEFINE_SPRITE, body));
    }
    Bytes table;
    put_u16(table, static_cast<u16>(classes.size()));
    for (const auto& [id, name] : classes) {
      put_u16(table, id);
      table.insert(table.end(), name.begin(), name.end());
      table.push_back(0);
    }
    add(tag(gfx::SYMBOL_CLASS, table));
    add(tag(gfx::SHOW_FRAME, {}));
    add(tag(gfx::END, {}));
    const u32 len = static_cast<u32>(bytes.size());
    for (int i = 0; i < 4; ++i) bytes[4 + i] = static_cast<u8>(len >> (8 * i));
    return bytes;
  }
};

u32 icon_for(PadControl c) {
  for (const pd::Icon& ic : pd::icons()) {
    if (ic.controls.size() == 1 && ic.controls[0] == c) return ic.number;
  }
  return 0;
}

}  // namespace

TEST(prompts_playstation_rejects_non_icon_movie) {
  const Bytes junk = {'N', 'O', 'P', 'E'};
  const auto res = prompts::playstation(junk, [](char32_t) -> std::optional<Glyph> { return box_glyph(); });
  CHECK(!res.has_value() && res.error() == Refusal::NotIconMovie);
}

TEST(prompts_playstation_draws_all_control_kinds) {
  constexpr std::array<u8, 4> kWhite = {0xFF, 0xFF, 0xFF, 0xFF};
  constexpr std::array<u8, 4> kBlack = {0x00, 0x00, 0x00, 0xFF};
  constexpr std::array<u8, 4> kGreen = {0x20, 0xC0, 0x40, 0xFF};

  MovieBuilder mb;
  // Face buttons A, B, X, Y (2 shapes each: disc + letter).
  for (const PadControl c : {PadControl::A, PadControl::B, PadControl::X, PadControl::Y}) {
    const u16 back = mb.add_rect(100, 100, 1180, 1180, kWhite);
    const u16 front = mb.add_rect(400, 390, 880, 890, kGreen);
    mb.add_icon(icon_for(c), {back, front});
  }
  // Bumper L1 (3 shapes: back, spare outline, front letter).
  {
    const u16 back = mb.add_rect(100, 200, 1180, 1080, kWhite);
    const u16 mid = mb.add_rect(200, 300, 1080, 980, kBlack);
    const u16 front = mb.add_rect(400, 420, 880, 860, kBlack);
    mb.add_icon(icon_for(PadControl::LeftShoulder), {back, mid, front});
  }
  // Trigger L2 (4 shapes: black outline, white body, left letter, right letter).
  {
    const u16 back = mb.add_rect(100, 150, 1180, 1130, kBlack);
    const u16 body = mb.add_rect(140, 190, 1140, 1090, kWhite);
    const u16 left = mb.add_rect(350, 400, 600, 880, kBlack);
    const u16 right = mb.add_rect(650, 400, 900, 880, kBlack);
    mb.add_icon(icon_for(PadControl::LeftTrigger), {back, body, left, right});
  }
  // Stick click L3, R3, Touchpad (View), Options (Menu), D-pad Up, plus remaining
  // known icons so the movie passes the FEWEST_ICONS icon-movie check.
  for (const pd::Icon& ic : pd::icons()) {
    if (ic.controls.size() == 1 &&
        (ic.controls[0] == PadControl::A || ic.controls[0] == PadControl::B || ic.controls[0] == PadControl::X ||
         ic.controls[0] == PadControl::Y || ic.controls[0] == PadControl::LeftShoulder ||
         ic.controls[0] == PadControl::LeftTrigger)) {
      continue;
    }
    const u16 back = mb.add_rect(100, 100, 1180, 1180, kWhite);
    const u16 front = mb.add_rect(350, 350, 930, 930, kBlack);
    mb.add_icon(ic.number, {back, front});
  }

  const Bytes original = mb.build();
  const auto redrawn = prompts::playstation(original, [](char32_t) -> std::optional<Glyph> { return box_glyph(); });
  CHECK(redrawn.has_value());
  if (!redrawn) return;
  CHECK(*redrawn != original);
  const auto parsed = gfx::Movie::parse(*redrawn);
  CHECK(parsed.has_value());
}

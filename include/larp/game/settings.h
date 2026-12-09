// The title's graphics settings the layer offers the player (the settings
// file and the menu over the game): where each lies in the title's settings
// block, its type, the values offered, and when a change reaches the picture.
//
// The block (0x6F8 bytes) is the one frame_settings_mgr_apply takes and makes
// current: a profile part at +0x10 and the system part at +0x450, whose
// graphics part is at +0x460, its advanced graphics part at +0x4E0 and its
// video part at +0x628. Offsets here are of the block.
//
// The table is the released Rust build's (larp-game settings.rs at 06c7b857),
// which is newer than the pinned reference: the output size is an option of
// the file, six options were added (language, HUD placement and scale,
// exposure, NVAPI CVV, first person) and 21 keys were renamed
// (RENAMED_KEYS), so that a settings file the released build wrote reads
// here as it does there.
#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "larp/core/base.h"
#include "larp/game/builds.h"

namespace larp::game::settings {

/// The size of a settings block.
inline constexpr usize BLOCK_SIZE = 0x6F8;

/// How a field is stored.
enum class Kind : u8 {
  /// One byte, 0 or 1.
  Bool,
  U32,
  I32,
  F32,
};

constexpr std::string_view debug_name(Kind v) noexcept {
  switch (v) {
    case Kind::Bool: return "Bool";
    case Kind::U32: return "U32";
    case Kind::I32: return "I32";
    case Kind::F32: return "F32";
  }
  return "Kind";
}

/// What an option sets.
struct Target {
  enum class Tag : u8 {
    /// A field of the title's settings block, at offset `at`, stored as
    /// `kind`.
    Field,
    /// The render size while an upscaler of ours answers the title's, as a
    /// part of the output size.
    UpscalerScale,
    /// The driver's low latency mode: 0 off, 1 on, 2 on with boost.
    Reflex,
    /// AMD Radeon Anti-Lag 2: 0 off, 1 on. An option of the AMD flavor (core/flavor.h; settings.rs of the
    /// AMD line), in no table of the NVIDIA flavor.
    AntiLag2,
    /// What answers the title's upscaler: 0 the title's own, 1 DLSS, 2 FSR.
    Upscaler,
    /// The upscaled picture's sharpening: 0 off to 1.
    Sharpening,
    /// Live exposure brightness offset in EV: -2.0 to +2.0.
    Exposure,
    HudPlacement,
    HudScale,
    /// The pictures frame generation makes to each of the title's frames:
    /// 0 none, 1 to 5.
    FrameGeneration,
    /// What generates them: 1 DLSS, 2 FSR.
    FrameGenerator,
    /// The levels below the title's choice every streamed texture is asked
    /// for: 0 to 2.
    TextureDetail,
    /// Opt-in NVAPI CPU-visible VRAM for NVIDIA cards with a resizable BAR
    /// where D3D12 has no GPU upload heaps: 0 off, 1 on.
    NvapiCvv,
    /// The title's first-person view: 0 off, 1 on.
    FirstPerson,
    /// Display language of the layer's menu, overlay and advisor: an index
    /// into the language tags, or none for auto.
    Language,
    /// A size, two u32 fields of the title's settings block: the width at
    /// `width_at`, the height at `height_at`. Its choices' values are
    /// `size`'s.
    OutputSize,
    Menyoo,
  };

  Tag tag = Tag::Upscaler;
  usize at = 0;             // Field
  Kind kind = Kind::Bool;   // Field
  usize width_at = 0;       // OutputSize
  usize height_at = 0;      // OutputSize

  static constexpr Target unit(Tag tag) noexcept {
    Target t;
    t.tag = tag;
    return t;
  }
  static constexpr Target field(usize at, Kind kind) noexcept {
    Target t;
    t.tag = Tag::Field;
    t.at = at;
    t.kind = kind;
    return t;
  }
  static constexpr Target output_size(usize width_at, usize height_at) noexcept {
    Target t;
    t.tag = Tag::OutputSize;
    t.width_at = width_at;
    t.height_at = height_at;
    return t;
  }
  static constexpr Target upscaler_scale() noexcept { return unit(Tag::UpscalerScale); }
  static constexpr Target reflex() noexcept { return unit(Tag::Reflex); }
  static constexpr Target antilag2() noexcept { return unit(Tag::AntiLag2); }
  static constexpr Target upscaler() noexcept { return unit(Tag::Upscaler); }
  static constexpr Target sharpening() noexcept { return unit(Tag::Sharpening); }
  static constexpr Target frame_generation() noexcept { return unit(Tag::FrameGeneration); }
  static constexpr Target frame_generator() noexcept { return unit(Tag::FrameGenerator); }
  static constexpr Target texture_detail() noexcept { return unit(Tag::TextureDetail); }
  static constexpr Target exposure() noexcept { return unit(Tag::Exposure); }
  static constexpr Target hud_placement() noexcept { return unit(Tag::HudPlacement); }
  static constexpr Target hud_scale() noexcept { return unit(Tag::HudScale); }
  static constexpr Target nvapi_cvv() noexcept { return unit(Tag::NvapiCvv); }
  static constexpr Target first_person() noexcept { return unit(Tag::FirstPerson); }
  static constexpr Target language() noexcept { return unit(Tag::Language); }

  /// The text of what the layer does with one of its own options left at
  /// default; nullopt for a field of the title's, whose default is the
  /// title's value.
  constexpr std::optional<std::string_view> layer_default() const noexcept {
    switch (tag) {
      case Tag::Field:
      case Tag::OutputSize: return std::nullopt;
      case Tag::Upscaler: return std::string_view("DLSS where the card has it, else FSR");
      case Tag::UpscalerScale: return std::string_view("performance");
      case Tag::Sharpening: return std::string_view("off");
      case Tag::Exposure: return std::string_view("0.0 EV");
      case Tag::HudPlacement: return std::string_view("centered");
      case Tag::HudScale: return std::string_view("100%");
      case Tag::Reflex: return std::string_view("on");
      case Tag::AntiLag2: return std::string_view("off");
      case Tag::FrameGeneration: return std::string_view("off");
      case Tag::FrameGenerator: return std::string_view("DLSS where the card has it, else FSR");
      case Tag::TextureDetail: return std::string_view("full");
      case Tag::NvapiCvv: return std::string_view("off");
      case Tag::Menyoo: return std::string_view("off");
      case Tag::Language: return std::string_view("auto");
      case Tag::FirstPerson: return std::string_view("off");
    }
    return std::nullopt;
  }

  /// Whether it sets fields of the title's settings block (else it is one of
  /// the layer's own options).
  constexpr bool in_block() const noexcept {
    return tag == Tag::Field || tag == Tag::OutputSize;
  }

  friend constexpr bool operator==(const Target&, const Target&) = default;
};

/// A size as one number, a Choice's value for Target::OutputSize: width x
/// 65536 + height. Both sides are below 65536, so the number is below 2^32
/// and a double holds it exactly; `size_of` gives the two back.
constexpr double size(u32 width, u32 height) noexcept {
  return static_cast<double>(static_cast<u64>(width) * 65536 + static_cast<u64>(height));
}

/// The width and the height of a number made by `size`. The conversion to
/// u64 saturates as Rust's `as`: NaN and negatives give 0, too large gives
/// the greatest u64.
constexpr Tuple2<u32, u32> size_of(double v) noexcept {
  u64 n = 0;
  if (!(v > 0.0)) {
    n = 0;  // NaN, zero and negatives
  } else if (v >= 18446744073709551616.0) {
    n = ~u64{0};
  } else {
    n = static_cast<u64>(v);
  }
  return {static_cast<u32>((n >> 16) & 0xFFFF'FFFFu), static_cast<u32>(n & 0xFFFF)};
}

/// When a changed value reaches the game.
struct When {
  enum class Tag : u8 {
    /// While it runs: the title does not list the field among those whose
    /// change needs a restart, and the change goes the way the title's own
    /// changes go (its settings manager's set, then its commit at the
    /// manager's update).
    Now,
    /// While it runs, by the title's frame reset: the manager's set puts the
    /// change into its restart-pending block and asks for a frame reset; at
    /// the next frame boundary the render thread commits the block and makes
    /// the targets, pools and passes again from the current settings.
    Reset,
    /// At the next start, for `reason`: the field's only reader runs once.
    Start,
  };

  Tag tag = Tag::Now;
  std::string_view reason{};  // Start

  static constexpr When now() noexcept { return When{}; }
  static constexpr When reset() noexcept {
    When w;
    w.tag = Tag::Reset;
    return w;
  }
  static constexpr When start(std::string_view reason) noexcept {
    When w;
    w.tag = Tag::Start;
    w.reason = reason;
    return w;
  }

  friend constexpr bool operator==(const When&, const When&) = default;
};

/// The page of the menu and the section of the file.
enum class Page : u8 {
  /// Fields whose effect was read in the title's code, and the layer's own
  /// option.
  Picture,
  /// Fields the title reads whose effect on this host is not known.
  Untested,
};

constexpr std::string_view debug_name(Page v) noexcept {
  switch (v) {
    case Page::Picture: return "Picture";
    case Page::Untested: return "Untested";
  }
  return "Page";
}

/// One value offered: its text in the file and the menu, and the number
/// stored (as the field's kind; for one of the layer's own options, as its
/// Target says).
#define LARP_GAME_SETTINGS_CHOICE_FIELDS(F) \
  F(text, std::string_view)                 \
  F(value, double)
struct Choice {
  LARP_GAME_STRUCT_BODY(Choice, LARP_GAME_SETTINGS_CHOICE_FIELDS)
  friend constexpr bool operator==(const Choice&, const Choice&) = default;
};

/// One option of the file and the menu.
#define LARP_GAME_SETTINGS_SETTING_FIELDS(F)                                  \
  /* The file's key (ours, not the title's).                               */ \
  F(key, std::string_view)                                                    \
  F(page, Page)                                                               \
  F(label, std::string_view)                                                  \
  /* What it does, in one line. */                                            \
  F(about, std::string_view)                                                  \
  F(target, Target)                                                           \
  F(choices, std::span<const Choice>)                                         \
  F(when, When)                                                               \
  /* An environment variable that sets the same thing and wins over the    */ \
  /* file.                                                                 */ \
  F(env, std::optional<std::string_view>)
struct Setting {
  LARP_GAME_STRUCT_BODY(Setting, LARP_GAME_SETTINGS_SETTING_FIELDS)

  /// Whether the option takes effect only at the title's next start
  /// (When::Start). Such an option is in the file all the same (the released
  /// Rust build reads it there; the pinned reference took it from its
  /// environment variable alone).
  constexpr bool at_launch() const noexcept { return when.tag == When::Tag::Start; }
};

/// Keys of options renamed so that the file's key spells the menu's label
/// (old key, current key). A settings file with an old key still loads: the
/// line is read, and saved again, under the current key.
struct RenamedKey {
  std::string_view old_key;
  std::string_view key;
};
inline constexpr RenamedKey RENAMED_KEYS[] = {
    {"lod_scale", "object_detail_distance"},
    {"tex_lod_scale_global", "texture_distance_all"},
    {"tex_lod_scale_mat_high", "texture_distance_high_mat"},
    {"tex_lod_scale_mat_med", "texture_distance_medium_mat"},
    {"tex_lod_scale_mat_low", "texture_distance_low_mat"},
    {"tex_lod_scale_buildings", "texture_distance_buildings"},
    {"tex_lod_scale_objects", "texture_distance_objects"},
    {"tex_lod_scale_hd", "texture_distance_hd_models"},
    {"tex_lod_scale_orphan_hd", "texture_distance_lone_hd"},
    {"tex_lod_scale_lod", "texture_distance_distant"},
    {"tex_lod_scale_slod1", "texture_distance_far_1"},
    {"tex_lod_scale_slod2", "texture_distance_far_2"},
    {"tex_lod_scale_slod3", "texture_distance_far_3"},
    {"tex_lod_scale_slod4", "texture_distance_far_4"},
    {"max_tex_upgrades_per_frame", "texture_upgrades_a_frame"},
    {"decoration_resolution_shift", "decoration_texture_shift"},
    {"manual_mip_bias", "texture_level_bias"},
    {"ped_max_texture_quality", "people_texture_limit"},
    {"ped_prop_max_texture_quality", "people_props_texture_limit"},
    {"vehicle_max_texture_quality", "vehicle_texture_limit"},
    {"weapon_max_texture_quality", "weapon_texture_limit"},
};

/// The current key of a renamed option's old key; none for any other key.
constexpr std::optional<std::string_view> renamed_key(std::string_view key) noexcept {
  for (const RenamedKey& r : RENAMED_KEYS)
    if (r.old_key == key) return r.key;
  return std::nullopt;
}

/// Every option, in the order of the file and the menu. Left out of the title's graphics,
/// advanced graphics and video parts: what the layer's presentation decides
/// on this host (adapter and output, the other resolutions, refresh rate,
/// the window, triple buffering) and the HDR fields.
extern const std::span<const Setting> SETTINGS;

}  // namespace larp::game::settings

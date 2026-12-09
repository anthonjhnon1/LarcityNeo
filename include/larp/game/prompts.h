// Keyboard key caps in place of the title's gamepad button pictures (port of
// larp-game prompts.rs, prompts/font.rs and prompts/hook.rs of the released
// Rust build, 06c7b857).
//
// The title draws a control's prompt as an icon of one UI movie, picked by
// an icon number, and has icons for gamepad controls only. key_caps redraws
// that movie: each icon becomes the key that the keyboard's stand-in gamepad
// (or the mouse and keyboard bindings, use_bound_keys) binds to the icon's
// control. hook::install hands the redrawn movie to the title. The movie is
// recognised by its structure, and nothing of it is kept here. Prompts do
// not follow rebinding or a device change, and the title's animated prompts
// keep their own pictures.
//
// Not ported: the released build's other style, a PlayStation pad's symbols
// (prompts/playstation.rs). `Style::PlayStation` is named so that the
// LARP_PROMPTS words read the same; nothing draws it, and the runner leaves
// the title's own pictures where the Rust would draw that style.
#pragma once

#include <array>
#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/pad.h"
#include "larp/formats/gfx.h"
#include "larp/game/prompt_offsets.h"

namespace larp::pe {
struct ImageInfo;
}

namespace larp::game::prompts {

using pad::PadControl;

/// What the icon movie's button pictures become.
enum class Style : u8 {
  /// Key caps of the keys the keyboard's stand-in gamepad binds.
  KeyCaps,
  /// A PlayStation pad's symbols. Not drawn by this build (see above).
  PlayStation,
};

/// A position in ems, x right; y up from the baseline in a glyph, down from
/// the first row's baseline once placed in a label.
using EmPoint = std::array<double, 2>;

/// A character's outline, outer contours clockwise, and how far the pen
/// moves after it.
struct Glyph {
  std::vector<gfx::Contour<EmPoint>> contours;
  double advance_ems = 0.0;
  friend bool operator==(const Glyph&, const Glyph&) = default;
};

/// The outline of a character, or nullopt for one without a glyph.
using GlyphSource = std::function<std::optional<Glyph>(char32_t)>;

/// Why a movie was not redrawn.
enum class Refusal : u8 {
  /// It is not the icon movie.
  NotIconMovie,
  /// It is the icon movie, but it places something this module cannot read.
  Unreadable,
  /// It is the icon movie, but no icon of it could be drawn: a glyph is
  /// missing, or a shape is drawn elsewhere too.
  NothingDrawn,
};

/// Each control's keys, first choice first.
using BoundKeys = std::vector<std::pair<PadControl, std::vector<u8>>>;

/// What a key cap shows for a virtual key (UTF-8); nullopt for a key without
/// one. Mouse buttons (virtual keys 1, 2, 4, 5 and 6) and the modifiers are
/// there for the mouse and keyboard bindings (use_bound_keys); the stand-in
/// pad binds none of them.
[[nodiscard]] std::optional<std::string_view> key_label(u8 virtual_key);

/// Has the prompts name letters as `printed` gives them: the letter the
/// player's keyboard prints where the US layout has each of A to Z. Called
/// before the hook is placed; false when given already. (Nothing in the
/// released build calls it; it is here as there.)
bool use_printed_letters(const std::array<u8, 26>& printed);

/// Has the prompts show `keys` instead of the stand-in pad's. Called before
/// the hook is placed; false when keys were given already. A control that
/// none of its keys can name (bound to the mouse wheel, or not at all: the
/// right stick is the mouse) keeps its gamepad picture.
bool use_bound_keys(BoundKeys keys);

/// `movie` with each known icon drawn as a key cap, labelled with `glyph`'s
/// outlines.
[[nodiscard]] std::expected<std::vector<u8>, Refusal> key_caps(std::span<const u8> movie, const GlyphSource& glyph);

/// `movie` with PlayStation symbols in the known icons, the lettering of
/// L1, R1, L2, R2, L3 and R3 drawn with `glyph`'s outlines.
[[nodiscard]] std::expected<std::vector<u8>, Refusal> playstation(std::span<const u8> movie, const GlyphSource& glyph);

/// The parts the tests and the comparison with the Rust reach.
namespace detail {

/// An icon number and the gamepad controls it pictures: the numbers in the
/// class names of the icon movie's sprites, matched to the pictures the
/// title's own icons show.
struct Icon {
  u32 number;
  std::span<const PadControl> controls;
};
[[nodiscard]] std::span<const Icon> icons() noexcept;

/// The icon movie, read: the movie, and each icon that may be drawn anew, as
/// its number and its shapes back to front.
struct Icons {
  gfx::Movie movie;
  std::vector<std::pair<u32, std::vector<u16>>> icons;
};
[[nodiscard]] std::expected<Icons, Refusal> read_icons(std::span<const u8> bytes);

/// The controls an icon number pictures; empty for a number that is none.
[[nodiscard]] std::optional<std::span<const PadControl>> controls(u32 number) noexcept;

/// With bound keys, a control shows the first of its keys that has a label;
/// without (nullptr), the stand-in pad's key. nullopt when a control has no
/// label.
[[nodiscard]] std::optional<std::vector<std::string_view>> labels_for(const BoundKeys* bound,
                                                                      std::span<const PadControl> controls);

/// The key cap: a rounded square, clockwise.
[[nodiscard]] gfx::Contour<gfx::Point> cap();

/// The labels of `keys` placed in the cell, from `glyphs`: in one row, or in
/// two rows of two keys for four. nullopt when a character has no glyph.
[[nodiscard]] std::optional<std::vector<gfx::Contour<gfx::Point>>> label(
    std::span<const std::string_view> keys, const std::unordered_map<char32_t, Glyph>& glyphs);

/// The icon number a class name ends in, after its last `_`.
[[nodiscard]] std::optional<u32> icon_number(std::span<const u8> name);

/// key_caps with the bound keys given (nullptr: the stand-in pad's).
[[nodiscard]] std::expected<std::vector<u8>, Refusal> key_caps_with(std::span<const u8> movie,
                                                                    const GlyphSource& glyph,
                                                                    const BoundKeys* bound);

/// The contours of a native glyph outline (GDI's `GGO_NATIVE`): polygon
/// records (a size, a type and a start point) of curve records (a kind, a
/// count and that many points), every point a pair of 16.16 fixed-point
/// pixels at `EM_PIXELS` an em.
[[nodiscard]] std::optional<std::vector<gfx::Contour<EmPoint>>> outline_contours(std::span<const u8> bytes);

/// The size outlines are taken at.
inline constexpr i32 EM_PIXELS = 1024;

}  // namespace detail

/// Glyph outlines from the host's fonts, for the key caps' labels: Segoe UI
/// in bold for letters and arrows, Segoe UI Symbol for the signs of Enter
/// and Backspace, each with the stand-ins Wine has. It reads outlines through
/// GDI and draws nothing. Windows only.
class Fonts {
 public:
  Fonts();
  ~Fonts();
  Fonts(const Fonts&) = delete;
  Fonts& operator=(const Fonts&) = delete;

  /// The character's outline from the first face that has it.
  [[nodiscard]] std::optional<Glyph> glyph(char32_t character) const;

 private:
  struct Font {
    void* dc = nullptr;
    void* font = nullptr;
  };
  std::array<Font, 2> fonts_{};
};

/// Hands the redrawn icon movie to the title.
///
/// The UI runtime asks one title function, through a pointer, for the
/// address of every movie it loads. install puts movie_address in that
/// pointer. The streaming store hands a movie over as an address in memory;
/// when that movie is the icon movie, a redrawn copy is kept. A movie that
/// later loads the icon movie by name is answered with the copy's address;
/// one that asks while the copy is still being drawn gets the original.
/// Nothing else about a request changes.
namespace hook {

/// Replaces the title's movie address pointer with the hook, which answers
/// with the icon movie redrawn as key caps. The pointer is read and checked,
/// and the title's functions kept, before it is written. The error is why
/// the hook was not placed, as the Rust words it.
///
/// `base` and `info` are the mapped and bound image of the build `offsets`
/// belong to, and no title thread runs yet.
[[nodiscard]] std::expected<void, std::string> install(uptr base, const pe::ImageInfo& info, HookOffsets offsets,
                                                       Style style = Style::KeyCaps);

namespace detail {

/// A UI runtime string: a pointer to a block, with flags in its low bits.
struct UiString {
  uptr value = 0;
};

/// The start of what the UI runtime passes to describe the movie it wants:
/// the kind of request and the movie's name. The parent's path follows, and
/// is not read.
struct Location {
  u32 kind = 0;
  UiString name;
};
static_assert(offsetof(Location, kind) == 0 && offsetof(Location, name) == 8);

/// The requests the hook acts on, by the kind the record names.
enum class Request : u8 {
  /// Kind 0: the streaming store has just read the movie into memory.
  HandedOver,
  /// Kind 3: a movie loads another movie by name.
  LoadedByAMovie,
};
[[nodiscard]] std::optional<Request> request_of(u32 kind) noexcept;

using BuildAddress = void(void*, UiString*, const Location*);
using AssignString = void(UiString*, const char*);

/// The size of the buffer a string's text is read into: text of 511 bytes
/// and its NUL at most.
inline constexpr usize TEXT_BUFFER_BYTES = 512;
/// The largest movie copied: the icon movie is 28 KB, and a larger one costs
/// a copy and a parse on the loading thread for nothing.
inline constexpr usize LARGEST_MOVIE_BYTES = usize{256} << 10;

/// A movie in memory, as the title's address text names it:
/// `memory:$<address, hex>,<length>,<number>:<tag>`.
struct InMemory {
  uptr address = 0;
  usize len = 0;
  std::string_view tag;
  friend bool operator==(const InMemory&, const InMemory&) = default;

  /// nullopt when the text names no movie, or one shorter than a movie's
  /// header or larger than this module copies.
  [[nodiscard]] static std::optional<InMemory> parse(std::string_view text);
};

/// The address text for one of our movies, tagged with the name the movie
/// was asked for by.
[[nodiscard]] std::string address_text(std::span<const u8> movie, std::string_view name);

/// The text of `string`, read into a buffer of our own. nullopt when it is
/// empty, does not fit the buffer with its NUL, or is not UTF-8. `string` is
/// a live UI runtime string that no other thread changes.
[[nodiscard]] std::optional<std::string> read_text(UiString string);

/// The hook itself: the title's movie address function, with the icon
/// movie's address replaced by our copy's.
void movie_address(void* self, UiString* out, const Location* location);

/// For tests: the title's two functions, as install keeps them; false when
/// they were set already. `glyph`, when given, draws the labels in place of
/// the host's fonts.
bool set_title(BuildAddress* build_address, AssignString* assign_string, GlyphSource glyph = {},
               Style style = Style::KeyCaps);

}  // namespace detail
}  // namespace hook

}  // namespace larp::game::prompts

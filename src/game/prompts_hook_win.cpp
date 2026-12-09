// Hands the redrawn icon movie to the title (port of larp-game
// prompts/hook.rs, 06c7b857, with the slot checks of larp-loader windows.rs:
// code_address, read_pointer, write_pointer); see prompts.h.
#include "larp/game/prompts.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>

#include "larp/core/log.h"
#include "larp/pe/image.h"

namespace larp::game::prompts::hook {
namespace {

using detail::AssignString;
using detail::BuildAddress;
using detail::InMemory;
using detail::Location;
using detail::Request;
using detail::UiString;

/// The released build's log target for these lines.
constexpr std::string_view kModule = "larp_game::prompts::hook";

/// The most distinct icon movies redrawn in one run; the title has one.
constexpr usize MOST_DRAWN = 8;
/// The most places in the store remembered at once; the oldest go first.
constexpr usize MOST_STORED = 64;
/// A UI runtime string is a pointer to a block, with flags in these bits
/// (seen in the strings the title passes).
constexpr uptr STRING_FLAG_MASK = 3;
/// Where the text starts in a string's block, after a size and a count
/// (seen there too).
constexpr usize STRING_TEXT_OFFSET_BYTES = 12;

/// The title's own functions, set once before the pointer is replaced.
struct Title {
  BuildAddress* build_address = nullptr;
  AssignString* assign_string = nullptr;
  /// Tests only: the labels' outlines in place of the host's fonts.
  GlyphSource glyph;
  Style style = Style::KeyCaps;
};
std::atomic<const Title*> g_title{nullptr};

/// Whether a movie has been answered with a copy yet, so that the first
/// answer is logged.
std::atomic<bool> g_served{false};

/// Warnings logged once each, however often their cause comes back.
enum class Warning : u8 { Unreadable, NothingDrawn, TooManyMovies };
std::atomic<u8> g_warned{0};

void warn_once(Warning warning) {
  const u8 bit = static_cast<u8>(1u << static_cast<u8>(warning));
  if ((g_warned.fetch_or(bit, std::memory_order_relaxed) & bit) != 0) return;
  const std::string_view name = warning == Warning::Unreadable     ? "Unreadable"
                                : warning == Warning::NothingDrawn ? "NothingDrawn"
                                                                   : "TooManyMovies";
  log_text(Level::Warn, kModule, std::format("prompts: the icon movie keeps its gamepad pictures warning={}", name));
}

/// A movie the store handed over and our redrawn copy of it.
struct Drawn {
  std::vector<u8> original;
  std::span<const u8> redrawn;
};

/// Where the store keeps a movie we have a redrawn copy of.
struct Stored {
  std::string tag;
  uptr address = 0;
  usize len = 0;
  std::span<const u8> redrawn;
};

/// The redrawn movies, one per distinct original; icon movies that could not
/// be redrawn; and where the store keeps each original. A redrawn movie is
/// never freed: the title may read it for as long as it runs.
struct Kept {
  std::vector<Drawn> drawn;
  std::vector<std::vector<u8>> refused;
  std::vector<Stored> stored;
};

/// Held only to look up or change an entry: never across a call into the
/// title, a redraw or a log line.
std::mutex g_kept_lock;
Kept g_kept;

/// Rust's str::from_utf8: whether `text` is well-formed UTF-8.
bool is_utf8(std::span<const u8> text) {
  usize i = 0;
  while (i < text.size()) {
    const u8 lead = text[i];
    if (lead < 0x80) {
      ++i;
      continue;
    }
    usize more = 0;
    u8 low = 0x80, high = 0xBF;  // the range of the first continuation byte
    if (lead >= 0xC2 && lead <= 0xDF) {
      more = 1;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      more = 2;
      if (lead == 0xE0) low = 0xA0;
      if (lead == 0xED) high = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      more = 3;
      if (lead == 0xF0) low = 0x90;
      if (lead == 0xF4) high = 0x8F;
    } else {
      return false;
    }
    if (text.size() - i <= more) return false;
    if (text[i + 1] < low || text[i + 1] > high) return false;
    for (usize k = 2; k <= more; ++k) {
      if (text[i + k] < 0x80 || text[i + k] > 0xBF) return false;
    }
    i += more + 1;
  }
  return true;
}

/// Rust's `usize::from_str_radix` and `str::parse::<usize>`: digits of
/// `radix` (10 or 16) after an optional `+`, no more than fit.
std::optional<usize> parse_usize(std::string_view text, u32 radix) {
  if (!text.empty() && text.front() == '+') text.remove_prefix(1);
  if (text.empty()) return std::nullopt;
  usize value = 0;
  for (const char c : text) {
    u32 digit = 0;
    if (c >= '0' && c <= '9') {
      digit = static_cast<u32>(c - '0');
    } else if (radix == 16 && c >= 'a' && c <= 'f') {
      digit = static_cast<u32>(c - 'a') + 10;
    } else if (radix == 16 && c >= 'A' && c <= 'F') {
      digit = static_cast<u32>(c - 'A') + 10;
    } else {
      return std::nullopt;
    }
    if (value > (std::numeric_limits<usize>::max() - digit) / radix) return std::nullopt;
    value = value * radix + digit;
  }
  return value;
}

/// A copy of the movie at `memory`; nullopt when its header does not name an
/// uncompressed movie of that length. `memory` names bytes the title holds
/// readable for this call.
std::optional<std::vector<u8>> copy_of(const InMemory& memory) {
  const u8* from = reinterpret_cast<const u8*>(memory.address);
  // The first bytes of the ones the title names; InMemory names at least a
  // header's worth.
  std::array<u8, gfx::HEADER_BYTES> header{};
  std::memcpy(header.data(), from, header.size());
  if (!gfx::names_movie(header, memory.len)) return std::nullopt;
  // Copied, since the store reuses its buffer.
  return std::vector<u8>(from, from + memory.len);
}

std::optional<std::span<const u8>> drawn_before(const Kept& kept, const std::vector<u8>& original) {
  for (const Drawn& drawn : kept.drawn) {
    if (drawn.original == original) return drawn.redrawn;
  }
  return std::nullopt;
}

bool refused_before(const Kept& kept, const std::vector<u8>& original) {
  return std::ranges::find(kept.refused, original) != kept.refused.end();
}

/// The redrawn copy of `original`, drawn once for each distinct original.
/// nullopt when it is not the icon movie or cannot be drawn; an icon movie
/// that cannot be drawn is remembered, and not tried again.
std::optional<std::span<const u8>> redrawn(std::vector<u8> original, const Title& title) {
  {
    std::unique_lock lock(g_kept_lock);
    if (const auto before = drawn_before(g_kept, original)) return before;
    if (refused_before(g_kept, original)) return std::nullopt;
    if (g_kept.drawn.size() >= MOST_DRAWN) {
      lock.unlock();
      warn_once(Warning::TooManyMovies);
      return std::nullopt;
    }
  }
  // The host's fonts are opened when the first character is asked for.
  std::optional<Fonts> fonts;
  const GlyphSource from_fonts = [&fonts](char32_t character) {
    if (!fonts) fonts.emplace();
    return fonts->glyph(character);
  };
  const GlyphSource& glyph_src = title.glyph ? title.glyph : from_fonts;
  std::expected<std::vector<u8>, Refusal> result =
      title.style == Style::PlayStation ? playstation(original, glyph_src) : key_caps(original, glyph_src);
  if (result) {
    std::unique_lock lock(g_kept_lock);
    if (const auto before = drawn_before(g_kept, original)) return before;
    const std::vector<u8>* kept = new std::vector<u8>(std::move(*result));  // never freed
    const std::span<const u8> movie(*kept);
    g_kept.drawn.push_back(Drawn{.original = std::move(original), .redrawn = movie});
    lock.unlock();
    log_text(Level::Info, kModule,
             std::format("prompts: {} drawn into the icon movie bytes={}",
                         title.style == Style::PlayStation ? "PlayStation symbols" : "key caps", movie.size()));
    return movie;
  }
  if (result.error() == Refusal::NotIconMovie) return std::nullopt;
  const Warning warning = result.error() == Refusal::Unreadable ? Warning::Unreadable : Warning::NothingDrawn;
  {
    const std::scoped_lock lock(g_kept_lock);
    if (g_kept.refused.size() < MOST_DRAWN && !refused_before(g_kept, original))
      g_kept.refused.push_back(std::move(original));
  }
  warn_once(warning);
  return std::nullopt;
}

/// Keeps a redrawn copy of the movie at `memory` when it is the icon movie,
/// and forgets what the store kept under its tag before. `memory` names
/// bytes the title holds readable for this call.
void keep(const InMemory& memory, const Title& title) {
  std::optional<std::span<const u8>> movie;
  if (std::optional<std::vector<u8>> copy = copy_of(memory)) movie = redrawn(std::move(*copy), title);
  const std::scoped_lock lock(g_kept_lock);
  std::erase_if(g_kept.stored, [&](const Stored& stored) { return stored.tag == memory.tag; });
  if (!movie) return;
  if (g_kept.stored.size() >= MOST_STORED) g_kept.stored.erase(g_kept.stored.begin());
  g_kept.stored.push_back(
      Stored{.tag = std::string(memory.tag), .address = memory.address, .len = memory.len, .redrawn = *movie});
}

/// The redrawn copy of the movie the store keeps at `memory`.
std::optional<std::span<const u8>> served(const InMemory& memory) {
  const std::scoped_lock lock(g_kept_lock);
  for (const Stored& stored : g_kept.stored) {
    if (stored.tag == memory.tag && stored.address == memory.address && stored.len == memory.len)
      return stored.redrawn;
  }
  return std::nullopt;
}

/// Answers a movie that loads the icon movie by name with our copy.
void serve(const Title& title, UiString* out, UiString name, const InMemory& memory) {
  const std::optional<std::span<const u8>> movie = served(memory);
  if (!movie) return;
  // The name in the caller's record, owned by the caller.
  const std::optional<std::string> asked = detail::read_text(name);
  if (!asked) return;
  const std::string text = detail::address_text(*movie, *asked);
  // The title's own string assignment on the answer string, the way the
  // title's function has just assigned it; the text is copied.
  title.assign_string(out, text.c_str());
  if (!g_served.exchange(true, std::memory_order_relaxed))
    log_text(Level::Info, kModule, "prompts: the title loads the icon movie with key caps");
}

// ---- the image's addresses (larp-loader windows.rs) ----

/// Whether `len` bytes at `rva` lie in a code section; nullopt when they lie
/// in no one section.
std::optional<bool> in_code(const pe::ImageInfo& info, u32 rva, u32 len) {
  constexpr u32 SCN_MEM_EXECUTE = 0x2000'0000;
  if (rva > std::numeric_limits<u32>::max() - len) return std::nullopt;
  const u32 end = rva + len;
  for (const pe::Section& section : info.sections) {
    if (section.rva > std::numeric_limits<u32>::max() - section.virtual_size) continue;
    if (rva >= section.rva && end <= section.rva + section.virtual_size)
      return (section.characteristics & SCN_MEM_EXECUTE) != 0;
  }
  return std::nullopt;
}

/// The pointer slot at `rva`, or why it is none.
std::expected<uptr*, std::string> pointer_slot(uptr base, const pe::ImageInfo& info, u32 rva) {
  if (rva > std::numeric_limits<u32>::max() - 8 || rva + 8 > info.size_of_image)
    return std::unexpected(std::format("{:#x} is outside the image", rva));
  if (rva % 8 != 0) return std::unexpected(std::format("the pointer slot at {:#x} is not 8-byte aligned", rva));
  if (in_code(info, rva, 8) != std::optional<bool>(false))
    return std::unexpected(std::format("the pointer slot at {:#x} is not in a data section", rva));
  return reinterpret_cast<uptr*>(base + rva);
}

/// The address of the code at `rva`, in a code section.
std::expected<uptr, std::string> code_address(uptr base, const pe::ImageInfo& info, u32 rva) {
  if (rva >= info.size_of_image) return std::unexpected(std::format("{:#x} is outside the image", rva));
  if (in_code(info, rva, 1) != std::optional<bool>(true))
    return std::unexpected(std::format("{:#x} is not in a code section", rva));
  return base + rva;
}

std::expected<void, std::string> write_slot(uptr* slot, u32 rva, uptr value) {
  DWORD old = 0;
  if (VirtualProtect(slot, 8, PAGE_READWRITE, &old) == 0) {
    return std::unexpected(std::format("the page of the slot at {:#x} could not be made writable: os error {}", rva,
                                       GetLastError()));
  }
  *static_cast<volatile uptr*>(slot) = value;
  DWORD ignored = 0;
  VirtualProtect(slot, 8, old, &ignored);
  return {};
}

}  // namespace

std::expected<void, std::string> install(uptr base, const pe::ImageInfo& info, HookOffsets offsets, Style style) {
  const std::expected<uptr, std::string> assign_string = code_address(base, info, offsets.string_assign.value);
  if (!assign_string) return std::unexpected(assign_string.error());
  const u32 slot_rva = offsets.movie_address_builder.value;
  const std::expected<uptr*, std::string> slot = pointer_slot(base, info, slot_rva);
  if (!slot) return std::unexpected(slot.error());
  // No title thread runs, per the caller.
  const uptr build_address = *static_cast<volatile uptr*>(*slot);
  constexpr std::string_view kNotATitlePointer = "the pointer does not lead to code of the image";
  if (build_address < base || build_address - base > std::numeric_limits<u32>::max())
    return std::unexpected(std::string(kNotATitlePointer));
  if (!code_address(base, info, static_cast<u32>(build_address - base)))
    return std::unexpected(std::string(kNotATitlePointer));
  // Both addresses are code of the build the offsets belong to, checked to
  // lie in its code sections, and the types are those functions' arguments.
  if (!detail::set_title(reinterpret_cast<BuildAddress*>(build_address),
                         reinterpret_cast<AssignString*>(*assign_string), {}, style))
    return std::unexpected(std::string("the hook is already placed"));
  return write_slot(*slot, slot_rva, reinterpret_cast<uptr>(&detail::movie_address));
}

namespace detail {

std::optional<Request> request_of(u32 kind) noexcept {
  switch (kind) {
    case 0: return Request::HandedOver;
    case 3: return Request::LoadedByAMovie;
    default: return std::nullopt;
  }
}

std::optional<InMemory> InMemory::parse(std::string_view text) {
  constexpr std::string_view kPrefix = "memory:$";
  if (!text.starts_with(kPrefix)) return std::nullopt;
  text.remove_prefix(kPrefix.size());
  const usize colon = text.find(':');
  if (colon == std::string_view::npos) return std::nullopt;
  std::string_view fields = text.substr(0, colon);
  const std::string_view tag = text.substr(colon + 1);
  // The fields, split at commas: the address, the length, and more that are
  // not read.
  const usize first_comma = fields.find(',');
  const std::optional<usize> address = parse_usize(fields.substr(0, first_comma), 16);
  if (!address || first_comma == std::string_view::npos) return std::nullopt;
  fields.remove_prefix(first_comma + 1);
  const std::optional<usize> len = parse_usize(fields.substr(0, fields.find(',')), 10);
  if (!len) return std::nullopt;
  if (*address == 0 || *len < gfx::HEADER_BYTES || *len > LARGEST_MOVIE_BYTES) return std::nullopt;
  return InMemory{.address = *address, .len = *len, .tag = tag};
}

std::string address_text(std::span<const u8> movie, std::string_view name) {
  // With the store's own tag in the text instead, the title's screen stayed
  // black (measured with the Rust build).
  return std::format("memory:${:016X},{},0:darner:{}", reinterpret_cast<uptr>(movie.data()), movie.size(), name);
}

std::optional<std::string> read_text(UiString string) {
  const uptr block = string.value & ~STRING_FLAG_MASK;
  if (block == 0) return std::nullopt;
  if (block > std::numeric_limits<uptr>::max() - STRING_TEXT_OFFSET_BYTES) return std::nullopt;
  const u8* from = reinterpret_cast<const u8*>(block + STRING_TEXT_OFFSET_BYTES);
  std::array<u8, TEXT_BUFFER_BYTES> bytes{};
  for (usize at = 0; at < TEXT_BUFFER_BYTES; ++at) {
    // The text ends in a NUL, and the read stops at it.
    const u8 byte = from[at];
    if (byte == 0) {
      if (at == 0 || !is_utf8(std::span<const u8>(bytes.data(), at))) return std::nullopt;
      return std::string(reinterpret_cast<const char*>(bytes.data()), at);
    }
    bytes[at] = byte;
  }
  return std::nullopt;
}

void movie_address(void* self, UiString* out, const Location* location) {
  const Title* title = g_title.load(std::memory_order_acquire);
  if (title == nullptr) return;
  // The title's own function with the title's own arguments.
  title->build_address(self, out, location);
  if (out == nullptr || location == nullptr) return;
  // The caller's record and its answer string, which the caller owns for
  // this call.
  Location asked;
  UiString answer;
  std::memcpy(&asked, location, sizeof asked);
  std::memcpy(&answer, out, sizeof answer);
  const std::optional<Request> request = request_of(asked.kind);
  if (!request) return;
  // The answer the title has just assigned, owned by the caller.
  const std::optional<std::string> text = read_text(answer);
  if (!text) return;
  const std::optional<InMemory> memory = InMemory::parse(*text);
  if (!memory) return;
  switch (*request) {
    // The store has just read the movie into the bytes it names.
    case Request::HandedOver: keep(*memory, *title); break;
    case Request::LoadedByAMovie: serve(*title, out, asked.name, *memory); break;
  }
}

bool set_title(BuildAddress* build_address, AssignString* assign_string, GlyphSource glyph, Style style) {
  const Title* mine = new Title{build_address, assign_string, std::move(glyph), style};
  const Title* none = nullptr;
  if (g_title.compare_exchange_strong(none, mine, std::memory_order_acq_rel)) return true;
  delete mine;
  return false;
}

}  // namespace detail

}  // namespace larp::game::prompts::hook

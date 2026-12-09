// The Debug printer and the dump of every larp-game table and lookup.
#include "larp/game/debug.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#include "larp/core/base.h"

namespace larp::game {

void DebugWriter::write(bool v) { raw(v ? "true" : "false"); }

void DebugWriter::write_u64(u64 v) {
  char buf[24];
  const std::to_chars_result r = std::to_chars(buf, buf + sizeof buf, v);
  raw(std::string_view(buf, static_cast<usize>(r.ptr - buf)));
}

void DebugWriter::write_i64(i64 v) {
  char buf[24];
  const std::to_chars_result r = std::to_chars(buf, buf + sizeof buf, v);
  raw(std::string_view(buf, static_cast<usize>(r.ptr - buf)));
}

// Rust's `impl Debug for f64` without a precision: the shortest digits that
// read back the same, as a decimal with at least one fractional digit, or in
// exponential form when the magnitude is >= 1e16 or (not zero and) < 1e-4.
void DebugWriter::write(double v) {
  if (std::isnan(v)) {
    raw("NaN");
    return;
  }
  if (std::signbit(v)) {
    raw("-");
    v = -v;
  }
  if (std::isinf(v)) {
    raw("inf");
    return;
  }

  // Shortest round-trip digits in scientific form: d[.ddd]e±XX.
  char sci[40];
  const std::to_chars_result r =
      std::to_chars(sci, sci + sizeof sci, v, std::chars_format::scientific);
  char digits[24];
  usize n = 0;
  int exp10 = 0;
  if (r.ec == std::errc{}) {
    const char* p = sci;
    for (; p != r.ptr && *p != 'e'; ++p) {
      if (*p != '.' && n < sizeof digits) digits[n++] = *p;
    }
    if (p != r.ptr) {
      ++p;  // 'e'
      bool negative = false;
      if (p != r.ptr && (*p == '-' || *p == '+')) {
        negative = *p == '-';
        ++p;
      }
      for (; p != r.ptr; ++p) exp10 = exp10 * 10 + (*p - '0');
      if (negative) exp10 = -exp10;
    }
  }
  if (n == 0) digits[n++] = '0';

  const bool exponential = v >= 1e16 || (v != 0.0 && v < 1e-4);
  if (exponential) {
    out_->push_back(digits[0]);
    if (n > 1) {
      out_->push_back('.');
      out_->append(digits + 1, n - 1);
    }
    out_->push_back('e');
    write_i64(exp10);
    return;
  }
  if (exp10 >= 0) {
    const usize whole = static_cast<usize>(exp10) + 1;
    for (usize i = 0; i < whole; ++i) out_->push_back(i < n ? digits[i] : '0');
    out_->push_back('.');
    if (n > whole) {
      out_->append(digits + whole, n - whole);
    } else {
      out_->push_back('0');
    }
  } else {
    out_->append("0.");
    out_->append(static_cast<usize>(-exp10 - 1), '0');
    out_->append(digits, n);
  }
}

// Rust's `impl Debug for str`: quoted, each char through escape_debug (the
// single quote as it is). Bytes above 0x7F (UTF-8 of printable characters)
// pass as they are.
void DebugWriter::write(std::string_view v) {
  out_->push_back('"');
  for (const char ch : v) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"': raw("\\\""); break;
      case '\\': raw("\\\\"); break;
      case '\n': raw("\\n"); break;
      case '\r': raw("\\r"); break;
      case '\t': raw("\\t"); break;
      case 0: raw("\\0"); break;
      default:
        if (c < 0x20 || c == 0x7F) {
          char hex[4];
          const std::to_chars_result r =
              std::to_chars(hex, hex + sizeof hex, static_cast<unsigned>(c), 16);
          raw("\\u{");
          raw(std::string_view(hex, static_cast<usize>(r.ptr - hex)));
          raw("}");
        } else {
          out_->push_back(ch);
        }
        break;
    }
  }
  out_->push_back('"');
}

void DebugWriter::write(const mips::ViewTexture& v) {
  switch (v.tag) {
    case mips::ViewTexture::Tag::Global:
      raw("Global(");
      write(v.rva);
      raw(")");
      return;
    case mips::ViewTexture::Tag::Getter:
      raw("Getter { call: ");
      write(v.call);
      raw(", thrice: ");
      write(v.thrice);
      raw(" }");
      return;
  }
}

void DebugWriter::write(const mips::ViewLayout& v) {
  switch (v.tag) {
    case mips::ViewLayout::Tag::Fixed:
      raw("Fixed(");
      write(v.entry);
      raw(")");
      return;
    case mips::ViewLayout::Tag::ByHeight:
      raw("ByHeight { height: ");
      write(v.height);
      raw(", at: ");
      write(v.at);
      raw(", otherwise: ");
      write(v.otherwise);
      raw(" }");
      return;
  }
}

void DebugWriter::write(const settings::Target& v) {
  using Tag = settings::Target::Tag;
  switch (v.tag) {
    case Tag::Field:
      raw("Field { at: ");
      write(v.at);
      raw(", kind: ");
      write(v.kind);
      raw(" }");
      return;
    case Tag::UpscalerScale: raw("UpscalerScale"); return;
    case Tag::Reflex: raw("Reflex"); return;
    case Tag::AntiLag2: raw("AntiLag2"); return;
    case Tag::Upscaler: raw("Upscaler"); return;
    case Tag::Sharpening: raw("Sharpening"); return;
    case Tag::Exposure: raw("Exposure"); return;
    case Tag::HudPlacement: raw("HudPlacement"); return;
    case Tag::HudScale: raw("HudScale"); return;
    case Tag::FrameGeneration: raw("FrameGeneration"); return;
    case Tag::FrameGenerator: raw("FrameGenerator"); return;
    case Tag::TextureDetail: raw("TextureDetail"); return;
    case Tag::NvapiCvv: raw("NvapiCvv"); return;
    case Tag::FirstPerson: raw("FirstPerson"); return;
    case Tag::Menyoo: raw("Menyoo"); return;
    case Tag::Language: raw("Language"); return;
    case Tag::OutputSize:
      raw("OutputSize { width_at: ");
      write(v.width_at);
      raw(", height_at: ");
      write(v.height_at);
      raw(" }");
      return;
  }
}

void DebugWriter::write(const prompts::PointerOffset& v) {
  raw("PointerOffset(");
  write(v.value);
  raw(")");
}

void DebugWriter::write(const prompts::CodeOffset& v) {
  raw("CodeOffset(");
  write(v.value);
  raw(")");
}

void DebugWriter::write(const prompts::HookOffsets& v) {
  raw("HookOffsets { movie_address_builder: ");
  write(v.movie_address_builder);
  raw(", string_assign: ");
  write(v.string_assign);
  raw(" }");
}

void DebugWriter::write(const settings::When& v) {
  using Tag = settings::When::Tag;
  switch (v.tag) {
    case Tag::Now: raw("Now"); return;
    case Tag::Reset: raw("Reset"); return;
    case Tag::Start:
      raw("Start(");
      write(v.reason);
      raw(")");
      return;
  }
}

void dump(std::FILE* out) {
  constexpr std::string_view B3 =
      "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";

  std::string text;
  DebugWriter w(text);

  w.raw("known_builds ");
  w.write(KNOWN_BUILDS);
  w.raw("\n");

  w.raw("identify ");
  w.write(identify(B3));
  w.raw("\n");

  w.raw("hooks ");
  w.write(hooks::hooks(B3));
  w.raw("\n");

  std::string upper(B3);
  for (char& ch : upper) {
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - ('a' - 'A'));
  }
  w.raw("hooks_upper ");
  w.write(hooks::hooks(upper) != nullptr);
  w.raw("\n");

  w.raw("hooks_other ");
  w.write(hooks::hooks("00") != nullptr);
  w.raw("\n");

  w.raw("mips ");
  w.write(mips::mips(B3));
  w.raw("\n");

  w.raw("mips_other ");
  w.write(mips::mips("00") != nullptr);
  w.raw("\n");

  w.raw("subrender ");
  w.write(subrender::SUBRENDER);
  w.raw("\n");

  w.raw("block_size ");
  w.write(settings::BLOCK_SIZE);
  w.raw("\n");

  usize i = 0;
  for (const settings::Setting& s : settings::SETTINGS) {
    w.raw("setting ");
    w.write(i);
    w.raw(" ");
    w.write(s);
    w.raw("\n");

    w.raw("setting ");
    w.write(i);
    w.raw(" at_launch=");
    w.write(s.at_launch());
    w.raw(" layer_default=");
    w.write(s.target.layer_default());
    w.raw(" in_block=");
    w.write(s.target.in_block());
    w.raw("\n");
    ++i;
  }

  constexpr Tuple2<u32, u32> SIZES[] = {
      {0, 0}, {1, 1}, {1920, 1080}, {3840, 2160}, {65535, 65535}, {1280, 720},
  };
  for (const Tuple2<u32, u32>& wh : SIZES) {
    const double v = settings::size(wh.v0, wh.v1);
    w.raw("size ");
    w.write(wh.v0);
    w.raw("x");
    w.write(wh.v1);
    w.raw(" ");
    w.write(v);
    w.raw(" ");
    w.write(settings::size_of(v));
    w.raw("\n");
  }

  const double values[] = {
      0.5, -1.0, 1e20, std::numeric_limits<double>::quiet_NaN(), 65536.0 * 7.0 + 3.0,
  };
  for (const double v : values) {
    w.raw("size_of ");
    w.write(v);
    w.raw(" ");
    w.write(settings::size_of(v));
    w.raw("\n");
  }

  // The same bytes as the Rust build: `\n` line ends, so no text-mode
  // translation on Windows while this is written.
#if defined(_WIN32)
  (void)std::fflush(out);
  const int fd = _fileno(out);
  const int old_mode = fd >= 0 ? _setmode(fd, _O_BINARY) : -1;
#endif
  (void)std::fwrite(text.data(), 1, text.size(), out);
  (void)std::fflush(out);
#if defined(_WIN32)
  if (old_mode != -1) (void)_setmode(fd, old_mode);
#endif
}

}  // namespace larp::game

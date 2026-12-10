// The settings menu's parts that need nothing of the settings' state: the
// layer's texts (larp-core i18n.rs, English), the wrapping of a text into
// the panel's lines, and the input kept from the title after the menu
// closed (larp-hle settings/menu.rs at 06c7b857). The menu itself is
// src/hle/settings_menu.inc, a part of settings_win.cpp.
#include "larp/hle/settings_menu.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>

namespace larp::hle::settings::menu {

namespace {

Host g_host{};

}  // namespace

void set_host(const Host& host) noexcept { g_host = host; }
const Host& host() noexcept { return g_host; }

namespace texts {

namespace {

struct Message {
  std::string_view key;
  std::string_view text;
};

// Sorted by key (tools/menu-texts.py).
constexpr Message kEnglish[] = {
#include "settings_texts.inc"
};

// The next character of UTF-8 `text` from `at` on, which moves past it. A
// byte that starts no character is U+FFFD and one byte long.
char32_t next_char(std::string_view text, usize& at) noexcept {
  const auto byte = [&](usize i) { return static_cast<u8>(text[i]); };
  const u8 b0 = byte(at);
  usize len = 1;
  char32_t c = 0xFFFD;
  if (b0 < 0x80) {
    c = b0;
  } else if (b0 >= 0xC2 && b0 <= 0xDF) {
    len = 2;
    c = b0 & 0x1F;
  } else if (b0 >= 0xE0 && b0 <= 0xEF) {
    len = 3;
    c = b0 & 0x0F;
  } else if (b0 >= 0xF0 && b0 <= 0xF4) {
    len = 4;
    c = b0 & 0x07;
  }
  if (len > 1) {
    if (at + len > text.size()) {
      ++at;
      return 0xFFFD;
    }
    for (usize i = 1; i < len; ++i) {
      if ((byte(at + i) & 0xC0) != 0x80) {
        ++at;
        return 0xFFFD;
      }
      c = (c << 6) | (byte(at + i) & 0x3F);
    }
  }
  at += len;
  return c;
}

}  // namespace

std::optional<std::string_view> lookup(std::string_view key) noexcept {
  const auto it = std::lower_bound(std::begin(kEnglish), std::end(kEnglish), key,
                                   [](const Message& m, std::string_view k) { return m.key < k; });
  if (it == std::end(kEnglish) || it->key != key) return std::nullopt;
  return it->text;
}

std::string_view text(std::string_view key) noexcept { return lookup(key).value_or(key); }

std::string format_template(std::string_view message, std::span<const std::string_view> args) {
  std::string out;
  out.reserve(message.size());
  for (;;) {
    const usize open = message.find('{');
    if (open == std::string_view::npos) break;
    out += message.substr(0, open);
    const std::string_view rest = message.substr(open + 1);
    const usize close = rest.find('}');
    bool placed = false;
    if (close != std::string_view::npos) {
      // As Rust's `str::parse::<usize>`: digits, a leading `+` allowed.
      std::string_view digits = rest.substr(0, close);
      if (!digits.empty() && digits.front() == '+') digits.remove_prefix(1);
      usize index = 0;
      const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
      if (!digits.empty() && digits.front() != '-' && ec == std::errc() && end == digits.data() + digits.size() &&
          index < args.size()) {
        out += args[index];
        message = rest.substr(close + 1);
        placed = true;
      }
    }
    if (!placed) {
      out += '{';
      message = rest;
    }
  }
  out += message;
  return out;
}

std::string format(std::string_view key, std::span<const std::string_view> args) {
  return format_template(text(key), args);
}

usize char_width(char32_t c) noexcept {
  const u32 cp = static_cast<u32>(c);
  const auto in = [cp](u32 lo, u32 hi) { return cp >= lo && cp <= hi; };
  return in(0x1100, 0x115F) || in(0x2E80, 0x303E) || in(0x3040, 0xA4CF) || in(0xAC00, 0xD7A3) || in(0xF900, 0xFAFF) ||
                 in(0xFE10, 0xFE6F) || in(0xFF00, 0xFF60) || in(0xFFE0, 0xFFE6) || in(0x20000, 0x2FFFD)
             ? 2
             : 1;
}

usize display_width(std::string_view text) noexcept {
  usize width = 0;
  for (usize at = 0; at < text.size();) width += char_width(next_char(text, at));
  return width;
}

}  // namespace texts

namespace detail {

Swallow Swallow::start(u32 actions, u32 pad_buttons, std::span<const u8> raw_vks, Instant now) {
  Swallow s;
  s.actions_ = actions;
  s.pad_buttons_ = pad_buttons;
  s.vks_.assign(raw_vks.begin(), raw_vks.end());
  s.deadline_ = now + SWALLOW_MAX;
  return s;
}

bool Swallow::any_held(u32 held, u32 pad_buttons, std::span<const u8> raw_vks) const noexcept {
  // Directions also come from the analog stick, which would keep closing F10
  // blocked while the stick is held the way it was (upstream #3646). The
  // physical D-pad buttons and arrow keys are tracked by their own bits and
  // key codes.
  constexpr u32 kDirections = menu::UP | menu::DOWN | menu::LEFT | menu::RIGHT;
  if ((held & actions_ & ~kDirections) != 0 || (pad_buttons & pad_buttons_) != 0) return true;
  return std::any_of(vks_.begin(), vks_.end(),
                     [&](u8 vk) { return std::find(raw_vks.begin(), raw_vks.end(), vk) != raw_vks.end(); });
}

bool Swallow::active(u32 held, u32 pad_buttons, std::span<const u8> raw_vks, Instant now) const noexcept {
  if (now >= deadline_) return false;
  return any_held(held, pad_buttons, raw_vks);
}

std::optional<Instant> release_step(Instant until, Instant now, bool anything) noexcept {
  if (anything) return now + DIALOG_RELEASE;
  if (now >= until) return std::nullopt;
  return until;
}

std::optional<Instant> release_step_bounded(Instant started, Instant until, Instant now, bool anything) noexcept {
  const Instant cap = started + SWALLOW_MAX;
  if (now >= cap) return std::nullopt;
  const std::optional<Instant> next = release_step(std::min(until, cap), now, anything);
  if (!next) return std::nullopt;
  return std::min(*next, cap);
}

PostClose post_close_step(std::optional<Swallow>& swallow, u32 held, u32 pad_buttons, std::span<const u8> raw_vks,
                          Instant now) {
  if (!swallow) return {};
  if (swallow->active(held, pad_buttons, raw_vks, now)) return {.block = true, .expired_while_held = false};
  const bool expired_while_held = swallow->any_held(held, pad_buttons, raw_vks);
  swallow.reset();
  return {.block = false, .expired_while_held = expired_while_held};
}

std::vector<std::string> wrap(std::string_view text, usize width) {
  std::vector<std::string> lines(1);
  usize col = 0;
  bool is_first_word = true;
  // Rust's `split_whitespace` splits at Unicode white space; the texts'
  // only such characters are ASCII's.
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
  usize at = 0;
  while (at < text.size()) {
    while (at < text.size() && space(text[at])) ++at;
    if (at >= text.size()) break;
    usize end = at;
    while (end < text.size() && !space(text[end])) ++end;
    const std::string_view word = text.substr(at, end - at);
    at = end;
    const usize word_w = texts::display_width(word);
    const usize need_space = !is_first_word && col > 0 ? 1 : 0;
    if (col > 0 && col + need_space + word_w <= width) {
      std::string& line = lines.back();
      if (need_space > 0) {
        line += ' ';
        col += 1;
      }
      line += word;
      col += word_w;
    } else if (word_w <= width) {
      if (col > 0) lines.emplace_back();
      lines.back() += word;
      col = word_w;
    } else {
      // A long run without a space: broken at characters, by their width.
      if (col > 0 && need_space > 0) {
        usize first = 0;
        const usize first_cw = texts::char_width(texts::next_char(word, first));
        if (col + 1 + first_cw <= width) {
          lines.back() += ' ';
          col += 1;
        } else {
          lines.emplace_back();
          col = 0;
        }
      }
      for (usize i = 0; i < word.size();) {
        const usize from = i;
        const usize cw = texts::char_width(texts::next_char(word, i));
        if (col > 0 && col + cw > width) {
          lines.emplace_back();
          col = 0;
        }
        lines.back() += word.substr(from, i - from);
        col += cw;
      }
    }
    is_first_word = false;
  }
  return lines;
}

usize nearest_sens_idx(float sens) noexcept {
  // The first of the nearest, as Rust's `min_by`; steps that do not compare
  // (a NaN) count as equal.
  usize best = 0;
  bool any = false;
  float best_d = 0.0f;
  for (usize i = 0; i < std::size(SENS_STEPS); ++i) {
    const float d = std::fabs(SENS_STEPS[i] - sens);
    if (!any) {
      best = i;
      best_d = d;
      any = true;
    } else if (d < best_d) {
      best = i;
      best_d = d;
    }
  }
  return any ? best : 4;
}

}  // namespace detail

}  // namespace larp::hle::settings::menu

#include "larp/core/i18n.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace larp::i18n {

namespace {

struct MessageEntry {
  std::string_view key;
  std::string_view value;
};

struct Catalog {
  std::string_view tag;
  std::string_view name;
  std::span<const std::string_view> aliases;
  std::span<const MessageEntry> messages;

  [[nodiscard]] std::optional<std::string_view> message(std::string_view key) const noexcept {
    const auto it = std::lower_bound(messages.begin(), messages.end(), key,
                                     [](const MessageEntry& e, std::string_view k) { return e.key < k; });
    if (it != messages.end() && it->key == key) return it->value;
    return std::nullopt;
  }
};

#include "locales.inc"

constexpr usize kCatalogCount = sizeof(kCatalogs) / sizeof(kCatalogs[0]);
constexpr usize kUnset = std::numeric_limits<usize>::max();
std::atomic<usize> g_selected{kUnset};

std::string_view trim_ascii(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

bool eq_ascii_ci(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + ('a' - 'A')) : ca;
    const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + ('a' - 'A')) : cb;
    if (la != lb) return false;
  }
  return true;
}

std::optional<std::string_view> non_empty(std::optional<std::string_view> s) noexcept {
  if (!s) return std::nullopt;
  const std::string_view t = trim_ascii(*s);
  return t.empty() ? std::nullopt : std::optional<std::string_view>(t);
}

std::optional<usize> find_index(std::string_view raw) {
  std::string_view tag = trim_ascii(raw);
  if (const usize cut = tag.find_first_of(".@"); cut != std::string_view::npos) {
    tag = tag.substr(0, cut);
  }
  if (tag.empty()) return std::nullopt;
  std::string normalized(tag);
  for (char& c : normalized) {
    if (c == '_') c = '-';
  }
  std::string_view candidate = normalized;
  while (true) {
    for (usize i = 0; i < kCatalogCount; ++i) {
      if (eq_ascii_ci(kCatalogs[i].tag, candidate)) return i;
      for (const std::string_view alias : kCatalogs[i].aliases) {
        if (eq_ascii_ci(alias, candidate)) return i;
      }
    }
    const usize dash = candidate.rfind('-');
    if (dash == std::string_view::npos) return std::nullopt;
    candidate = candidate.substr(0, dash);
  }
}

usize select_index(std::optional<std::string_view> explicit_tag, std::optional<std::string_view> env_tag,
                   std::span<const std::string_view> system_tags) {
  const auto chosen = non_empty(explicit_tag).has_value() ? non_empty(explicit_tag) : non_empty(env_tag);
  std::optional<usize> idx;
  if (chosen && !eq_ascii_ci(*chosen, "auto") && !eq_ascii_ci(*chosen, "system")) {
    idx = find_index(*chosen);
  } else {
    for (const std::string_view sys : system_tags) {
      if (const auto found = find_index(sys)) {
        idx = found;
        break;
      }
    }
  }
  return idx.value_or(kEnglishIndex);
}

std::vector<std::string> system_languages() {
  std::vector<std::string> out;
#if defined(_WIN32)
  ULONG count = 0;
  ULONG size = 0;
  if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) == 0 || size == 0) {
    return out;
  }
  std::vector<wchar_t> buf(size, L'\0');
  if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, buf.data(), &size) == 0) {
    return out;
  }
  usize pos = 0;
  while (pos < buf.size() && buf[pos] != L'\0') {
    const wchar_t* const start = buf.data() + pos;
    usize len = 0;
    while (pos + len < buf.size() && buf[pos + len] != L'\0') ++len;
    const int n = WideCharToMultiByte(CP_UTF8, 0, start, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n > 0) {
      std::string s(static_cast<usize>(n), '\0');
      WideCharToMultiByte(CP_UTF8, 0, start, static_cast<int>(len), s.data(), n, nullptr, nullptr);
      out.push_back(std::move(s));
    }
    pos += len + 1;
  }
#else
  for (const char* key : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
    if (const char* v = std::getenv(key); v != nullptr && *v != '\0') {
      out.emplace_back(v);
      break;
    }
  }
#endif
  return out;
}

const Catalog& current_catalog() noexcept {
  const usize idx = g_selected.load(std::memory_order_acquire);
  return idx < kCatalogCount ? kCatalogs[idx] : kCatalogs[kEnglishIndex];
}

}  // namespace

std::vector<std::pair<std::string_view, std::string_view>> languages() {
  std::vector<std::pair<std::string_view, std::string_view>> out;
  out.reserve(kCatalogCount);
  for (usize i = 0; i < kCatalogCount; ++i) {
    out.emplace_back(kCatalogs[i].tag, kCatalogs[i].name);
  }
  return out;
}

std::optional<std::string_view> language_tag(std::string_view tag) {
  if (const auto idx = find_index(tag)) return kCatalogs[*idx].tag;
  return std::nullopt;
}

std::optional<std::string_view> language_name(std::string_view tag) {
  if (const auto idx = find_index(tag)) return kCatalogs[*idx].name;
  return std::nullopt;
}

void initialize(std::optional<std::string_view> explicit_tag) {
  const auto specified = non_empty(explicit_tag);
  std::optional<std::string_view> env;
  if (!specified) {
    if (const char* v = std::getenv(kLanguageEnv); v != nullptr) env = std::string_view(v);
  }
  const std::vector<std::string> sys_owned = system_languages();
  std::vector<std::string_view> sys_views;
  sys_views.reserve(sys_owned.size());
  for (const std::string& s : sys_owned) sys_views.emplace_back(s);
  g_selected.store(select_index(specified, env, sys_views), std::memory_order_release);
}

void set_language(std::optional<std::string_view> tag) {
  const auto specified = non_empty(tag);
  if (specified && !eq_ascii_ci(*specified, "auto") && !eq_ascii_ci(*specified, "system")) {
    g_selected.store(find_index(*specified).value_or(kEnglishIndex), std::memory_order_release);
    return;
  }
  const std::vector<std::string> sys_owned = system_languages();
  usize idx = kEnglishIndex;
  for (const std::string& s : sys_owned) {
    if (const auto found = find_index(s)) {
      idx = *found;
      break;
    }
  }
  g_selected.store(idx, std::memory_order_release);
}

std::string_view language() noexcept { return current_catalog().tag; }

std::optional<std::string_view> lookup(std::string_view key) noexcept {
  if (const auto v = current_catalog().message(key)) return v;
  return kCatalogs[kEnglishIndex].message(key);
}

std::string_view text(std::string_view key) noexcept { return lookup(key).value_or(key); }

std::string format(std::string_view key, std::span<const std::string_view> args) {
  return detail::format_template(text(key), args);
}

usize char_width(char32_t cp) noexcept {
  const u32 c = static_cast<u32>(cp);
  if ((c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0x303E) || (c >= 0x3040 && c <= 0xA4CF) ||
      (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE10 && c <= 0xFE6F) ||
      (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x20000 && c <= 0x2FFFD)) {
    return 2;
  }
  return 1;
}

usize display_width(std::string_view s) noexcept {
  usize width = 0;
  usize i = 0;
  while (i < s.size()) {
    const u8 b0 = static_cast<u8>(s[i]);
    char32_t cp = b0;
    usize step = 1;
    if (b0 < 0x80) {
      cp = b0;
    } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = (char32_t{b0 & 0x1Fu} << 6) | (static_cast<u8>(s[i + 1]) & 0x3Fu);
      step = 2;
    } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = (char32_t{b0 & 0x0Fu} << 12) | (char32_t{static_cast<u8>(s[i + 1]) & 0x3Fu} << 6) |
           (static_cast<u8>(s[i + 2]) & 0x3Fu);
      step = 3;
    } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = (char32_t{b0 & 0x07u} << 18) | (char32_t{static_cast<u8>(s[i + 1]) & 0x3Fu} << 12) |
           (char32_t{static_cast<u8>(s[i + 2]) & 0x3Fu} << 6) | (static_cast<u8>(s[i + 3]) & 0x3Fu);
      step = 4;
    }
    width += char_width(cp);
    i += step;
  }
  return width;
}

namespace detail {

std::string_view select_tag(std::optional<std::string_view> explicit_tag, std::optional<std::string_view> env_tag,
                            std::span<const std::string_view> system_tags) {
  return kCatalogs[select_index(explicit_tag, env_tag, system_tags)].tag;
}

std::string format_template(std::string_view message, std::span<const std::string_view> args) {
  std::string out;
  out.reserve(message.size());
  while (true) {
    const usize open = message.find('{');
    if (open == std::string_view::npos) break;
    out.append(message.substr(0, open));
    const std::string_view rest = message.substr(open + 1);
    const usize close = rest.find('}');
    usize index = 0;
    bool replaced = false;
    if (close != std::string_view::npos && close > 0) {
      const auto [end, ec] = std::from_chars(rest.data(), rest.data() + close, index);
      if (ec == std::errc{} && end == rest.data() + close && index < args.size()) {
        out.append(args[index]);
        message = rest.substr(close + 1);
        replaced = true;
      }
    }
    if (!replaced) {
      out.push_back('{');
      message = rest;
    }
  }
  out.append(message);
  return out;
}

}  // namespace detail

}  // namespace larp::i18n

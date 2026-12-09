// In-process display language (port of larp-core i18n.rs, synced to 06c7b857).
// Protocol text and saved option values are kept in English.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"

namespace larp::i18n {

inline constexpr const char* kLanguageEnv = "LARP_LANGUAGE";

// Every bundled locale as `(tag, native_name)`.
[[nodiscard]] std::vector<std::pair<std::string_view, std::string_view>> languages();

// Normalizes `tag` (handling `_`, `.UTF-8`, `@variant`, aliases and subtags)
// to a bundled locale's canonical tag or native name.
[[nodiscard]] std::optional<std::string_view> language_tag(std::string_view tag);
[[nodiscard]] std::optional<std::string_view> language_name(std::string_view tag);

// Initializes the active language from `explicit_tag`, else `LARP_LANGUAGE`,
// else OS preferred UI languages, else English.
void initialize(std::optional<std::string_view> explicit_tag);

// Switches the active language at runtime (`nullopt`, `"auto"`, or `"system"`
// falls back to OS language, else English).
void set_language(std::optional<std::string_view> tag);

// Active locale tag (e.g. `"en"`, `"de"`, `"zh-CN"`).
[[nodiscard]] std::string_view language() noexcept;

// Looks up `key` in the active locale, falling back to English.
[[nodiscard]] std::optional<std::string_view> lookup(std::string_view key) noexcept;

// Like `lookup`, returning `key` itself when missing.
[[nodiscard]] std::string_view text(std::string_view key) noexcept;

// Replaces `{0}`, `{1}`, ... in `text(key)` with `args`; other braces stay literal.
[[nodiscard]] std::string format(std::string_view key, std::span<const std::string_view> args);

// Terminal / overlay column width of a single Unicode scalar value:
// 2 for CJK / full-width characters, 1 for ASCII and European Latin.
[[nodiscard]] usize char_width(char32_t cp) noexcept;

// Total overlay column width of UTF-8 `text`.
[[nodiscard]] usize display_width(std::string_view text) noexcept;

namespace detail {
[[nodiscard]] std::string_view select_tag(std::optional<std::string_view> explicit_tag,
                                          std::optional<std::string_view> env_tag,
                                          std::span<const std::string_view> system_tags);
[[nodiscard]] std::string format_template(std::string_view message, std::span<const std::string_view> args);
}  // namespace detail

}  // namespace larp::i18n

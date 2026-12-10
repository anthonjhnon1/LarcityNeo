#include "larp/core/config.h"

#include <cstdlib>
#include <system_error>
#include <vector>

namespace larp {

namespace fs = std::filesystem;

namespace {

#ifndef LARP_SOURCE_ROOT
#define LARP_SOURCE_ROOT ""
#endif

// Rust's `str::trim` on the ASCII white space a path can carry, then the
// quotes, then again (`value.trim().trim_matches('"').trim()`).
// (In UTF-8 text only the ASCII ones: 0x85 and 0xA0 are bytes of letters.)
constexpr bool is_space(char c) { return c == ' ' || (c >= 9 && c <= 13); }
constexpr bool is_space(wchar_t c) { return c == L' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0xa0; }

template <class Sv>
Sv unquoted(Sv v) {
  using C = typename Sv::value_type;
  const auto space = [](C c) { return is_space(c); };
  const auto trim = [&](auto pred) {
    while (!v.empty() && pred(v.front())) v.remove_prefix(1);
    while (!v.empty() && pred(v.back())) v.remove_suffix(1);
  };
  trim(space);
  trim([](C c) { return c == C('"'); });
  trim(space);
  return v;
}

std::optional<Path> env_path(const char* name) {
#ifdef _WIN32
  // _wgetenv keeps non-ASCII paths intact.
  std::wstring wname(name, name + std::char_traits<char>::length(name));
  const wchar_t* v = _wgetenv(wname.c_str());
  if (!v) return std::nullopt;
  return env_path_value(v);
#else
  const char* v = std::getenv(name);
  if (!v) return std::nullopt;
  const std::string_view s = unquoted(std::string_view(v));
  if (s.empty()) return std::nullopt;
  return Path(s);
#endif
}

Path normalize(const Path& p) {
  Path out;
  for (const auto& c : p) {
    if (c == ".") continue;
    if (c == "..") {
      out = out.parent_path();
      continue;
    }
    out /= c;
  }
  return out;
}

bool marker_in(const Path& dir) {
  std::error_code ec;
  return fs::is_regular_file(dir / Path(kRootMarker), ec);
}

Result<Path> default_dir(std::string_view name) {
  // A relative base is no base: it would put the folders under wherever
  // larp was started (the XDG rule; upstream #5313). Empty ones are unset
  // already (env_path).
  const auto absolute = [](const char* var) -> std::optional<Path> {
    std::optional<Path> p = env_path(var);
    if (p && !p->is_absolute()) p.reset();
    return p;
  };
  std::optional<Path> base = absolute("LOCALAPPDATA");
  if (!base) base = absolute("XDG_CACHE_HOME");
  if (!base) {
    if (auto home = absolute("HOME")) base = *home / ".cache";
  }
  if (!base) return err(Errc::NotFound);  // set LARP_CACHE_DIR and LARP_DATA_DIR
  // Not the Rust build's `larp`: the two editions keep apart what they write
  // (their caches share the shader and pipeline folders' format, their image
  // and storage caches do not), unless the environment names one folder for both.
  return *base / "larp-neo" / Path(name);
}

Result<Path> subdir(const Path& root, std::string_view sub) {
  const Path dir = root / Path(sub);
  LARP_TRY(ensure_outside_repo(dir));
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) return err(Errc::Io, ec.value());
  return dir;
}

}  // namespace

Result<Path> resolve_path(const Path& path) noexcept {
  std::error_code ec;
  Path absolute = path.is_absolute() ? path : fs::current_path(ec) / path;
  if (ec) return err(Errc::Io, ec.value());
  Path existing = absolute;
  std::vector<Path> rest;
  for (;;) {
    Path canon = fs::canonical(existing, ec);
    if (!ec) {
      for (auto it = rest.rbegin(); it != rest.rend(); ++it) canon /= *it;
      return normalize(canon);
    }
    const Path parent = existing.parent_path();
    if (parent == existing || existing.filename().empty()) return err(Errc::Io, ec.value());
    rest.push_back(existing.filename());
    existing = parent;
  }
}

Result<void> ensure_outside_repo(const Path& destination) noexcept {
  LARP_TRY_LET(resolved, resolve_path(destination));
  // 1. Below the tree this binary was built from (when that tree is marked).
  const Path built = Path(LARP_SOURCE_ROOT);
  if (!built.empty()) {
    std::error_code ec;
    const Path root = fs::canonical(built, ec);
    if (!ec && marker_in(root)) {
      auto r = resolved.begin();
      bool below = true;
      for (auto it = root.begin(); it != root.end(); ++it, ++r) {
        if (r == resolved.end() || *r != *it) {
          below = false;
          break;
        }
      }
      if (below) return err(Errc::Policy);
    }
  }
  // 2. Any ancestor that is a larp source tree (other clones and copies).
  for (Path a = resolved;; a = a.parent_path()) {
    if (marker_in(a)) return err(Errc::Policy);
    if (a.parent_path() == a || a.empty()) break;
  }
  return {};
}

std::optional<Path> env_path_value(std::wstring_view value) {
  const std::wstring_view v = unquoted(value);
  if (v.empty()) return std::nullopt;
  return Path(v);
}

std::optional<PipelinesOverride> pipelines_override(std::optional<std::wstring_view> env,
                                                    std::optional<std::string_view> setting) {
  if (env) {
    const std::wstring_view v = unquoted(*env);
    if (!v.empty()) return PipelinesOverride{Path(v), PipelinesFrom::Env};
  }
  if (!setting) return std::nullopt;
  const std::string_view v = unquoted(*setting);
  static constexpr std::string_view kDefault = "default";
  bool is_default = v.size() == kDefault.size();
  for (usize i = 0; is_default && i < v.size(); ++i) {
    const char c = v[i];
    is_default = (c >= 'A' && c <= 'Z' ? char(c + 32) : c) == kDefault[i];
  }
  if (v.empty() || is_default) return std::nullopt;
  // The file is UTF-8.
  return PipelinesOverride{Path(std::u8string_view(reinterpret_cast<const char8_t*>(v.data()), v.size())),
                           PipelinesFrom::Settings};
}

Result<Path> cache_dir_at(const Path& dir) noexcept {
  std::error_code ec;
  const Path absolute = fs::absolute(dir, ec);
  if (ec) return err(Errc::Io, ec.value());
  LARP_TRY(ensure_outside_repo(absolute));
  fs::create_directories(absolute, ec);
  if (ec) return err(Errc::Io, ec.value());
  return absolute;
}

Result<Config> Config::load() noexcept {
  Config c;
  c.game_dir = env_path("LARP_GAME_DIR");
  if (auto v = env_path("LARP_CACHE_DIR")) {
    c.cache_dir = *v;
  } else {
    LARP_TRY_LET(d, default_dir("cache"));
    c.cache_dir = d;
  }
  if (auto v = env_path("LARP_DATA_DIR")) {
    c.data_dir = *v;
  } else {
    LARP_TRY_LET(d, default_dir("data"));
    c.data_dir = d;
  }
  return c;
}

Result<Path> Config::cache_subdir(std::string_view sub) const noexcept { return subdir(cache_dir, sub); }
Result<Path> Config::data_subdir(std::string_view sub) const noexcept { return subdir(data_dir, sub); }

}  // namespace larp

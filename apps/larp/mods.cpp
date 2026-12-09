// The mods loader (mods.h; port of apps/larp mods.rs).
#include "mods.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iterator>
#include <system_error>
#include <unordered_set>
#include <utility>

#include <windows.h>

#include "larp/core/log.h"
#include "mods_text.h"

namespace larp::app::mods {

namespace {

constexpr std::string_view kModule = "larp::mods";

// A line on stdout, written at once (as run.cpp's).
void say(const std::string& line) {
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

void complain(const std::string& line) {
  std::fwrite(line.data(), 1, line.size(), stderr);
  std::fputc('\n', stderr);
}

std::optional<std::wstring> env(const wchar_t* name) {
  const wchar_t* const value = _wgetenv(name);
  if (value == nullptr) return std::nullopt;
  return std::wstring(value);
}

std::optional<std::wstring_view> view(const std::optional<std::wstring>& v) {
  if (!v) return std::nullopt;
  return std::wstring_view(*v);
}

// `std::env::current_exe`.
std::optional<std::wstring> exe_path() {
  std::wstring exe(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
  if (n == 0 || n >= exe.size()) return std::nullopt;
  exe.resize(n);
  return exe;
}

bool is_file(const std::wstring& path) {
  std::error_code ec;
  return std::filesystem::is_regular_file(std::filesystem::path(path), ec);
}

std::expected<void, u32> load_library(const std::wstring& path) {
  if (LoadLibraryW(path.c_str()) == nullptr) return std::unexpected(static_cast<u32>(GetLastError()));
  return {};
}

bool eq_ignore_ascii_case(std::string_view a, std::string_view b) {
  return text::ascii_lower(a) == text::ascii_lower(b);
}

bool has_ext(std::wstring_view path, std::string_view ext) {
  const std::optional<std::wstring_view> e = text::extension(path);
  return e && eq_ignore_ascii_case(text::os_bytes(*e), ext);
}

std::string folders(std::span<const std::wstring> paths) {
  if (paths.empty()) return "no folder";
  std::string out;
  for (const std::wstring& p : paths) {
    if (!out.empty()) out.append(", ");
    out.append(text::lossy(p));
  }
  return out;
}

// Non-system `winmm.dll` proxy loaded beside `larp.exe` by `load_winmm`.
std::optional<std::wstring>& winmm_proxy() {
  static std::optional<std::wstring> proxy;
  return proxy;
}

// Whether MFG Unlocker is asked for: LARP_MFG_UNLOCKER=1/true/on (the environment's, or the settings
// menu's start option) or LARP_MFG_UNLOCKER_DLL.
bool mfg_asked() {
  const std::optional<std::wstring> dll = env(L"LARP_MFG_UNLOCKER_DLL");
  return (dll && !dll->empty()) || mfg_enabled(view(env(L"LARP_MFG_UNLOCKER")));
}

// External MFG Unlocker detours NGX; on Ampere/Turing that often breaks larp's direct DLSS SuperSampling
// init (`0xBAD00004`) while Streamline FG still works. Ada/Blackwell use the built-in unlocker path and
// skip this.
void warn_ampere_external_unlocker_dlss(const Layer& layer) {
  if (layer.arch() != Arch::AmpereTuring) return;
  log_text(Level::Warn, kModule,
           "MFG Unlocker (external): on RTX 20/30 the unlocker's NGX detours often make larp's DLSS "
           "upscaler fail with 0xBAD00004; Streamline frame generation still works. For DLSS "
           "SuperSampling without that error, unset LARP_MFG_UNLOCKER or remove the unlocker DLL "
           "(see #818 / #1080).");
}

void streamline_picked(const Layer& layer, const FgChoice& choice,
                       const std::expected<std::wstring, MissingFile>& streamline) {
  if (!choice.streamline || !streamline) return;
  layer.prefer_streamline();
  log_text(Level::Info, kModule,
           std::format("frame generation: Streamline backend picked for MFG Unlocker (LARP_FG_BACKEND is not set) "
                       "streamline={}",
                       text::lossy(*streamline)));
}

std::wstring module_path(HMODULE module) {
  wchar_t path[520];
  const DWORD n = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
  return std::wstring(path, n < std::size(path) ? n : std::size(path));
}

std::string host_text(const std::optional<std::string>& host_name) {
  return host_name ? std::format("shown as {}", *host_name) : std::string("real name");
}

// Loads (or finds) `winmm.dll` and says which one it is: the proxy beside `larp.exe`, loaded by its full
// path, or Windows' own. Skips loading if an external MFG Unlocker already loaded.
void load_winmm(const Layer* layer, const std::optional<std::string>& host_name) {
  if (layer != nullptr && layer->external_loaded()) {
    if (const HMODULE module = GetModuleHandleW(L"winmm.dll")) {
      const std::string path = text::lossy(module_path(module));
      const std::string host = host_text(host_name);
      log_text(Level::Info, kModule,
               std::format("winmm.dll already loaded by MFG Unlocker path={} host={}", path, host));
      say(std::format("mods           winmm.dll: {} (MFG Unlocker, already loaded); program {} while it loaded", path,
                      host));
    } else {
      log_text(Level::Debug, kModule, "mods: skipping load_winmm (external MFG Unlocker already active)");
    }
    return;
  }

  std::optional<std::wstring> beside;
  if (const std::optional<std::wstring> exe = exe_path()) {
    if (const std::optional<std::wstring> dir = text::parent(*exe)) {
      std::wstring candidate = text::join(*dir, L"winmm.dll");
      if (is_file(candidate)) beside = std::move(candidate);
    }
  }
  HMODULE module = GetModuleHandleW(L"winmm.dll");
  const bool already = module != nullptr;
  if (module == nullptr) module = LoadLibraryW(beside ? beside->c_str() : L"winmm.dll");
  if (module == nullptr) {
    log_text(Level::Warn, kModule, "winmm.dll did not load");
    complain("mods: winmm.dll did not load.");
    return;
  }
  const std::wstring wide_path = module_path(module);
  const std::string path = text::lossy(wide_path);
  wchar_t system_dir[260];
  const UINT n = GetSystemDirectoryW(system_dir, static_cast<UINT>(std::size(system_dir)));
  const std::string system =
      text::ascii_lower(text::lossy(std::wstring_view(system_dir, n < std::size(system_dir) ? n : 0)));
  const bool is_system = text::ascii_lower(path).starts_with(system);
  if (!is_system && !winmm_proxy()) winmm_proxy() = wide_path;
  const std::string_view kind = is_system ? "Windows' own" : "proxy beside larp";
  const std::string_view when = already ? "already loaded at startup" : "loaded now";
  const std::string host = host_text(host_name);
  log_text(Level::Info, kModule, std::format("winmm.dll path={} kind={} when={} host={}", path, kind, when, host));
  say(std::format("mods           winmm.dll: {} ({}, {}); program {} while it loaded", path, kind, when, host));
  if (!is_system && !mfg_asked()) {
    log_text(Level::Info, kModule,
             "if this winmm.dll is MFG Unlocker, enable F10 -> Start -> MFG Unlocker (or LARP_MFG_UNLOCKER=1) and "
             "place Streamline DLLs in bin\\streamline\\");
  }
  if (is_system && beside) {
    log_text(Level::Warn, kModule, "a winmm.dll beside larp.exe exists, but Windows' own is the one loaded");
    say("mods           winmm.dll beside larp.exe NOT in use: Windows' own was loaded first");
  }
}

}  // namespace

// ---- the mods folders ----

void load_folders(std::vector<std::vector<std::wstring>> folders, std::span<const std::string_view> hosts,
                  const Load& load, const Tell& event) {
  const auto lower = [](const std::wstring& path) -> std::optional<std::string> {
    const std::optional<std::wstring_view> name = text::file_name(path);
    if (!name) return std::nullopt;
    return text::ascii_lower(text::lossy(*name));
  };
  const auto is_host = [&](const std::string& name) {
    return std::find(hosts.begin(), hosts.end(), std::string_view(name)) != hosts.end();
  };
  std::unordered_set<std::string> seen;
  const auto load_one = [&](const std::wstring& path) {
    const std::expected<void, u32> loaded = load(path);
    if (loaded) {
      event(ModEvent{ModEvent::Kind::Loaded, path, 0, {}});
      return true;
    }
    event(ModEvent{ModEvent::Kind::Failed, path, loaded.error(), {}});
    return false;
  };
  for (std::vector<std::wstring>& files : folders) {
    std::stable_sort(files.begin(), files.end(),
                     [](const std::wstring& a, const std::wstring& b) { return text::compare_paths(a, b) < 0; });
    // The folder's host: the first one whose name no earlier folder had.
    usize host = files.size();
    for (usize i = 0; i < files.size(); ++i) {
      const std::optional<std::string> name = lower(files[i]);
      if (name && is_host(*name) && !seen.contains(*name)) {
        host = i;
        break;
      }
    }
    const bool has_host = host != files.size();
    std::vector<usize> waiting;
    bool host_loaded = false;
    for (usize i = 0; i < files.size(); ++i) {
      std::optional<std::string> name = lower(files[i]);
      if (!name) continue;
      if (!seen.insert(std::move(*name)).second) continue;
      if (has_host && has_ext(files[i], "asi")) {
        waiting.push_back(i);
      } else if (i == host) {
        host_loaded = load_one(files[i]);
      } else {
        load_one(files[i]);
      }
    }
    for (const usize asi : waiting) {
      if (has_host && host_loaded) {
        event(ModEvent{ModEvent::Kind::LeftToHost, files[asi], 0, files[host]});
      } else {
        load_one(files[asi]);
      }
    }
  }
}

bool mods_off(std::optional<std::wstring_view> value) noexcept {
  return value && text::well_formed(*value) && text::trimmed(*value) == L"1";
}

std::vector<std::wstring> mod_dirs(std::optional<std::wstring_view> exe, std::optional<std::wstring_view> local) {
  std::vector<std::wstring> dirs;
  if (exe) {
    if (const std::optional<std::wstring> bin = text::parent(*exe)) {
      if (const std::optional<std::wstring> root = text::parent(*bin)) dirs.push_back(text::join(*root, L"mods"));
      dirs.push_back(text::join(*bin, L"mods"));
    }
  }
  if (local) dirs.push_back(text::join(text::join(*local, kLocalFolder), L"mods"));
  return dirs;
}

std::optional<std::vector<std::wstring>> mod_files(const std::wstring& dir) {
  std::error_code ec;
  std::filesystem::directory_iterator it(std::filesystem::path(dir), ec);
  if (ec) return std::nullopt;
  std::vector<std::wstring> files;
  for (const std::filesystem::directory_iterator end; it != end; it.increment(ec)) {
    if (ec) break;
    std::wstring path = text::join(dir, it->path().filename().native());
    if (is_file(path) && (has_ext(path, "dll") || has_ext(path, "asi"))) files.push_back(std::move(path));
  }
  return files;
}

EventLines lines_of(const ModEvent& event) {
  const std::string name = text::file_stem(event.path);
  const std::string path = text::lossy(event.path);
  EventLines out;
  switch (event.kind) {
    case ModEvent::Kind::Loaded:
      out.log = std::format("mod loaded mod_name={} path={}", name, path);
      out.err = std::format("Mod {} loaded ({}).", name, path);
      break;
    case ModEvent::Kind::Failed:
      out.warn = true;
      out.log = std::format("mod failed to load mod_name={} path={} error={}", name, path, event.code);
      out.err = std::format("Mod {} did not load (Windows error {}): running without it.", name, event.code);
      break;
    case ModEvent::Kind::LeftToHost: {
      const std::optional<std::wstring_view> host_file = text::file_name(event.host);
      out.log = std::format("mod left to its plugin host mod_name={} path={} host={}", name, path,
                            text::lossy(event.host));
      out.err = std::format("Mod {}: left to {}, which loads the .asi files beside it.", name,
                            text::lossy(host_file.value_or(std::wstring_view{})));
      break;
    }
  }
  return out;
}

void load_menyoo() {
  if (mods_off(view(env(L"LARP_NO_MODS")))) return;
  const auto exe = exe_path();
  if (!exe) {
    log_text(Level::Warn, kModule, "Menyoo: could not resolve executable path");
    return;
  }
  const auto dll = std::filesystem::path(*exe).parent_path().parent_path() /
                   L"optional-mods" / L"Menyoo" / L"MenyooDX12.dll";
  const auto loaded = load_library(dll.wstring());
  if (!loaded) {
    log_text(Level::Warn, kModule, std::format("Menyoo: LoadLibrary failed error={} path={}",
                                             loaded.error(), text::lossy(dll.wstring())));
    return;
  }
  log_text(Level::Info, kModule, std::format("Menyoo: DLL loaded path={}", text::lossy(dll.wstring())));
}

void load_mods(std::span<const std::string_view> hosts) {
  if (mods_off(view(env(L"LARP_NO_MODS")))) return;
  std::vector<std::vector<std::wstring>> found;
  for (const std::wstring& dir : mod_dirs(view(exe_path()), view(env(L"LOCALAPPDATA")))) {
    if (std::optional<std::vector<std::wstring>> files = mod_files(dir)) found.push_back(std::move(*files));
  }
  load_folders(std::move(found), hosts, load_library, [](const ModEvent& event) {
    const EventLines lines = lines_of(event);
    log_text(lines.warn ? Level::Warn : Level::Info, kModule, lines.log);
    complain(lines.err);
  });
}

// ---- MFG Unlocker ----

std::string_view arch_name(Arch arch) noexcept {
  switch (arch) {
    case Arch::Blackwell: return "Blackwell";
    case Arch::Ada: return "Ada";
    case Arch::AmpereTuring: return "AmpereTuring";
    case Arch::Other: break;
  }
  return "Other";
}

bool mfg_enabled(std::optional<std::wstring_view> value) {
  if (!value || !text::well_formed(*value)) return false;
  const std::string v = text::ascii_lower(text::lossy(text::trimmed(*value)));
  return v == "1" || v == "true" || v == "on";
}

std::vector<std::wstring> mfg_candidates(std::optional<std::wstring_view> explicit_dll,
                                         std::optional<std::wstring_view> exe,
                                         std::optional<std::wstring_view> local) {
  if (explicit_dll && !explicit_dll->empty()) return {std::wstring(*explicit_dll)};
  std::vector<std::wstring> dirs;
  std::optional<std::wstring> bin_winmm;
  if (exe) {
    if (const std::optional<std::wstring> bin = text::parent(*exe)) {
      dirs.push_back(text::join(*bin, L"mfg"));
      if (const std::optional<std::wstring> root = text::parent(*bin)) dirs.push_back(text::join(*root, L"mfg"));
      bin_winmm = text::join(*bin, L"winmm.dll");
    }
  }
  if (local) {
    const std::wstring own = text::join(*local, kLocalFolder);
    dirs.push_back(text::join(own, L"mfg"));
    dirs.push_back(text::join(own, L"mfg-unlocker"));
    const std::wstring darner = text::join(*local, L"darner");
    dirs.push_back(text::join(darner, L"mfg"));
    // Darner's packaged layout uses `mfg-unlocker\` (not only `mfg\`).
    dirs.push_back(text::join(darner, L"mfg-unlocker"));
  }
  std::vector<std::wstring> candidates;
  for (const std::wstring& dir : dirs) {
    candidates.push_back(text::join(dir, L"winmm.dll"));
    candidates.push_back(text::join(dir, L"MFGUnlocker.dll"));
  }
  if (bin_winmm) candidates.push_back(std::move(*bin_winmm));
  return candidates;
}

FgChoice fg_choice(bool unlocker, bool backend_named, bool streamline, bool proxy) noexcept {
  const auto leave = [](std::optional<Missing> warn) { return FgChoice{false, warn}; };
  if (!unlocker) return leave(std::nullopt);
  // Streamline's own start says what it misses.
  if (backend_named) return leave(proxy ? std::nullopt : std::optional<Missing>(Missing::Proxy));
  if (streamline && proxy) return FgChoice{true, std::nullopt};
  if (proxy) return leave(Missing::Streamline);
  if (streamline) return leave(Missing::Proxy);
  return leave(Missing::Both);
}

std::string fg_warning(Missing missing, const MissingFile* streamline, std::span<const std::wstring> proxy) {
  std::vector<std::string> lines;
  if (missing == Missing::Proxy || missing == Missing::Both) {
    lines.push_back(std::format("MFG Unlocker: its winmm.dll was not found (looked for: {}), so it is not loaded",
                                folders(proxy)));
    lines.emplace_back("put it in the mfg folder beside larp.exe, or set LARP_MFG_UNLOCKER_DLL to the file");
  }
  if (missing == Missing::Streamline || missing == Missing::Both) {
    const std::string_view file = streamline != nullptr ? std::string_view(streamline->file) : "sl.interposer.dll";
    const std::span<const std::wstring> searched =
        streamline != nullptr ? std::span<const std::wstring>(streamline->searched) : std::span<const std::wstring>{};
    lines.push_back(std::format(
        "MFG Unlocker: Streamline's {} was not found (looked in: {}), so frame generation stays on the ngx "
        "backend, where the unlocker refuses DLSS frame generation",
        file, folders(searched)));
    lines.emplace_back("put sl.interposer.dll, sl.common.dll, sl.dlss_g.dll, sl.reflex.dll and sl.pcl.dll in the "
                       "streamline folder beside larp.exe, or set LARP_STREAMLINE_DIR to their folder");
  }
  std::string out;
  for (const std::string& line : lines) {
    if (!out.empty()) out.append("\n  ");
    out.append(line);
  }
  return out;
}

bool should_use_builtin_unlocker(bool has_dll, bool explicit_dll, Arch arch) noexcept {
  return !has_dll && !explicit_dll && arch != Arch::AmpereTuring;
}

void load_mfg(const Layer* layer) {
  if (!mfg_asked()) return;
  if (layer == nullptr) {
    log_text(Level::Debug, kModule, "MFG Unlocker asked for: this build has no frame generation layer");
    return;
  }
  const std::optional<std::wstring> named = env(L"LARP_MFG_UNLOCKER_DLL");
  const bool explicit_dll = named && !named->empty();
  const std::vector<std::wstring> searched =
      mfg_candidates(view(named), view(exe_path()), view(env(L"LOCALAPPDATA")));
  std::optional<std::wstring> dll;
  for (const std::wstring& candidate : searched) {
    if (is_file(candidate)) {
      dll = candidate;
      break;
    }
  }
  const std::optional<std::wstring> beside_proxy = explicit_dll ? std::nullopt : winmm_proxy();
  const Arch arch = layer->arch();
  if (should_use_builtin_unlocker(dll.has_value() || beside_proxy.has_value(), explicit_dll, arch)) {
    log_text(Level::Info, kModule,
             std::format("LARP_MFG_UNLOCKER=1: built-in native MFG unlocker active (no external mfg\\winmm.dll "
                         "needed on RTX 40/50) arch={}",
                         arch_name(arch)));
    return;
  }
  const std::optional<std::wstring> backend = env(L"LARP_FG_BACKEND");
  const bool backend_named = backend && !text::trimmed(*backend).empty();
  const std::expected<std::wstring, MissingFile> streamline = layer->find_streamline();
  const bool has_proxy = dll.has_value() || beside_proxy.has_value();
  const FgChoice choice = fg_choice(true, backend_named, streamline.has_value(), has_proxy);
  if (choice.warn) {
    log_text(Level::Warn, kModule,
             fg_warning(*choice.warn, streamline ? nullptr : &streamline.error(), searched));
  }
  const bool already_loaded_beside =
      beside_proxy && (!dll || eq_ignore_ascii_case(text::lossy(*dll), text::lossy(*beside_proxy)));
  if (already_loaded_beside) {
    const std::string proxy = text::lossy(*beside_proxy);
    layer->set_external_loaded(true);
    streamline_picked(*layer, choice, streamline);
    log_text(Level::Info, kModule,
             std::format("MFG Unlocker active via winmm.dll proxy already loaded beside larp.exe (Backspace opens "
                         "its menu) path={}",
                         proxy));
    complain(std::format("MFG Unlocker active ({}). Backspace opens its menu.", proxy));
    warn_ampere_external_unlocker_dlss(*layer);
    return;
  }
  if (!dll) return;
  const std::string shown = text::lossy(*dll);
  if (!streamline && !backend_named) {
    log_text(Level::Warn, kModule,
             std::format("MFG Unlocker DLL not loaded because Streamline runtime is missing (avoids 0xBAD00001 on "
                         "NGX) path={}",
                         shown));
    return;
  }
  if (const std::expected<void, u32> loaded = load_library(*dll)) {
    layer->set_external_loaded(true);
    streamline_picked(*layer, choice, streamline);
    log_text(Level::Info, kModule, std::format("MFG Unlocker loaded (Backspace opens its menu) path={}", shown));
    complain(std::format("MFG Unlocker loaded ({}). Backspace opens its menu.", shown));
    warn_ampere_external_unlocker_dlss(*layer);
  } else {
    log_text(Level::Warn, kModule,
             std::format("MFG Unlocker failed to load path={} error={}", shown, loaded.error()));
    complain(std::format("MFG Unlocker did not load (Windows error {}): running without it.", loaded.error()));
  }
}

// ---- the start ----

void load_all(host_name::Guard host, const Layer* layer, std::span<const std::string_view> hosts) {
  load_mfg(layer);
  load_winmm(layer, host.shown_as());
  load_mods(hosts);
  host.reset();
}

}  // namespace larp::app::mods

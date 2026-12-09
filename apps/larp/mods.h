// Native mod DLL/ASI loader and MFG Unlocker loader for `larp` (port of apps/larp mods.rs, as the released
// source has it).
//
// - Built-in `mods\` loader: loads every `.dll` / `.asi` in `<larp-root>\mods`, `<exe-dir>\mods` and
//   `%LOCALAPPDATA%\larp-neo\mods` (deduplicated by file name). `LARP_NO_MODS=1` disables it.
//   In a folder that holds a plugin host the release knows (`hosts`), the `.asi` files are left to the
//   host, which loads them itself, once it has loaded; if it fails to load, they are loaded as without it.
//   The release's AMD line has no such hosts: its list is empty.
// - `LARP_MFG_UNLOCKER=1` (or `true`/`on`) or `LARP_MFG_UNLOCKER_DLL=<path>`: the layer's built-in MFG
//   unlocker, and an external MFG Unlocker DLL (`winmm.dll` or `MFGUnlocker.dll`) loaded before the D3D12
//   device or Streamline starts when one is there (Streamline picked with it, `fg_choice`).
// - A `winmm.dll` proxy beside `larp.exe`: loaded here, first, by its full path, instead of while Windows
//   starts the process (`winmm.dll` is delay-loaded, cmake/Mods.cmake); the log and the run summary say
//   which `winmm.dll` was loaded and from where.
// - `LARP_HOST_NAME=<file name>` (host_name.h): the main module goes by that name while all of the above
//   load, for mods that only start in a host program they know.
//
// What is Neo's own: the third folder is under `%LOCALAPPDATA%\larp-neo` (the release's is `larp`), as
// everything this edition keeps there (core/config.h); the regular build's folder is never read. The
// launchers start the program with only their own LARP_ variables, so the variables above are lines of
// `neo-switches.txt` beside larp.exe (neo_switches.h), read into the environment first thing in `main`.
//
// Nothing here is on a file's or a frame's path: every folder is read once, at the start of `larp run
// --execute`, and a missing folder costs one failed directory open.
#pragma once

#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "host_name.h"
#include "larp/core/base.h"

namespace larp::app::mods {

// This edition's folder under %LOCALAPPDATA% (core/config.cpp).
inline constexpr std::wstring_view kLocalFolder = L"larp-neo";

// ---- the mods folders ----

// What happened to one mod file in `load_folders`.
struct ModEvent {
  enum class Kind : u8 {
    Loaded,      // larp loaded it
    Failed,      // larp's LoadLibraryW failed with `code` (a Windows error)
    LeftToHost,  // an `.asi` beside a plugin host that larp loaded: the host loads it
  };
  Kind kind = Kind::Loaded;
  std::wstring path;
  u32 code = 0;
  std::wstring host;
  friend bool operator==(const ModEvent&, const ModEvent&) = default;
};

using Load = std::function<std::expected<void, u32>(const std::wstring&)>;
using Tell = std::function<void(const ModEvent&)>;

// Loads the mods of `folders` (each one's `.dll` and `.asi` files, the folders in search order) with
// `load`, by file name within a folder, a file name already seen in an earlier folder skipped, and tells
// `event` what happened to each. `hosts`: the plugin hosts that load every `.asi` in their own folder
// themselves (lowercase file names). In a folder with a plugin host larp loads (one that is not a
// duplicate of a host in an earlier folder), the `.asi` files wait for the host's result: left to the host
// once it has loaded, else loaded by larp after it, as without a host.
void load_folders(std::vector<std::vector<std::wstring>> folders, std::span<const std::string_view> hosts,
                  const Load& load, const Tell& event);

// The plugin hosts of the Rust source this program is built with (cmake/Mods.cmake reads them from its
// mods.rs): the release's, none for the AMD line. Defined in mods_hosts.cpp, in `larp` only.
[[nodiscard]] std::span<const std::string_view> release_hosts() noexcept;

// Whether a value of LARP_NO_MODS turns the loader off.
[[nodiscard]] bool mods_off(std::optional<std::wstring_view> value) noexcept;

// The mods folders, in search order: `<larp-root>\mods`, `<exe-dir>\mods`, `<local>\larp-neo\mods`. `exe`
// is the program's path, `local` %LOCALAPPDATA%.
[[nodiscard]] std::vector<std::wstring> mod_dirs(std::optional<std::wstring_view> exe,
                                                 std::optional<std::wstring_view> local);

// The `.dll` and `.asi` files of a folder, in the directory's order; none when it cannot be read.
[[nodiscard]] std::optional<std::vector<std::wstring>> mod_files(const std::wstring& dir);

// The lines of an event: the log's (`warn`: at that level) and the one for stderr.
struct EventLines {
  bool warn = false;
  std::string log;
  std::string err;
};
[[nodiscard]] EventLines lines_of(const ModEvent& event);

// Loads `.dll` and `.asi` mods from the mods folders (`load_folders`).
void load_menyoo();
void load_mods(std::span<const std::string_view> hosts);

// ---- MFG Unlocker ----

// The layer's `mfg::Arch`.
enum class Arch : u8 { Blackwell, Ada, AmpereTuring, Other };
[[nodiscard]] std::string_view arch_name(Arch arch) noexcept;

// A file of Streamline's that is not there, and the folders it was looked for in (`slfg::MissingFile`).
struct MissingFile {
  std::string file;
  std::vector<std::wstring> searched;
};

// What the loader asks of the GPU layer (the release's `larp_hle::mfg` and `larp_hle::slfg`).
struct Layer {
  Arch (*arch)();
  bool (*external_loaded)();
  void (*set_external_loaded)(bool loaded);
  // `slfg::find_runtime`: Streamline's folder, or the first file missing.
  std::expected<std::wstring, MissingFile> (*find_streamline)();
  // `slfg::prefer`.
  void (*prefer_streamline)();
};
// The Rust layer's (mods_layer_rust.cpp, in `larp` only); null in a program without it, which has no frame
// generation to unlock.
[[nodiscard]] const Layer* rust_layer() noexcept;

// `mfg::enabled`: whether a value of LARP_MFG_UNLOCKER is `1`, `true` or `on`.
[[nodiscard]] bool mfg_enabled(std::optional<std::wstring_view> value);

// Where an external MFG Unlocker DLL (`winmm.dll` or `MFGUnlocker.dll`) is looked for, in order:
// `explicit_dll` (LARP_MFG_UNLOCKER_DLL) alone when set, else the `mfg` folders, falling back to a
// `winmm.dll` proxy beside `larp.exe`.
[[nodiscard]] std::vector<std::wstring> mfg_candidates(std::optional<std::wstring_view> explicit_dll,
                                                       std::optional<std::wstring_view> exe,
                                                       std::optional<std::wstring_view> local);

// What MFG Unlocker needs that is not there.
enum class Missing : u8 { Streamline, Proxy, Both };

// What is done about the frame generation backend at the start.
struct FgChoice {
  // The Streamline backend is picked for the unlocker; else the backend is as without it.
  bool streamline = false;
  // What the one warning is of, if there is one.
  std::optional<Missing> warn;
  friend bool operator==(const FgChoice&, const FgChoice&) = default;
};

// The frame generation backend with MFG Unlocker. The unlocker lets DLSS frame generation through only
// once Streamline has started. So with the unlocker asked for (`unlocker`), no backend named by the user
// (`backend_named`: LARP_FG_BACKEND is set), Streamline's files found (`streamline`) and the unlocker's
// `winmm.dll` found (`proxy`), Streamline is picked. A backend the user named stands; without the unlocker
// nothing is done. Whatever is missing is warned of once and the backend left as it was.
[[nodiscard]] FgChoice fg_choice(bool unlocker, bool backend_named, bool streamline, bool proxy) noexcept;

// The one warning of `fg_choice`: each file missing, where it was looked for and what follows, then what
// to do on a line of its own.
[[nodiscard]] std::string fg_warning(Missing missing, const MissingFile* streamline,
                                     std::span<const std::wstring> proxy);

[[nodiscard]] bool should_use_builtin_unlocker(bool has_dll, bool explicit_dll, Arch arch) noexcept;

// Loads MFG Unlocker before D3D12 / Streamline initialization when requested, and picks the frame
// generation backend it works with (`fg_choice`).
void load_mfg(const Layer* layer);

// ---- the start ----

// Loads MFG Unlocker, `winmm.dll` (a proxy beside `larp.exe`, else Windows' own), and `mods\`, in that
// order. `host` (from `host_name::apply`, called before anything else that can load a mod) is dropped,
// and the main module's real name back, when they are loaded.
void load_all(host_name::Guard host, const Layer* layer, std::span<const std::string_view> hosts);

}  // namespace larp::app::mods

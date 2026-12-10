// The system check of the start (design/LOW-END-MODE.md): what this PC is, and the settings recommended
// for it. It only says: nothing is ever applied, the player's own values are compared and left.
//
//   probe()      asks Windows (DXGI, the registry, a few calls); every part that fails is "unknown".
//   recommend()  a plain function from the PC and the player's choices to the advice: the graphics mode,
//                settings.ini and options.ini lines, and the fixes outside the program, each with its
//                reason. The unit tests give it written PCs.
//   check()      both at once, for a caller that shows the result itself (a launcher): the PC, the
//                choices it was given and the advice. No output, no file, no log line.
//   block(), advisor_lines(), file_text()   the texts, from those structs alone.
//   run()        the start's own use of it, after the settings file was read: the block "System check" on
//                stdout (play.log), the [advisor] lines on stderr unless LARP_NO_ADVISOR=1, and
//                recommended-settings.txt beside options.ini, written anew at each start.
//
// Only probe(), check(), current_run() and run() touch the PC (syscheck_win.cpp); everything else takes
// its PC as a Profile, which is how the unit tests give it written ones.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "graphics_mode.h"
#include "larp/core/base.h"

namespace larp::app::syscheck {

enum class Vendor : u8 { Unknown, Nvidia, Amd, Intel };
[[nodiscard]] Vendor vendor_of(u32 pci_id) noexcept;

// What a card's name says of it. `ray_tracing` is none for a name the rules do not know.
struct CardKind {
  std::optional<bool> ray_tracing;
  bool dlss = false;  // an RTX card: DLSS is there; FSR runs on every card
};
[[nodiscard]] CardKind card_kind(Vendor vendor, std::string_view name) noexcept;

// The PC. Every field that could not be read is none (or empty, or 0 for a count).
struct Profile {
  // The card the layer takes (the first high-performance adapter).
  std::string card;
  Vendor vendor = Vendor::Unknown;
  // What DXGI reports when it is not the card's own vendor (the kernel's): a DXGI wrapper such as OptiScaler
  // spoofing it (#76). None when they agree or the kernel could not be asked.
  std::optional<Vendor> dxgi_vendor;
  std::optional<u64> vram_mb;
  std::optional<u64> budget_mb;  // what Windows lets this process use of it now
  std::string driver;            // the user-mode driver's version, as 32.0.15.6094
  u32 cards = 0;                 // the hardware adapters DXGI lists
  std::optional<u32> shader_heap_mb;  // NVIDIA's shader cache size of the profile (not read by this build yet)
  std::optional<bool> on_battery;
  // The processor.
  std::string cpu;
  std::optional<u32> cores;
  std::optional<u32> threads;
  std::optional<u32> mhz;
  std::optional<bool> hybrid;  // cores of two efficiency classes
  std::optional<u32> dies;     // separate third-level caches of the largest size
  // Memory and the page file.
  std::optional<u64> ram_mb;
  std::optional<u64> ram_free_mb;
  std::optional<u64> pagefile_mb;  // 0: none
  std::string pagefile_at;         // as Windows names it, e.g. C:\pagefile.sys
  // The drive of the game's folder: whether it seeks (a hard disk).
  std::optional<bool> game_on_hdd;
  // The main display's mode.
  std::optional<u32> display_w;
  std::optional<u32> display_h;
  std::optional<u32> display_hz;
  // Windows.
  std::optional<u32> windows_build;
  std::optional<bool> hags;       // hardware-accelerated GPU scheduling
  std::optional<bool> game_mode;
};

// What the player chose.
struct Current {
  gfxmode::Mode mode = gfxmode::Mode::Default;
  bool mode_chosen = false;  // LARP_GRAPHICS_MODE is set at all
  bool amd_flavor = false;
  bool series_s = false;
  bool advisor_off = false;  // LARP_NO_ADVISOR=1
  // LARP_PRELOAD_THREADS as the launcher set it; none: the layer's own count (`auto`).
  std::optional<std::string> preload_threads;
  // The settings this run gives the title, by key (hle::settings::running_text); a key left out is the
  // title's own value.
  std::map<std::string, std::string, std::less<>> settings;
};

enum class Where : u8 { OptionsIni, SettingsIni, Fix };
struct Item {
  Where where = Where::Fix;
  std::string key;    // empty for a fix
  std::string value;  // the recommended value; for a fix, what to do
  std::string why;
  std::string has;       // what the player has now, where it differs and is known
  bool by_mode = false;  // the recommended graphics mode gives this by itself, unless the file names a value
};
struct Advice {
  gfxmode::Mode mode = gfxmode::Mode::Default;
  std::string mode_why;
  std::vector<Item> items;         // what to change; empty: nothing
  std::vector<std::string> notes;  // worth knowing, nothing to change
};
[[nodiscard]] Advice recommend(const Profile& pc, const Current& now);

// Whether the start recommends the mode in one line: the advice names a mode, the player runs `default`
// without having chosen it, and the advisor is not turned off.
[[nodiscard]] bool recommends_mode(const Advice& advice, const Current& now) noexcept;
// That line, without the `[advisor] ` in front.
[[nodiscard]] std::string mode_line(const Profile& pc, const Advice& advice);

// The block of the log: its lines, the first being `System check`.
[[nodiscard]] std::vector<std::string> block(const Profile& pc, const Current& now, const Advice& advice);
// The [advisor] lines of stderr (each with its prefix); none when the advisor is off or nothing is
// recommended.
[[nodiscard]] std::vector<std::string> advisor_lines(const Profile& pc, const Current& now, const Advice& advice);
// recommended-settings.txt: the findings and lines ready to copy.
[[nodiscard]] std::string file_text(const Profile& pc, const Current& now, const Advice& advice);

// Asks Windows. `game_dir`: the game's folder, for its drive. No output.
[[nodiscard]] Profile probe(const Path& game_dir);
// The choices of this process: the graphics mode and the variables of the environment, and the settings
// hle::settings::load read (none before it). No output. Another program fills a Current itself, from
// options.ini and settings.ini as it reads them.
[[nodiscard]] Current current_run(bool series_s);
// The PC asked, with the advice for the choices given. No output.
struct Report {
  Profile pc;
  Current now;
  Advice advice;
  double probe_ms = 0.0;  // what asking Windows took
};
[[nodiscard]] Report check(const Path& game_dir, const Current& now);
// The whole check, after hle::settings::load. `title_exe`: the title's program (its folder is the
// game's); `series_s`: the console this run is.
void run(const Path& title_exe, bool series_s);

}  // namespace larp::app::syscheck

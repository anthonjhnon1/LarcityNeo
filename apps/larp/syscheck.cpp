// The system check's decisions and texts (syscheck.h); what asks Windows is syscheck_win.cpp.
#include "syscheck.h"

#include <format>
#include <iterator>

namespace larp::app::syscheck {

namespace {

using gfxmode::Mode;

// A card's dedicated memory as Windows reports it is a little under its nominal size (a "8 GB" card:
// 7,956 to 8,192 MiB), so the classes are cut half a GiB above.
constexpr u64 kFourGbCard = 4608;
constexpr u64 kSixGbCard = 6656;
constexpr u64 kEightGbCard = 8704;
constexpr u64 kSixteenGbMemory = 16896;
constexpr u64 kEightGbMemory = 8704;
// Memory and page file together (the commit limit) below which a page file is advised whatever the card.
constexpr u64 kCommitTarget = 40000;

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool same_word(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i)
    if (lower(a[i]) != lower(b[i])) return false;
  return true;
}

// Where `word` is in `text`, any case; npos if nowhere.
usize find_word(std::string_view text, std::string_view word) noexcept {
  if (word.empty() || text.size() < word.size()) return std::string_view::npos;
  for (usize i = 0; i + word.size() <= text.size(); ++i)
    if (same_word(text.substr(i, word.size()), word)) return i;
  return std::string_view::npos;
}

// The first number of three digits or more at or after `from`; 0 if none.
u32 model_number(std::string_view name, usize from) noexcept {
  for (usize i = from; i < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') continue;
    u32 n = 0;
    usize digits = 0;
    for (; i < name.size() && name[i] >= '0' && name[i] <= '9' && digits < 6; ++i, ++digits)
      n = n * 10 + static_cast<u32>(name[i] - '0');
    if (digits >= 3) return n;
  }
  return 0;
}

int rank(Mode mode) noexcept { return mode == Mode::Lowest ? 2 : mode == Mode::Low ? 1 : 0; }

u64 whole_gb(u64 mb) noexcept { return (mb + 512) / 1024; }

std::string_view vendor_name(Vendor v) noexcept {
  switch (v) {
    case Vendor::Nvidia: return "NVIDIA";
    case Vendor::Amd: return "AMD";
    case Vendor::Intel: return "Intel";
    case Vendor::Unknown: break;
  }
  return "unknown vendor";
}

std::string_view yes_no(std::optional<bool> v, std::string_view yes, std::string_view no) noexcept {
  return !v ? std::string_view("unknown") : *v ? yes : no;
}

template <class T>
std::string or_unknown(const std::optional<T>& v, std::string_view unit = "") {
  return v ? std::format("{}{}", *v, unit) : std::string("unknown");
}

// The upscaler modes from the largest render size to the smallest.
constexpr std::string_view kUpscalerModes[] = {"native",   "ultra quality", "quality",
                                               "balanced", "performance",   "ultra performance"};
std::optional<usize> upscaler_mode_rank(std::string_view mode) noexcept {
  for (usize i = 0; i < std::size(kUpscalerModes); ++i)
    if (same_word(kUpscalerModes[i], mode)) return i;
  return std::nullopt;
}

const std::string* setting_of(const Current& now, std::string_view key) {
  const auto at = now.settings.find(key);
  return at == now.settings.end() ? nullptr : &at->second;
}

std::string_view where_name(Where where) noexcept {
  switch (where) {
    case Where::OptionsIni: return "options.ini ";
    case Where::SettingsIni: return "settings.ini";
    case Where::Fix: break;
  }
  return "to do       ";
}

std::string item_text(const Item& item) {
  std::string text = item.where == Where::Fix ? item.value : std::format("{} = {}", item.key, item.value);
  text += std::format("  - {}", item.why);
  if (!item.has.empty()) text += std::format(" (you have {})", item.has);
  if (item.by_mode) text += " [the graphics mode gives this]";
  return text;
}

}  // namespace

Vendor vendor_of(u32 pci_id) noexcept {
  switch (pci_id) {
    case 0x10DE: return Vendor::Nvidia;
    case 0x1002:
    case 0x1022: return Vendor::Amd;
    case 0x8086: return Vendor::Intel;
    default: return Vendor::Unknown;
  }
}

CardKind card_kind(Vendor vendor, std::string_view name) noexcept {
  CardKind kind;
  switch (vendor) {
    case Vendor::Nvidia:
      if (find_word(name, "RTX") != std::string_view::npos) {
        kind.ray_tracing = true;
        kind.dlss = true;
      } else if (find_word(name, "GTX") != std::string_view::npos || find_word(name, "GT ") != std::string_view::npos) {
        kind.ray_tracing = false;
      }
      break;
    case Vendor::Amd: {
      // Radeon RX: hardware ray tracing from the 6000 series on.
      const usize rx = find_word(name, "RX ");
      if (rx != std::string_view::npos) {
        const u32 model = model_number(name, rx);
        if (model != 0) {
          kind.ray_tracing = model >= 6000;
          kind.hags = model >= 7000;
        }
      }
      break;
    }
    case Vendor::Intel:
      if (find_word(name, "Arc") != std::string_view::npos) kind.ray_tracing = true;
      else if (find_word(name, "UHD") != std::string_view::npos ||
               find_word(name, "HD Graphics") != std::string_view::npos)
        kind.ray_tracing = false;
      break;
    case Vendor::Unknown: break;
  }
  return kind;
}

Advice recommend(const Profile& pc, const Current& now) {
  Advice advice;
  const CardKind kind = card_kind(pc.vendor, pc.card);
  const u64 vram = pc.vram_mb.value_or(0);
  const bool small_card = pc.vram_mb && vram <= kEightGbCard;

  // The mode, by the card's memory first.
  if (pc.vram_mb && vram <= kFourGbCard) {
    advice.mode = Mode::Lowest;
    advice.mode_why = std::format("{} GB card: the game's streamed textures and targets do not fit it", whole_gb(vram));
  } else if (small_card) {
    advice.mode = Mode::Low;
    advice.mode_why = std::format("{} GB card: the game's streamed textures and targets fill it", whole_gb(vram));
  } else if (kind.ray_tracing && !*kind.ray_tracing) {
    advice.mode = Mode::Low;
    advice.mode_why = "a card without hardware ray tracing";
  } else if (pc.ram_mb && *pc.ram_mb <= kEightGbMemory) {
    advice.mode = Mode::Low;
    advice.mode_why = std::format("{} GB of memory: what the card cannot hold has nowhere to go", whole_gb(*pc.ram_mb));
  }
  // The mode whose values are compared: the recommended one, or the player's if that is lower still.
  const Mode target = rank(now.mode) > rank(advice.mode) ? now.mode : advice.mode;

  const auto add = [&](Where where, std::string_view key, std::string_view value, std::string_view why,
                       std::string_view has = {}, bool by_mode = false) {
    advice.items.push_back(
        Item{where, std::string(key), std::string(value), std::string(why), std::string(has), by_mode});
  };
  // A settings.ini value, unless the run has it already.
  const auto setting = [&](std::string_view key, std::string_view value, std::string_view why, bool by_mode) {
    const std::string* const has = setting_of(now, key);
    if (has != nullptr && same_word(*has, value)) return;
    add(Where::SettingsIni, key, value, why, has != nullptr ? std::string_view(*has) : std::string_view(), by_mode);
  };

  if (advice.mode != Mode::Default) {
    if (rank(now.mode) < rank(advice.mode))
      add(Where::OptionsIni, "graphics_mode", gfxmode::name(advice.mode), advice.mode_why, gfxmode::name(now.mode));
    // What the mode gives: listed where this run does not have it (a value of the file stands over the
    // mode, so the player is told of it).
    for (const gfxmode::Entry& e : gfxmode::settings(target)) setting(e.name, e.value, e.why, true);
    // Beyond the mode: the upscaler, by the card.
    const std::string_view upscaler = kind.dlss ? "dlss" : "fsr";
    const std::string* const has_upscaler = setting_of(now, "upscaler");
    if (has_upscaler == nullptr || same_word(*has_upscaler, "off"))
      setting("upscaler", upscaler,
              kind.dlss ? "an RTX card: DLSS renders at a part of the output's size"
                        : "FSR renders at a part of the output's size on every card",
              false);
    const std::string_view scale =
        pc.vram_mb && vram <= kFourGbCard ? "performance" : pc.vram_mb && vram <= kSixGbCard ? "balanced" : "quality";
    const std::string* const has_scale = setting_of(now, "upscaler_mode");
    const std::optional<usize> has_rank = has_scale != nullptr ? upscaler_mode_rank(*has_scale) : std::nullopt;
    // A smaller render size than the recommended one is the player's choice and stays.
    if (!has_rank || *has_rank < *upscaler_mode_rank(scale))
      setting("upscaler_mode", scale, "the render size players with such cards settle on", false);
    if (pc.vram_mb && vram <= kSixGbCard) {
      if (const std::string* const fg = setting_of(now, "frame_generation"); fg != nullptr && !same_word(*fg, "off"))
        setting("frame_generation", "off", "frame generation takes card memory this card does not have", false);
      if (target != Mode::Lowest) {
        setting("rt_dynamic_shadows", "off", "fewer ray-traced shadows", false);
        setting("bvh_quality", "low", "smaller ray-tracing structures", false);
      }
    } else if (const std::string* const fg = setting_of(now, "frame_generation");
               fg != nullptr && !same_word(*fg, "off")) {
      advice.notes.push_back(
          "frame generation takes card memory: turn it off if the VRAM row of the panel (F9) is full");
    }
  }
  if (small_card && !now.series_s)
    add(Where::Fix, "", "start with series-s.cmd, not series-x.cmd",
        "the smaller console's budgets take less of the card's memory", "Series X");
  if (pc.ram_mb && *pc.ram_mb <= kSixteenGbMemory && now.preload_threads && same_word(*now.preload_threads, "high"))
    add(Where::OptionsIni, "preload_threads", "auto",
        std::format("{} GB of memory: fewer compile threads take less of it at the first start", whole_gb(*pc.ram_mb)),
        "high");

  // Outside the program.
  if (pc.game_on_hdd && *pc.game_on_hdd)
    add(Where::Fix, "", "move the game and this folder to an SSD",
        "the game's folder is on a hard disk: streaming and the shader cache read all the time");
  if (pc.pagefile_mb && pc.ram_mb && *pc.ram_mb < 32000) {
    if (*pc.pagefile_mb == 0) {
      add(Where::Fix, "", "turn the page file on (system managed, on an SSD)",
          "no page file: what does not fit the card and the memory ends the game");
    } else if ((small_card || *pc.ram_mb <= kSixteenGbMemory) && *pc.pagefile_mb < 16000) {
      add(Where::Fix, "", "let the page file grow to 16 GB or more (system managed, on an SSD)",
          std::format("a page file of {} GB: what the card cannot hold spills into memory and then into it",
                      whole_gb(*pc.pagefile_mb)));
    } else if (*pc.ram_mb + *pc.pagefile_mb < kCommitTarget) {
      // Neo issue #75: 24 GB of memory and a 5.5 GB page file left 626 MiB of commit at the world's load.
      add(Where::Fix, "", "let the page file grow to 16 GB or more (system managed, on an SSD)",
          std::format("{} GB of memory and a page file of {} GB: loading the world can take nearly all of it, "
                      "and the layer holds back its pipelines when less than 4 GB is left",
                      whole_gb(*pc.ram_mb), whole_gb(*pc.pagefile_mb)));
    }
  }
  if (pc.on_battery && *pc.on_battery)
    add(Where::Fix, "", "plug the laptop in", "on battery the card and the processor run slower");
  if (pc.vendor == Vendor::Nvidia && pc.shader_heap_mb && *pc.shader_heap_mb < 1024)
    add(Where::Fix, "", "raise the driver's shader cache: larp nv-profile --mb 1024 (a regular build's larp.exe)",
        std::format("the driver's shader cache is {} MB: pipelines are loaded slowly or made again",
                    *pc.shader_heap_mb));

  // Worth knowing.
  if (kind.ray_tracing && !*kind.ray_tracing)
    advice.notes.push_back("this card has no hardware ray tracing: the program is not made for it, and no setting "
                           "repairs a picture with missing lighting");
  if (pc.vram_mb && pc.budget_mb && *pc.budget_mb * 100 < vram * 80)
    advice.notes.push_back(std::format("Windows gives this program {} of the card's {} MiB: other programs hold the "
                                       "rest (browsers, overlays, recording)",
                                       *pc.budget_mb, vram));
  if (pc.cards > 1)
    advice.notes.push_back(std::format("{} graphics adapters: the game runs on \"{}\". If that is not the fast one, "
                                       "set larp.exe to High performance in Windows' graphics settings",
                                       pc.cards, pc.card));
  if (pc.hags && !*pc.hags && kind.hags.value_or(true))
    advice.notes.push_back("hardware-accelerated GPU scheduling is off in Windows' graphics settings: the layer's two "
                           "queues may not overlap without it");
  if (pc.display_h && advice.mode == Mode::Default) {
    if (const std::string* const size = setting_of(now, "resolution")) {
      const usize x = size->find('x');
      u32 h = 0;
      if (x != std::string::npos)
        for (const char c : std::string_view(*size).substr(x + 1))
          if (c >= '0' && c <= '9') h = h * 10 + static_cast<u32>(c - '0');
      if (h > *pc.display_h)
        advice.notes.push_back(std::format("resolution = {} is above the display's {}x{}: the card renders pixels the "
                                           "display does not show",
                                           *size, pc.display_w.value_or(0), *pc.display_h));
    }
  }
  if (pc.threads && *pc.threads <= 8 && !small_card && pc.vram_mb)
    advice.notes.push_back(std::format("{} processor threads: with this card the processor is the likelier limit; no "
                                       "graphics setting changes that",
                                       *pc.threads));
  return advice;
}

bool recommends_mode(const Advice& advice, const Current& now) noexcept {
  return advice.mode != Mode::Default && now.mode == Mode::Default && !now.mode_chosen && !now.advisor_off;
}

std::string mode_line(const Profile& pc, const Advice& advice) {
  const std::string card = pc.vram_mb ? std::format("This card has {} GB", whole_gb(*pc.vram_mb))
                                      : std::format("This PC ({})", advice.mode_why);
  return std::format("{}: graphics_mode = {} in options.ini may run smoother (README-NEO, \"Low-end mode\"). It is "
                     "your choice: nothing was changed.",
                     card, gfxmode::name(advice.mode));
}

std::vector<std::string> block(const Profile& pc, const Current& now, const Advice& advice) {
  std::vector<std::string> out;
  out.emplace_back("System check");
  const CardKind kind = card_kind(pc.vendor, pc.card);
  out.push_back(std::format(
      "  card         {} ({}), {}, Windows gives this program {} now, driver {}, hardware ray tracing {}, {}",
      pc.card.empty() ? "unknown" : pc.card, vendor_name(pc.vendor),
      pc.vram_mb ? std::format("{} GB ({} MiB)", whole_gb(*pc.vram_mb), *pc.vram_mb) : std::string("memory unknown"),
      or_unknown(pc.budget_mb, " MiB"), pc.driver.empty() ? "unknown" : pc.driver,
      yes_no(kind.ray_tracing, "yes", "no"), kind.dlss ? "DLSS and FSR" : "FSR (no DLSS)"));
  out.push_back(std::format("  processor    {}, {} cores, {} threads, {}{}{}", pc.cpu.empty() ? "unknown" : pc.cpu,
                            or_unknown(pc.cores), or_unknown(pc.threads), or_unknown(pc.mhz, " MHz"),
                            pc.hybrid && *pc.hybrid ? ", fast and slow cores" : "",
                            pc.dies && *pc.dies > 1 ? std::format(", {} dies", *pc.dies) : std::string()));
  out.push_back(std::format("  memory       {}, {} free; page file {}{}",
                            pc.ram_mb ? std::format("{} GB", whole_gb(*pc.ram_mb)) : std::string("unknown"),
                            or_unknown(pc.ram_free_mb, " MiB"),
                            !pc.pagefile_mb ? std::string("unknown")
                            : *pc.pagefile_mb == 0 ? std::string("none")
                                                   : std::format("{} MiB", *pc.pagefile_mb),
                            pc.pagefile_at.empty() ? std::string() : std::format(" ({})", pc.pagefile_at)));
  out.push_back(std::format("  game folder  {}", yes_no(pc.game_on_hdd, "on a hard disk", "on an SSD")));
  out.push_back(std::format("  display      {}x{} at {} Hz", or_unknown(pc.display_w), or_unknown(pc.display_h),
                            or_unknown(pc.display_hz)));
  out.push_back(std::format("  Windows      build {}, GPU scheduling {}, Game Mode {}{}", or_unknown(pc.windows_build),
                            yes_no(pc.hags, "on", "off"), yes_no(pc.game_mode, "on", "off"),
                            pc.on_battery && *pc.on_battery ? ", on battery" : ""));
  std::string running = std::format("graphics_mode {}{}, Series {}", gfxmode::name(now.mode),
                                    now.mode_chosen ? "" : " (not chosen)", now.series_s ? "S" : "X");
  for (const std::string_view key : {"resolution", "upscaler", "upscaler_mode", "frame_generation", "frame_rate"}) {
    const std::string* const has = setting_of(now, key);
    running +=
        std::format(", {} {}", key, has != nullptr ? std::string_view(*has) : std::string_view("the title's own"));
  }
  out.push_back(std::format("  this run     {}", running));
  if (advice.items.empty()) {
    out.emplace_back("  recommended for this PC: nothing to change");
  } else {
    out.emplace_back("  recommended for this PC (your choice: nothing is applied by itself; the lines are in "
                     "recommended-settings.txt):");
    for (const Item& item : advice.items)
      out.push_back(std::format("    {} {}", where_name(item.where), item_text(item)));
  }
  for (const std::string& note : advice.notes) out.push_back(std::format("  note         {}", note));
  return out;
}

std::vector<std::string> advisor_lines(const Profile& pc, const Current& now, const Advice& advice) {
  std::vector<std::string> out;
  if (now.advisor_off) return out;
  if (recommends_mode(advice, now)) out.push_back(std::format("[advisor] {}", mode_line(pc, advice)));
  usize settings = 0;
  for (const Item& item : advice.items) {
    if (item.where == Where::Fix) out.push_back(std::format("[advisor] {}: {}.", item.value, item.why));
    else ++settings;
  }
  if (settings != 0)
    out.push_back(std::format("[advisor] System check: {} recommended setting{} for this PC, ready to copy in "
                              "recommended-settings.txt beside options.ini. Silence: LARP_NO_ADVISOR=1.",
                              settings, settings == 1 ? "" : "s"));
  return out;
}

std::string file_text(const Profile& pc, const Current& now, const Advice& advice) {
  std::string text = "LarpCity Neo - recommended settings for this PC\r\n"
                     "Written anew at each start by the system check. Nothing here is applied by itself:\r\n"
                     "copy the lines you want. A value you set yourself is never changed.\r\n\r\n";
  for (const std::string& line : block(pc, now, advice)) {
    // The block's own list of the recommendations is spelled out below.
    if (line.starts_with("  recommended") || line.starts_with("    ")) continue;
    text += line + "\r\n";
  }
  const auto section = [&](Where where, std::string_view title) {
    bool any = false;
    for (const Item& item : advice.items) {
      if (item.where != where) continue;
      if (!any) text += std::format("\r\n{}\r\n", title);
      any = true;
      if (where == Where::Fix) {
        text += std::format("- {}: {}.\r\n", item.value, item.why);
        continue;
      }
      text += std::format("; {}{}{}\r\n{} = {}\r\n", item.why,
                          item.has.empty() ? std::string() : std::format(" (you have {})", item.has),
                          item.by_mode ? ". The graphics mode gives this by itself; the line is only needed to "
                                         "have it without the mode"
                                       : "",
                          item.key, item.value);
    }
  };
  if (advice.items.empty()) {
    text += "\r\nNothing to change: the settings of this run suit this PC.\r\n";
  } else {
    section(Where::OptionsIni, "Lines for options.ini (in this folder; replace the line of the same key):");
    section(Where::SettingsIni,
            "Lines for settings.ini (data\\7952987A\\settings.ini; or set them in the menu, F10). A key is in the\r\n"
            "file once: replace its line.");
    section(Where::Fix, "To do outside the program:");
  }
  if (!advice.notes.empty()) {
    text += "\r\nNotes:\r\n";
    for (const std::string& note : advice.notes) text += std::format("- {}.\r\n", note);
  }
  return text;
}

}  // namespace larp::app::syscheck

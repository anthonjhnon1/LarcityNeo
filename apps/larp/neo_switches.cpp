#include "neo_switches.h"

#include <windows.h>

#include <psapi.h>

#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>

#include "larp/core/log.h"

namespace larp::app::neo {

namespace {

constexpr Switch kSwitches[] = {
    {"LARP_NEO_PIPELINES_AHEAD", "0", "common/0001-pipelines-ahead.patch",
     "graphics pipelines likely to be drawn are made after the menu's hold, below normal priority, and kept"},
    {"LARP_NEO_PIPELINES_AHEAD_MB", "64 MB for each GiB of memory past 16, at most 4096",
     "common/0001-pipelines-ahead.patch", "the memory the pipelines made ahead may take"},
    {"LARP_NEO_PIPELINES_AHEAD_THREADS", "2", "common/0001-pipelines-ahead.patch", "the threads that make them, 1 to 4"},
    {"LARP_NEO_PIPELINE_MISS_WORKER", "0", "common/0001-pipelines-ahead.patch",
     "a graphics pipeline not made at its first draw in play is made by an idle worker, not the title's thread"},
    {"LARP_NEO_CARD_RESERVE", "0", "common/0002-card-memory-reserve-trim.patch",
     "the layer reserves its share of the card's memory with the system (1: its target; a number: MB)"},
    {"LARP_NEO_CARD_TRIM", "0", "common/0002-card-memory-reserve-trim.patch",
     "no streamed texture is kept for later while the card's use is over the target"},
    {"LARP_NEO_BUDGET_ADVISOR", "1", "common/0003-card-budget-advisor.patch",
     "a line in the log when the system lowers the card's memory budget during the run"},
    {"LARP_NEO_BLOB_WRITER", "1", "common/0005-blob-writer-keeps-up.patch",
     "the pipeline blobs' writer runs at normal priority while its queue is long, and the end waits for its queue"},
    {"LARP_NEO_BLOB_FLUSH_S", "90", "common/0005-blob-writer-keeps-up.patch",
     "the most seconds the end waits for the pipeline blobs still queued, 2 to 600"},
    {"LARP_NEO_PATCH_WAITS", "0", "loader (upstream larp #4581)",
     "on a processor without monitorx/mwaitx (Intel), each wait the title spins on is rewritten in place once, not "
     "emulated at every turn"},
    {"LARP_NEO_KEEP_WORLD_LOAD", "0", "start",
     "sets LARP_KEEP_WORLD_LOAD=1: the pipelines the title creates while its world loads are kept (256 at most)"},
    {"LARP_NEO_KEEP_ALL_RAM_GB", "0", "start",
     "on a PC with this many GB of memory or more (1: 64) sets LARP_KEEP_GRAPHICS_PIPELINES=1"},
    {"LARP_NEO_CARD_BUDGET_MB", "none", "start",
     "the budget of --card-budget in MB when neither the command line nor the settings name one (a test)"},
};

std::string_view trimmed(std::string_view v) {
  const auto space = [](char c) { return c == ' ' || (c >= 9 && c <= 13); };
  while (!v.empty() && space(v.front())) v.remove_prefix(1);
  while (!v.empty() && space(v.back())) v.remove_suffix(1);
  return v;
}

bool switch_name(std::string_view name) {
  if (!name.starts_with("LARP_") || name.size() == 5) return false;
  for (const char c : name)
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
  return true;
}

bool asked_on(std::string_view v) {
  v = trimmed(v);
  return v == "1" || v == "on" || v == "ON" || v == "On";
}

// A plain number, none for anything else.
std::optional<u64> number(std::string_view v) {
  v = trimmed(v);
  if (v.empty() || v.size() > 6) return std::nullopt;
  u64 n = 0;
  for (const char c : v) {
    if (c < '0' || c > '9') return std::nullopt;
    n = n * 10 + static_cast<u64>(c - '0');
  }
  return n;
}

std::wstring wide(std::string_view v) { return std::wstring(v.begin(), v.end()); }

std::optional<std::string> process_env(std::string_view var) {
  const wchar_t* const value = _wgetenv(wide(var).c_str());
  if (value == nullptr) return std::nullopt;
  std::string out;
  for (const wchar_t* p = value; *p != 0; ++p) out.push_back(*p < 0x80 ? static_cast<char>(*p) : '?');
  return out;
}

// What `read_switch_file` did, for `start_switches`' lines.
struct FileResult {
  bool found = false;
  std::vector<std::pair<std::string, std::string>> set;
  std::vector<std::string> kept;  // fixed by the environment
  std::vector<std::string> bad;
};
FileResult& file_result() {
  static FileResult result;
  return result;
}

Machine this_machine() {
  Machine pc;
  MEMORYSTATUSEX mem{};
  mem.dwLength = sizeof mem;
  if (GlobalMemoryStatusEx(&mem) != 0) pc.ram_gib = mem.ullTotalPhys >> 30;
  PERFORMANCE_INFORMATION info{};
  info.cb = sizeof info;
  if (K32GetPerformanceInfo(&info, sizeof info) != 0 && info.CommitLimit > info.CommitTotal)
    pc.commit_headroom_gib = (static_cast<u64>(info.CommitLimit - info.CommitTotal) * info.PageSize) >> 30;
  return pc;
}

}  // namespace

std::span<const Switch> switches() noexcept { return kSwitches; }

std::vector<std::pair<std::string, std::string>> switch_lines(std::string_view text, std::vector<std::string>* bad) {
  std::vector<std::pair<std::string, std::string>> out;
  if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
  while (!text.empty()) {
    const usize end = text.find('\n');
    std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (const usize hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
    line = trimmed(line);
    if (line.empty()) continue;
    const usize eq = line.find('=');
    const std::string_view name = trimmed(line.substr(0, eq));
    if (eq == std::string_view::npos || !switch_name(name)) {
      if (bad != nullptr) bad->emplace_back(line);
      continue;
    }
    out.emplace_back(std::string(name), std::string(trimmed(line.substr(eq + 1))));
  }
  return out;
}

void read_switch_file() {
  wchar_t exe[1024];
  const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
  if (n == 0 || n >= std::size(exe)) return;
  std::wstring path(exe, n);
  const usize slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return;
  path.resize(slash + 1);
  path.append(kSwitchFile);
  std::ifstream in(path.c_str(), std::ios::binary);
  if (!in) return;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  FileResult& result = file_result();
  result.found = true;
  for (auto& [name, value] : switch_lines(text, &result.bad)) {
    const std::wstring var = wide(name);
    if (_wgetenv(var.c_str()) != nullptr) {
      result.kept.push_back(name);
      continue;
    }
    // First thing in `main`: no thread of ours reads the environment yet.
    _wputenv_s(var.c_str(), wide(value).c_str());
    result.set.emplace_back(std::move(name), std::move(value));
  }
}

std::vector<std::pair<std::string_view, std::string_view>> derived(const Env& env, const Machine& pc,
                                                                   std::vector<std::string>* notes) {
  std::vector<std::pair<std::string_view, std::string_view>> out;
  const auto note = [&](std::string text) {
    if (notes != nullptr) notes->push_back(std::move(text));
  };
  if (const auto world = env("LARP_NEO_KEEP_WORLD_LOAD"); world && asked_on(*world)) {
    if (env("LARP_KEEP_WORLD_LOAD")) {
      note("LARP_NEO_KEEP_WORLD_LOAD: LARP_KEEP_WORLD_LOAD is set already and stands");
    } else {
      out.emplace_back("LARP_KEEP_WORLD_LOAD", "1");
      note("LARP_NEO_KEEP_WORLD_LOAD: LARP_KEEP_WORLD_LOAD=1, the pipelines of the world's load are kept");
    }
  }
  if (const auto all = env("LARP_NEO_KEEP_ALL_RAM_GB")) {
    const std::optional<u64> asked = number(*all);
    // `1` is 64; anything under 32 is refused (the resident set took 65 GiB of commit in the release's run).
    const u64 from = asked == 1 ? 64 : asked.value_or(0);
    if (!asked || (from != 0 && from < 32)) {
      note(std::format("LARP_NEO_KEEP_ALL_RAM_GB: `{}` is not 0, 1 or a number of GB from 32, ignored", *all));
    } else if (from == 0) {
      // Off.
    } else if (env("LARP_KEEP_GRAPHICS_PIPELINES")) {
      note("LARP_NEO_KEEP_ALL_RAM_GB: LARP_KEEP_GRAPHICS_PIPELINES is set already and stands");
    } else if (pc.ram_gib + 1 < from) {
      note(std::format("LARP_NEO_KEEP_ALL_RAM_GB: this PC has {} GiB of memory, under {}: pipelines are not all kept",
                       pc.ram_gib, from));
    } else if (pc.commit_headroom_gib < 64) {
      note(std::format("LARP_NEO_KEEP_ALL_RAM_GB: Windows commit headroom is {} GiB, under 64 (the page file): "
                       "pipelines are not all kept",
                       pc.commit_headroom_gib));
    } else {
      out.emplace_back("LARP_KEEP_GRAPHICS_PIPELINES", "1");
      note(std::format("LARP_NEO_KEEP_ALL_RAM_GB: {} GiB of memory and {} GiB of commit headroom, "
                       "LARP_KEEP_GRAPHICS_PIPELINES=1: every graphics pipeline stays resident",
                       pc.ram_gib, pc.commit_headroom_gib));
    }
  }
  return out;
}

std::optional<u64> card_budget_of(std::optional<std::string_view> value, u64 most) noexcept {
  if (!value) return std::nullopt;
  const std::optional<u64> mb = number(*value);
  if (!mb || *mb == 0 || *mb > most) return std::nullopt;
  return mb;
}

std::optional<u64> card_budget_switch(u64 most) {
  const std::optional<std::string> value = process_env("LARP_NEO_CARD_BUDGET_MB");
  return card_budget_of(value ? std::optional<std::string_view>(*value) : std::nullopt, most);
}

void start_switches() {
  const FileResult& file = file_result();
  if (file.found) {
    log_text(Level::Info, "larp::neo",
             std::format("neo-switches.txt beside the program: {} variables set, {} fixed by the environment, {} "
                         "lines not taken",
                         file.set.size(), file.kept.size(), file.bad.size()));
    for (const auto& [name, value] : file.set)
      log_text(Level::Info, "larp::neo", std::format("neo-switches.txt: {}={}", name, value));
    for (const std::string& name : file.kept)
      log_text(Level::Info, "larp::neo", std::format("neo-switches.txt: {} is fixed by the environment", name));
    for (const std::string& line : file.bad)
      log_text(Level::Warn, "larp::neo",
               std::format("neo-switches.txt: not a `LARP_NAME=value` line, ignored: {}", line));
  }
  for (const Switch& s : kSwitches) {
    const std::optional<std::string> value = process_env(s.var);
    log_text(Level::Info, "larp::neo",
             value ? std::format("switch {}={} (set; read by {}): {}", s.var, *value, s.reader, s.what)
                   : std::format("switch {} unset, so {} (read by {}): {}", s.var, s.unset, s.reader, s.what));
  }
  std::vector<std::string> notes;
  const Machine pc = this_machine();
  for (const auto& [var, value] : derived(process_env, pc, &notes))
    _wputenv_s(wide(var).c_str(), wide(value).c_str());
  for (const std::string& note : notes) log_text(Level::Info, "larp::neo", note);
}

}  // namespace larp::app::neo

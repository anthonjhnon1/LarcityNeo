#include "larp/gpu/made.h"

#include <algorithm>
#include <format>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace larp::gpu::made {
namespace {

// (what, file, line, column): what the Rust's (&str, &Location) compares.
struct Site {
  std::string_view what;
  std::string_view file;
  u32 line = 0;
  u32 column = 0;
  bool operator==(const Site&) const = default;
};

struct SiteHash {
  usize operator()(const Site& s) const noexcept {
    usize h = std::hash<std::string_view>{}(s.what);
    h = h * 31 + std::hash<std::string_view>{}(s.file);
    h = h * 31 + s.line;
    return h * 31 + s.column;
  }
};

// Objects and bytes per site, since the last line.
std::mutex g_lock;
std::unordered_map<Site, std::pair<u64, u64>, SiteHash> g_made;

// The file's name without its folders, and the line: "heaps.rs:197".
std::string short_place(const Site& s) {
  const usize cut = s.file.find_last_of("/\\");
  const std::string_view file = cut == std::string_view::npos ? s.file : s.file.substr(cut + 1);
  return std::format("{}:{}", file.empty() ? std::string_view("?") : file, s.line);
}

}  // namespace

void at(const char* what, u64 bytes, const std::source_location& caller) {
  const Site site{what != nullptr ? std::string_view(what) : std::string_view("?"), caller.file_name(), caller.line(),
                  caller.column()};
  std::lock_guard lock(g_lock);
  auto& entry = g_made[site];
  entry.first += 1;
  entry.second += bytes;
}

namespace detail {

std::string take_line(f64 frames, const std::array<u64, 5>& heaps) {
  std::unordered_map<Site, std::pair<u64, u64>, SiteHash> made;
  {
    std::lock_guard lock(g_lock);
    made.swap(g_made);
  }
  std::vector<std::pair<Site, std::pair<u64, u64>>> sites(made.begin(), made.end());
  std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) {
    if (a.second.first != b.second.first) return a.second.first > b.second.first;
    return std::tie(a.first.what, a.first.file, a.first.line, a.first.column) <
           std::tie(b.first.what, b.first.file, b.first.line, b.first.column);
  });
  u64 all = 0, bytes = 0;
  for (const auto& [site, n] : sites) {
    all += n.first;
    bytes += n.second;
  }
  std::string said;
  for (usize i = 0; i < sites.size() && i < 16; ++i) {
    const auto& [site, n] = sites[i];
    if (i != 0) said += ", ";
    said += std::format("{} at {} {:.2f} ({:.0f} KiB each)", site.what, short_place(site),
                        static_cast<f64>(n.first) / frames,
                        static_cast<f64>(n.second) / static_cast<f64>(std::max<u64>(n.first, 1)) / 1024.0);
  }
  const auto [placed, given, lost, held, released] = heaps;
  return std::format(
      "host objects made a frame: {:.1f} ({:.2f} MB) at {} places: {}; buffers placed in heaps of ours since the "
      "start: {} ({} given back, {} whose piece is lost), in {} heaps ({} released since the start)",
      static_cast<f64>(all) / frames, static_cast<f64>(bytes) / frames / 1e6, sites.size(), said, placed, given, lost,
      held, released);
}

void reset() {
  std::lock_guard lock(g_lock);
  g_made.clear();
}

}  // namespace detail

}  // namespace larp::gpu::made

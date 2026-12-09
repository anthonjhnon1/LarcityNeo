#include "census.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/arena.h"
#include "larp/core/config.h"
#include "larp/hle/resolver.h"
#include "larp/pe/image.h"

namespace larp::app::census {

namespace {

std::string utf8(const Path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

Path from_utf8(std::string_view s) {
  return Path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string ascii_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  }
  return out;
}

std::string format_symbol(const pe::ImportSymbol& sym) {
  if (sym.by_ordinal) return std::format("#{}", sym.ordinal);
  return std::string(sym.name);
}

struct SymbolKey {
  bool by_ordinal = false;
  u16 ordinal = 0;
  std::string name;

  auto operator<=>(const SymbolKey&) const = default;
};

SymbolKey make_symbol_key(const pe::ImportSymbol& sym) {
  if (sym.by_ordinal) return SymbolKey{true, sym.ordinal, {}};
  return SymbolKey{false, 0, std::string(sym.name)};
}

struct DllStats {
  std::set<SymbolKey> functions;
  usize hle = 0;
  usize host = 0;
  usize missing = 0;
  std::set<std::string> images;
};

std::expected<std::vector<u8>, std::string> read_file_bytes(const Path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return std::unexpected("unable to open file");
  const std::streamoff size = in.tellg();
  if (size < 0) return std::unexpected("unable to read file size");
  std::vector<u8> bytes(static_cast<usize>(size));
  in.seekg(0, std::ios::beg);
  if (!bytes.empty() && !in.read(reinterpret_cast<char*>(bytes.data()), size)) {
    return std::unexpected("unable to read file");
  }
  return bytes;
}

void write_line(std::FILE* out, std::string_view line) {
  if (!line.empty()) std::fwrite(line.data(), 1, line.size(), out);
  std::fputc('\n', out);
}

}  // namespace

bool looks_like_pe(const Path& path) noexcept {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  char magic[2] = {};
  return static_cast<bool>(in.read(magic, 2)) && magic[0] == 'M' && magic[1] == 'Z';
}

std::expected<std::vector<Path>, std::string> resolve_roots(const std::vector<std::string>& paths) {
  std::vector<Path> roots;
  if (paths.empty()) {
    const Result<Config> cfg = Config::load();
    if (!cfg) return std::unexpected(std::format("reading configuration: {}", errc_text(cfg.error().code)));
    if (!cfg->game_dir) return std::unexpected("no paths given and LARP_GAME_DIR is not set");
    roots.push_back(*cfg->game_dir);
  } else {
    roots.reserve(paths.size());
    for (const std::string& p : paths) roots.push_back(from_utf8(p));
  }
  for (const Path& root : roots) {
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
      return std::unexpected(std::format("opening scan root {}", utf8(root)));
    }
  }
  return roots;
}

int run(const CensusArgs& args, std::FILE* out, std::FILE* err) {
  const auto roots = resolve_roots(args.paths);
  if (!roots) {
    const std::string msg = std::format("Error: {}", roots.error());
    write_line(err, msg);
    return 1;
  }

  const hle::HleResolver resolver{args.strict ? hle::HostPolicy::none() : hle::HostPolicy()};

  usize images = 0;
  std::vector<std::pair<std::string, std::string>> failed;
  std::map<std::string, DllStats> dlls;
  std::map<std::pair<std::string, std::string>, std::set<std::string>> missing;

  const auto scan_file = [&](const Path& path) {
    if (!looks_like_pe(path)) return;
    const std::string path_str = utf8(path);
    const auto bytes = read_file_bytes(path);
    if (!bytes) {
      failed.emplace_back(path_str, bytes.error());
      return;
    }
    Arena arena;
    const Result<pe::ImageInfo> info = pe::ImageInfo::parse(*bytes, arena);
    if (!info) {
      failed.emplace_back(path_str, std::string(errc_text(info.error().code)));
      return;
    }
    ++images;
    for (const pe::ImportModule& mod : info->imports) {
      const std::string key = ascii_lower(mod.dll);
      DllStats& stats = dlls[key];
      stats.images.insert(path_str);
      for (const pe::ImportEntry& e : mod.entries) {
        const auto cls = resolver.classify(mod.dll, e.symbol);
        if (!cls) {
          missing[{key, format_symbol(e.symbol)}].insert(path_str);
        }
        // Count each dll!function once across all images.
        if (stats.functions.insert(make_symbol_key(e.symbol)).second) {
          if (!cls) {
            ++stats.missing;
          } else if (*cls == resolve::Provenance::Hle) {
            ++stats.hle;
          } else if (*cls == resolve::Provenance::Host) {
            ++stats.host;
          }
        }
      }
    }
  };

  for (const Path& root : *roots) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(root, ec) && !ec) {
      scan_file(root);
      continue;
    }
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
      std::error_code f_ec;
      if (it->is_regular_file(f_ec) && !f_ec) scan_file(it->path());
      it.increment(ec);
    }
  }

  write_line(out, std::format("{} images scanned, {} unreadable", images, failed.size()));
  for (const auto& [p, e] : failed) {
    write_line(out, std::format("  skipped {}: {}", p, e));
  }
  write_line(out, std::format("\n{:<56} {:>6} {:>6} {:>6} {:>8} {:>7}", "dll", "funcs", "hle", "host", "missing",
                              "images"));
  usize f = 0, h = 0, o = 0, m = 0;
  for (const auto& [dll, s] : dlls) {
    write_line(out, std::format("{:<56} {:>6} {:>6} {:>6} {:>8} {:>7}", dll, s.functions.size(), s.hle, s.host,
                                s.missing, s.images.size()));
    f += s.functions.size();
    h += s.hle;
    o += s.host;
    m += s.missing;
  }
  write_line(out, std::format("{:<56} {:>6} {:>6} {:>6} {:>8}", "TOTAL", f, h, o, m));

  if (args.missing) {
    std::vector<std::pair<std::pair<std::string, std::string>, usize>> rows;
    rows.reserve(missing.size());
    for (const auto& [k, users] : missing) rows.emplace_back(k, users.size());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
      if (a.second != b.second) return a.second > b.second;
      return a.first < b.first;
    });
    write_line(out, "\nmissing (by number of images using it)");
    for (const auto& [sym, count] : rows) {
      write_line(out, std::format("  {:>4}  {}!{}", count, sym.first, sym.second));
    }
  }
  return 0;
}

}  // namespace larp::app::census

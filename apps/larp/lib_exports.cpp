#include "lib_exports.h"

#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/config.h"
#include "larp/pe/implib.h"

namespace larp::app::lib_exports {

namespace {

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

std::string format_symbol(const pe::LibSymbol& sym) {
  if (sym.by_ordinal) return std::format("#{}", sym.ordinal);
  return sym.name;
}

void write_line(std::FILE* f, std::string_view line) {
  if (!line.empty()) std::fwrite(line.data(), 1, line.size(), f);
  std::fputc('\n', f);
}

}  // namespace

int run(const LibExportsArgs& args, std::FILE* out, std::FILE* err) {
  const Path path = from_utf8(args.lib);
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    write_line(err, std::format("Error: reading {}", args.lib));
    return 1;
  }
  const std::streamoff size = in.tellg();
  if (size < 0) {
    write_line(err, std::format("Error: reading {}", args.lib));
    return 1;
  }
  std::vector<u8> bytes(static_cast<usize>(size));
  in.seekg(0, std::ios::beg);
  if (!bytes.empty() && !in.read(reinterpret_cast<char*>(bytes.data()), size)) {
    write_line(err, std::format("Error: reading {}", args.lib));
    return 1;
  }

  const Result<pe::ImportLibrary> parsed = pe::ImportLibrary::parse(bytes);
  if (!parsed) {
    write_line(err, std::format("Error: parsing {}: {}", args.lib, errc_text(parsed.error().code)));
    return 1;
  }

  std::map<std::string, std::vector<std::string>> by_dll;
  for (const pe::LibImport& imp : parsed->imports) {
    by_dll[ascii_lower(imp.dll)].push_back(format_symbol(imp.symbol));
  }

  write_line(out, std::format("{} exports from {} DLLs ({} other members)", parsed->imports.size(), by_dll.size(),
                              parsed->other_members));
  for (const auto& [dll, names] : by_dll) {
    write_line(out, std::format("{:<60} {:>5}", dll, names.size()));
    if (args.list) {
      for (const std::string& n : names) {
        write_line(out, std::format("    {}", n));
      }
    }
  }
  return 0;
}

}  // namespace larp::app::lib_exports

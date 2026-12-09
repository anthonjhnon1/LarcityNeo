#include "shader_info.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/config.h"
#include "larp/shader/dxbc.h"
#include "larp/shader/gfx10.h"
#include "larp/shader/gfx10_sp3.h"
#include "larp/shader/native.h"

namespace larp::app::shader_info {

namespace {

std::string utf8(const Path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

Path from_utf8(std::string_view s) {
  return Path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

void write_line(std::FILE* f, std::string_view line) {
  if (!line.empty()) std::fwrite(line.data(), 1, line.size(), f);
  std::fputc('\n', f);
}

u64 fnv1a_64(std::span<const u8> bytes) noexcept {
  u64 h = 0xcbf29ce484222325ULL;
  for (const u8 b : bytes) {
    h ^= b;
    h *= 0x00000100000001b3ULL;
  }
  return h;
}

std::string shader_kind_name(shader::ShaderKind kind) {
  switch (kind) {
    case shader::ShaderKind::Pixel: return "Pixel";
    case shader::ShaderKind::Vertex: return "Vertex";
    case shader::ShaderKind::Geometry: return "Geometry";
    case shader::ShaderKind::Hull: return "Hull";
    case shader::ShaderKind::Domain: return "Domain";
    case shader::ShaderKind::Compute: return "Compute";
    case shader::ShaderKind::Library: return "Library";
    case shader::ShaderKind::RayGeneration: return "RayGeneration";
    case shader::ShaderKind::Intersection: return "Intersection";
    case shader::ShaderKind::AnyHit: return "AnyHit";
    case shader::ShaderKind::ClosestHit: return "ClosestHit";
    case shader::ShaderKind::Miss: return "Miss";
    case shader::ShaderKind::Callable: return "Callable";
    case shader::ShaderKind::Mesh: return "Mesh";
    case shader::ShaderKind::Amplification: return "Amplification";
    case shader::ShaderKind::Node: return "Node";
  }
  return std::format("Unknown({})", static_cast<u16>(kind));
}

std::string_view hw_stage_name(shader::HwStage stage) noexcept {
  switch (stage) {
    case shader::HwStage::Ls: return "Ls";
    case shader::HwStage::Hs: return "Hs";
    case shader::HwStage::Es: return "Es";
    case shader::HwStage::Gs: return "Gs";
    case shader::HwStage::Vs: return "Vs";
    case shader::HwStage::Ps: return "Ps";
    case shader::HwStage::Ms: return "Ms";
    case shader::HwStage::Cs: return "Cs";
  }
  return "?";
}

std::string format_instruction(const shader::gfx10::Instruction& inst, bool wave64) {
  std::string words;
  for (usize i = 0; i < inst.words.size(); ++i) {
    if (i > 0) words.push_back(' ');
    words += std::format("{:08X}", inst.words[i]);
  }
  const std::string text = inst.name().has_value()
                               ? shader::gfx10::text(inst, wave64)
                               : std::format("<{} {:#x}>", shader::gfx10::encoding_name(inst.encoding), inst.opcode);
  return std::format("    {:06x}: {:<44} {}", inst.offset, words, text);
}

struct Totals {
  usize containers = 0;
  usize with_dxil_part = 0;
  usize with_bitcode = 0;
  usize standard_layout = 0;
  usize xdat = 0;
  usize xbop = 0;
  std::map<std::string, usize> kinds;
  usize with_native = 0;
  std::map<shader::HwStage, usize> native_stages;
  std::map<std::string, usize> native_errors;
  usize decoded = 0;
  usize instructions = 0;
  std::map<std::string, usize> unnamed;
  std::map<std::string, usize> decode_errors;
  usize files_with_shaders = 0;
};

}  // namespace

std::optional<std::vector<u8>> Source::bytes() const {
  if (!packed) return std::vector<u8>(raw_data.begin(), raw_data.end());
  return record.unpack();
}

std::string Source::label() const {
  if (!packed) return std::format("@{:#x}", offset);
  return std::format("@{:#x} {}", record.offset, record.name.value_or("?"));
}

std::vector<Source> find_sources(std::span<const u8> data) {
  std::vector<Source> out;
  if (sgd5::is_sgd5(data)) {
    for (const sgd5::Record& r : sgd5::records(data)) {
      Source s;
      s.packed = true;
      s.offset = r.offset;
      s.record = r;
      out.push_back(s);
    }
  }
  constexpr u8 kMagic[4] = {'D', 'X', 'B', 'C'};
  for (usize pos = 0; pos + 4 <= data.size(); ++pos) {
    if (std::memcmp(data.data() + pos, kMagic, 4) != 0) continue;
    const auto parsed = shader::Container::parse(data.subspan(pos));
    if (!parsed) continue;
    Source s;
    s.packed = false;
    s.offset = pos;
    s.raw_data = data.subspan(pos, parsed->size);
    out.push_back(s);
  }
  return out;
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

int run(const ShaderInfoArgs& args, std::FILE* out, std::FILE* err) {
  const auto roots = resolve_roots(args.paths);
  if (!roots) {
    write_line(err, std::format("Error: {}", roots.error()));
    return 1;
  }

  const bool verbose = args.verbose || args.disasm;
  const bool disasm = args.disasm;
  Totals t;

  const auto scan_file = [&](const Path& path) {
    std::error_code ec;
    const u64 file_size = std::filesystem::file_size(path, ec);
    if (ec) return;
    if (file_size > kMaxFile) {
      write_line(err, std::format("skipping large file {}", utf8(path)));
      return;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return;
    std::vector<u8> data(static_cast<usize>(file_size));
    if (!data.empty() && !in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(file_size))) {
      return;
    }

    usize found_here = 0;
    for (const Source& source : find_sources(data)) {
      const auto bytes = source.bytes();
      if (!bytes) {
        write_line(err, std::format("corrupt record {}{}", utf8(path), source.label()));
        continue;
      }
      const auto container = shader::Container::parse(*bytes);
      if (!container) continue;
      ++found_here;
      ++t.containers;
      const shader::Part* const dxil = container->part(shader::fourcc::kDxil);
      if (dxil != nullptr) ++t.with_dxil_part;

      std::vector<std::string> listing;
      std::string native_text;
      if (dxil != nullptr) {
        const auto native = shader::native_programs(dxil->data);
        if (native && !native->empty()) {
          ++t.with_native;
          std::string list;
          for (const shader::NativeProgram& n : *native) {
            ++t.native_stages[n.stage];
            if (!list.empty()) list.push_back(' ');
            list += std::format("{} {} B", hw_stage_name(n.stage), n.code.size());
            const auto insts = shader::gfx10::decode(n.code);
            if (insts) {
              ++t.decoded;
              t.instructions += insts->size();
              for (const shader::gfx10::Instruction& i : *insts) {
                if (!i.name().has_value()) {
                  ++t.unnamed[std::format("{} {:#x}", shader::gfx10::encoding_name(i.encoding), i.opcode)];
                }
              }
              if (disasm) {
                listing.push_back(std::format("    code {} B, FNV-1a {:#018x}", n.code.size(), fnv1a_64(n.code)));
                for (const shader::gfx10::Instruction& i : *insts) {
                  listing.push_back(format_instruction(i, n.wave64));
                }
              }
            } else {
              ++t.decode_errors[std::string(insts.error().reason)];
              list += std::format(" (GFX10 code at {:#x}: {})", insts.error().offset, insts.error().reason);
            }
          }
          native_text = std::format(", native {}", list);
        } else if (!native) {
          const std::string msg = native.error().message();
          ++t.native_errors[msg];
          native_text = std::format(", native: {}", msg);
        }
      }

      std::string line = "no parsable DXIL program";
      if (dxil != nullptr) {
        if (const auto prog = shader::DxilProgram::parse(dxil->data)) {
          ++t.with_bitcode;
          const shader::XboxExtras x = prog->xbox_extras();
          if (prog->is_standard_layout()) ++t.standard_layout;
          if (x.xdat) ++t.xdat;
          if (x.xbop) ++t.xbop;
          const std::string kind = shader_kind_name(prog->kind);
          ++t.kinds[kind];
          line = std::format("{} sm{}.{} bitcode {} B, xdat {}, xbop {}", kind, prog->sm_major, prog->sm_minor,
                             prog->bitcode.size(), x.xdat, x.xbop);
        }
      }
      line += native_text;
      if (verbose) {
        write_line(out, std::format("{}{}: {}", utf8(path), source.label(), line));
        for (const std::string& l : listing) write_line(out, l);
      }
    }
    if (found_here > 0) ++t.files_with_shaders;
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

  write_line(out, std::format("containers found       {} (in {} files)", t.containers, t.files_with_shaders));
  write_line(out, std::format("  with DXIL part       {}", t.with_dxil_part));
  write_line(out, std::format("  with LLVM bitcode    {}", t.with_bitcode));
  write_line(out, std::format("  PC-standard layout   {}", t.standard_layout));
  write_line(out, std::format("  XDAT prefix          {}", t.xdat));
  write_line(out, std::format("  xbop trailer         {}", t.xbop));
  for (const auto& [k, n] : t.kinds) {
    write_line(out, std::format("  {:<20} {}", k, n));
  }
  write_line(out, std::format("  with native code     {}", t.with_native));
  for (const auto& [stage, n] : t.native_stages) {
    write_line(out, std::format("    {:<18} {}", hw_stage_name(stage), n));
  }
  for (const auto& [e, n] : t.native_errors) {
    write_line(out, std::format("  native unreadable    {}: {}", n, e));
  }
  if (t.with_native > 0) {
    write_line(out, std::format("  decoded programs     {} ({} instructions)", t.decoded, t.instructions));
    for (const auto& [e, n] : t.decode_errors) {
      write_line(out, std::format("  decode failed        {}: {}", n, e));
    }
    std::vector<std::pair<std::string, usize>> unnamed(t.unnamed.begin(), t.unnamed.end());
    std::sort(unnamed.begin(), unnamed.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (usize i = 0; i < std::min<usize>(unnamed.size(), 10); ++i) {
      write_line(out, std::format("  opcode not in table  {} x{}", unnamed[i].first, unnamed[i].second));
    }
  }
  if (t.containers == 0) {
    write_line(out, "(none found: shaders may sit in compressed or encrypted archives)");
  }
  return 0;
}

}  // namespace larp::app::shader_info

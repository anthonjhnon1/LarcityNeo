#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../../../apps/larp/cli.h"
#include "../../../apps/larp/shader_info.h"
#include "check.h"

using namespace larp;

namespace {

void push_u16(std::vector<u8>& v, u16 x) {
  v.push_back(static_cast<u8>(x & 0xFF));
  v.push_back(static_cast<u8>((x >> 8) & 0xFF));
}

void push_u32(std::vector<u8>& v, u32 x) {
  v.push_back(static_cast<u8>(x & 0xFF));
  v.push_back(static_cast<u8>((x >> 8) & 0xFF));
  v.push_back(static_cast<u8>((x >> 16) & 0xFF));
  v.push_back(static_cast<u8>((x >> 24) & 0xFF));
}

// Builds a minimal valid PC-layout DXBC container with one DXIL part (Pixel sm6.0).
std::vector<u8> make_dxbc_container() {
  // DXIL part payload: program header (24 bytes) + 8 bytes of dummy LLVM bitcode.
  std::vector<u8> dxil;
  const u32 bitcode_size = 8;
  const u32 total_bytes = 24 + bitcode_size;
  push_u32(dxil, (0u << 16) | (6u << 4) | 0u);  // Pixel sm6.0
  push_u32(dxil, total_bytes / 4);              // size in dwords
  dxil.insert(dxil.end(), {'D', 'X', 'I', 'L'});
  push_u32(dxil, 0x00000100u);  // dxil version 1.0
  push_u32(dxil, 16u);          // bitcode offset relative to "DXIL"
  push_u32(dxil, bitcode_size);
  dxil.insert(dxil.end(), {'B', 'C', 0xC0, 0xDE, 0, 0, 0, 0});

  // Container header (32 bytes) + 1 part offset (4 bytes) + part header (8 bytes) + dxil.
  const u32 part_offset = 36;
  const u32 total_size = part_offset + 8 + static_cast<u32>(dxil.size());
  std::vector<u8> out;
  out.insert(out.end(), {'D', 'X', 'B', 'C'});
  out.insert(out.end(), 16, 0);  // digest
  push_u16(out, 1);              // major
  push_u16(out, 0);              // minor
  push_u32(out, total_size);
  push_u32(out, 1);  // part count
  push_u32(out, part_offset);
  out.insert(out.end(), {'D', 'X', 'I', 'L'});
  push_u32(out, static_cast<u32>(dxil.size()));
  out.insert(out.end(), dxil.begin(), dxil.end());
  return out;
}

std::string read_tmp(std::FILE* f) {
  std::fflush(f);
  std::rewind(f);
  std::string out;
  char buf[512];
  while (const usize n = std::fread(buf, 1, sizeof buf, f)) out.append(buf, n);
  return out;
}

}  // namespace

TEST(shader_info_cli_parses_flags_and_paths) {
  std::vector<std::string> a1 = {"shader-info", "--verbose", "--disasm", "dir_a"};
  const auto cli = app::parse(a1);
  CHECK(cli.has_value() && cli->command == app::Command::ShaderInfo);
  CHECK(cli->shader_info.verbose && cli->shader_info.disasm);
  CHECK(cli->shader_info.paths.size() == 1 && cli->shader_info.paths[0] == "dir_a");

  std::vector<std::string> bad = {"shader-info", "--bogus"};
  CHECK(!app::parse(bad).has_value());
}

TEST(shader_info_scans_embedded_dxbc_and_reports_layout) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "larp_shader_info_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  // Write a file with padding before a valid DXBC container + another plain file.
  auto dxbc = make_dxbc_container();
  std::vector<u8> blob(16, 0xAA);
  blob.insert(blob.end(), dxbc.begin(), dxbc.end());
  {
    std::ofstream f(dir / "embedded.bin", std::ios::binary);
    f.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
  }
  {
    std::ofstream f(dir / "plain.txt", std::ios::binary);
    f << "no shaders here";
  }

  const auto u8 = dir.u8string();
  app::ShaderInfoArgs args;
  args.paths.emplace_back(u8.begin(), u8.end());
  args.verbose = true;

  std::FILE* out = std::tmpfile();
  std::FILE* err = std::tmpfile();
  const int rc = app::shader_info::run(args, out, err);
  const std::string text = read_tmp(out);
  std::fclose(out);
  std::fclose(err);
  std::filesystem::remove_all(dir);

  CHECK(rc == 0);
  CHECK(text.find("@0x10: Pixel sm6.0 bitcode 8 B, xdat false, xbop false") != std::string::npos);
  CHECK(text.find("containers found       1 (in 1 files)") != std::string::npos);
  CHECK(text.find("PC-standard layout   1") != std::string::npos);
}

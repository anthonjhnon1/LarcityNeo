#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../../../apps/larp/cli.h"
#include "../../../apps/larp/translate.h"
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

// Minimal DXBC container with no DXIL part (SM5).
std::vector<u8> make_sm5_dxbc() {
  const u32 part_offset = 36;
  const u32 total_size = part_offset + 8 + 4;
  std::vector<u8> out;
  out.insert(out.end(), {'D', 'X', 'B', 'C'});
  out.insert(out.end(), 16, 0);
  push_u16(out, 1);
  push_u16(out, 0);
  push_u32(out, total_size);
  push_u32(out, 1);
  push_u32(out, part_offset);
  out.insert(out.end(), {'S', 'H', 'D', 'R'});
  push_u32(out, 4);
  push_u32(out, 0);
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

TEST(translate_cli_parses_flags_and_jobs) {
  std::vector<std::string> a1 = {"translate", "--validate", "--list", "--jobs", "2", "dir_a"};
  const auto cli = app::parse(a1);
  CHECK(cli.has_value() && cli->command == app::Command::Translate);
  CHECK(cli->translate.validate && cli->translate.list && cli->translate.jobs == 2u);
  CHECK(cli->translate.paths.size() == 1 && cli->translate.paths[0] == "dir_a");

  std::vector<std::string> bad_jobs = {"translate", "--jobs", "0"};
  CHECK(!app::parse(bad_jobs).has_value());
}

TEST(translate_host_max_wave_parses_trimmed_numbers) {
  CHECK(app::translate::parse_host_max_wave(" 32 ") == 32u);
  CHECK(app::translate::parse_host_max_wave("64") == 64u);
  CHECK(!app::translate::parse_host_max_wave("0").has_value());
  CHECK(!app::translate::parse_host_max_wave("abc").has_value());
  CHECK(!app::translate::parse_host_max_wave(std::nullopt).has_value());
}

TEST(translate_scans_and_tallies_sm5_container) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "larp_translate_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const auto sm5 = make_sm5_dxbc();
  {
    std::ofstream f(dir / "sm5.bin", std::ios::binary);
    f.write(reinterpret_cast<const char*>(sm5.data()), static_cast<std::streamsize>(sm5.size()));
  }

  const auto u8 = dir.u8string();
  app::TranslateArgs args;
  args.paths.emplace_back(u8.begin(), u8.end());
  args.list = true;
  args.jobs = 1;

  std::FILE* out = std::tmpfile();
  std::FILE* err = std::tmpfile();
  const int rc = app::translate::run(args, out, err);
  const std::string text = read_tmp(out);
  std::fclose(out);
  std::fclose(err);
  std::filesystem::remove_all(dir);

  CHECK(rc == 0);
  CHECK(text.find("containers   1 (0 duplicates skipped)") != std::string::npos);
  CHECK(text.find("no DXIL part (SM5 or older)") != std::string::npos);
}

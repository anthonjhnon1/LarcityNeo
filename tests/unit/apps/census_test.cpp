#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../../../apps/larp/census.h"
#include "../../../apps/larp/cli.h"
#include "check.h"

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace larp;

namespace {

std::expected<app::Cli, std::string> parse_of(std::initializer_list<const char*> raw) {
  std::vector<std::string> args;
  for (const char* s : raw) args.emplace_back(s);
  return app::parse(args);
}

std::string read_tmp_file(std::FILE* f) {
  std::fflush(f);
  std::rewind(f);
  std::string out;
  char buf[512];
  while (const usize n = std::fread(buf, 1, sizeof buf, f)) {
    out.append(buf, n);
  }
  return out;
}

}  // namespace

TEST(census_cli_parses_flags_and_paths) {
  auto cli = parse_of({"census", "--strict", "--missing", "dir_a", "dir_b"});
  CHECK(cli.has_value());
  CHECK(cli->command == app::Command::Census);
  CHECK(cli->census.strict);
  CHECK(cli->census.missing);
  CHECK(cli->census.paths.size() == 2);
  CHECK(cli->census.paths[0] == "dir_a" && cli->census.paths[1] == "dir_b");

  auto empty = parse_of({"census"});
  CHECK(empty.has_value() && empty->command == app::Command::Census);
  CHECK(!empty->census.strict && !empty->census.missing && empty->census.paths.empty());

  auto bad = parse_of({"census", "--bogus"});
  CHECK(!bad.has_value());
}

TEST(census_reports_missing_scan_root) {
  const Path base = std::filesystem::temp_directory_path() / "larp_census_test_roots";
  std::filesystem::create_directories(base);
  const Path missing = base / "does_not_exist";
  std::filesystem::remove_all(missing);

  const auto u8 = [](const Path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
  };

  CHECK(app::census::resolve_roots({u8(base)}).has_value());
  const auto err = app::census::resolve_roots({u8(base), u8(missing)});
  CHECK(!err.has_value());
  CHECK(err.error().find("does_not_exist") != std::string::npos);

  std::filesystem::remove_all(base);
}

TEST(census_scans_pe_and_skips_non_pe_and_corrupt_mz) {
  const Path dir = std::filesystem::temp_directory_path() / "larp_census_test_scan";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  // Non-PE file: ignored.
  {
    std::ofstream f(dir / "notes.txt", std::ios::binary);
    f << "hello world";
  }
  // Corrupt MZ file: counted as unreadable.
  {
    std::ofstream f(dir / "broken.bin", std::ios::binary);
    f << "MZnot_a_valid_pe";
  }
  // Copy our own executable (a real PE image) into the temp dir.
#if defined(_WIN32)
  wchar_t self[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
  CHECK(n > 0 && n < MAX_PATH);
  std::filesystem::copy_file(Path(self, self + n), dir / "self.exe",
                             std::filesystem::copy_options::overwrite_existing);
#endif

  const auto s = dir.u8string();
  app::CensusArgs args;
  args.paths.emplace_back(s.begin(), s.end());
  args.strict = true;
  args.missing = true;

  std::FILE* out = std::tmpfile();
  std::FILE* err = std::tmpfile();
  CHECK(out != nullptr && err != nullptr);
  const int rc = app::census::run(args, out, err);
  const std::string text = read_tmp_file(out);
  std::fclose(out);
  std::fclose(err);

  CHECK(rc == 0);
  CHECK(text.find("1 unreadable") != std::string::npos);
  CHECK(text.find("broken.bin") != std::string::npos);
  CHECK(text.find("TOTAL") != std::string::npos);
#if defined(_WIN32)
  CHECK(text.find("1 images scanned") != std::string::npos);
  CHECK(text.find("kernel32.dll") != std::string::npos);
  CHECK(text.find("missing (by number of images using it)") != std::string::npos);
#endif

  std::filesystem::remove_all(dir);
}

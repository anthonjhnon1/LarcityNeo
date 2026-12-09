#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include "../../../apps/larp/cli.h"
#include "../../../apps/larp/lib_exports.h"
#include "check.h"
#include "larp/pe/implib.h"

using namespace larp;

namespace {

std::array<u8, 60> member_header(std::string_view name, usize size) {
  std::array<u8, 60> hdr{};
  hdr.fill(' ');
  const usize nlen = std::min<usize>(name.size(), 16);
  std::memcpy(hdr.data(), name.data(), nlen);
  const std::string sz = std::format("{:<10}", size);
  std::memcpy(hdr.data() + 48, sz.data(), 10);
  hdr[58] = '`';
  hdr[59] = '\n';
  return hdr;
}

void append_member(std::vector<u8>& archive, std::string_view name, std::span<const u8> body) {
  const auto hdr = member_header(name, body.size());
  archive.insert(archive.end(), hdr.begin(), hdr.end());
  archive.insert(archive.end(), body.begin(), body.end());
  if ((body.size() & 1u) != 0) archive.push_back('\n');
}

std::vector<u8> short_import_object(std::string_view symbol, std::string_view dll, u16 ordinal_or_hint,
                                    u16 import_type, u16 name_type) {
  std::vector<u8> payload;
  payload.insert(payload.end(), symbol.begin(), symbol.end());
  payload.push_back(0);
  payload.insert(payload.end(), dll.begin(), dll.end());
  payload.push_back(0);

  std::vector<u8> obj(20 + payload.size(), 0);
  // sig1 = 0, sig2 = 0xFFFF
  obj[2] = 0xFF;
  obj[3] = 0xFF;
  const u32 sz = static_cast<u32>(payload.size());
  obj[12] = static_cast<u8>(sz & 0xFF);
  obj[13] = static_cast<u8>((sz >> 8) & 0xFF);
  obj[14] = static_cast<u8>((sz >> 16) & 0xFF);
  obj[15] = static_cast<u8>((sz >> 24) & 0xFF);
  obj[16] = static_cast<u8>(ordinal_or_hint & 0xFF);
  obj[17] = static_cast<u8>((ordinal_or_hint >> 8) & 0xFF);
  const u16 flags = static_cast<u16>((import_type & 0x3u) | ((name_type & 0x7u) << 2));
  obj[18] = static_cast<u8>(flags & 0xFF);
  obj[19] = static_cast<u8>((flags >> 8) & 0xFF);
  std::memcpy(obj.data() + 20, payload.data(), payload.size());
  return obj;
}

std::vector<u8> junk_archive() {
  std::vector<u8> data;
  constexpr std::string_view kMagic = "!<arch>\n";
  data.insert(data.end(), kMagic.begin(), kMagic.end());
  const std::array<u8, 4> junk = {'j', 'u', 'n', 'k'};
  append_member(data, "junk.obj/", junk);
  return data;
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

TEST(implib_single_junk_member_unchanged) {
  const auto data = junk_archive();
  const auto lib = pe::ImportLibrary::parse(data);
  CHECK(lib.has_value());
  CHECK(lib->imports.empty());
  CHECK(lib->other_members == 1);
}

TEST(implib_oversized_member_is_counted_not_fatal) {
  auto data = junk_archive();
  const auto hdr = member_header("truncated.obj/", 0x100);
  data.insert(data.end(), hdr.begin(), hdr.end());
  constexpr std::string_view kShort = "12345678";
  data.insert(data.end(), kShort.begin(), kShort.end());

  const auto lib = pe::ImportLibrary::parse(data);
  CHECK(lib.has_value());
  CHECK(lib->imports.empty());
  CHECK(lib->other_members == 2);
}

TEST(implib_parses_short_imports_and_cli_lib_exports) {
  std::vector<u8> archive;
  constexpr std::string_view kMagic = "!<arch>\n";
  archive.insert(archive.end(), kMagic.begin(), kMagic.end());

  // Linker member `/` is ignored.
  const std::array<u8, 4> linker_body = {0, 0, 0, 0};
  append_member(archive, "/", linker_body);

  // Code by name, data by ordinal, undecorated name, plus duplicate.
  const auto imp1 = short_import_object("CreateFileW", "kernel32.dll", 0, 0, 1);
  const auto imp2 = short_import_object("_ignored", "xmem.dll", 42, 1, 0);
  const auto imp3 = short_import_object("_MyFunc@8", "kernel32.dll", 0, 0, 3);
  append_member(archive, "m1.dll/", imp1);
  append_member(archive, "m2.dll/", imp2);
  append_member(archive, "m3.dll/", imp3);
  append_member(archive, "m4.dll/", imp1);  // duplicate

  const auto parsed = pe::ImportLibrary::parse(archive);
  CHECK(parsed.has_value());
  CHECK(parsed->other_members == 0);
  CHECK(parsed->imports.size() == 3);

  // CLI parsing check.
  std::vector<std::string> cli_args = {"lib-exports", "--list", "foo.lib"};
  const auto cli = app::parse(cli_args);
  CHECK(cli.has_value() && cli->command == app::Command::LibExports);
  CHECK(cli->lib_exports.lib == "foo.lib" && cli->lib_exports.list);

  std::vector<std::string> missing_arg = {"lib-exports"};
  CHECK(!app::parse(missing_arg).has_value());

  // End-to-end `lib-exports` run on a temp `.lib` file.
  const std::filesystem::path path = std::filesystem::temp_directory_path() / "larp_implib_test.lib";
  {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(archive.data()), static_cast<std::streamsize>(archive.size()));
  }
  const auto u8 = path.u8string();
  app::LibExportsArgs run_args{std::string(u8.begin(), u8.end()), true};
  std::FILE* out_f = std::tmpfile();
  std::FILE* err_f = std::tmpfile();
  const int rc = app::lib_exports::run(run_args, out_f, err_f);
  const std::string text = read_tmp(out_f);
  std::fclose(out_f);
  std::fclose(err_f);
  std::filesystem::remove(path);

  CHECK(rc == 0);
  CHECK(text.find("3 exports from 2 DLLs (0 other members)") != std::string::npos);
  CHECK(text.find("kernel32.dll") != std::string::npos);
  CHECK(text.find("CreateFileW") != std::string::npos);
  CHECK(text.find("MyFunc") != std::string::npos);
  CHECK(text.find("#42") != std::string::npos);
}

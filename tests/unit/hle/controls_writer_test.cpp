#include "larp/hle/modules/gameinput/controls.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include "check.h"

using namespace larp;
using namespace larp::hle::gameinput::controls;

TEST(controls_writer_vk_name_round_trips_with_parse_vk) {
  constexpr std::array<u8, 48> vks = {
      'W',  'E',  '0',  '9',  0x01, 0x02, 0x04, 0x05, 0x06, 0x20, 0x10, 0x11,
      0x12, 0x09, 0x0D, 0x1B, 0x08, 0x25, 0x26, 0x27, 0x28, 0x14, 0x2D, 0x2E,
      0x24, 0x23, 0x21, 0x22, 0x70, 0x7B, 0x60, 0x69, 0x6A, 0x6B, 0x6D, 0x6E,
      0x6F, 0xBD, 0xBB, 0xBC, 0xBE, 0xBF, 0xBA, 0xDB, 0xDD, 0xDC, 0xC0, 0xDE,
  };
  for (u8 vk : vks) {
    const std::string name = vk_name(vk);
    CHECK(parse_vk(name) == std::optional<u8>{vk});
  }
  CHECK(vk_name(0x01) == "Mouse1");
  CHECK(vk_name(0x05) == "Mouse4");
  CHECK(vk_name(0x06) == "Mouse5");
  CHECK(vk_name(0xF1) == "0xF1");

  CHECK(normalize_rebind_vk(0xA0) == 0x10);
  CHECK(normalize_rebind_vk(0xA1) == 0x10);
  CHECK(normalize_rebind_vk(0xA2) == 0x11);
  CHECK(normalize_rebind_vk(0xA3) == 0x11);
  CHECK(normalize_rebind_vk(0xA4) == 0x12);
  CHECK(normalize_rebind_vk(0xA5) == 0x12);
  CHECK(normalize_rebind_vk('W') == 'W');
}

TEST(controls_writer_upsert_preserves_comments_and_deduplicates_aliases) {
  constexpr std::string_view raw =
      "# User comment\n[Controls]\na = Shift\nsensitivity = 1.5\njump = Space\n";
  constexpr std::array<std::string_view, 1> aliases = {"a"};
  const std::string updated = upsert_ini_key(raw, "sprint", aliases, "Ctrl");
  CHECK(updated.find("# User comment") != std::string::npos);
  CHECK(updated.find("[Controls]") != std::string::npos);
  CHECK(updated.find("sprint = Ctrl") != std::string::npos);
  CHECK(updated.find("a = Shift") == std::string::npos);
  CHECK(updated.find("sensitivity = 1.5") != std::string::npos);

  const Entries parsed = parse_ini(updated);
  CHECK(parsed.count("sprint") == 1 && parsed.at("sprint") == "Ctrl");
  CHECK(parsed.count("a") == 0);

  // Empty file gets header comment and new key.
  const std::string fresh = upsert_ini_key("", "invert_y", {}, "1");
  CHECK(fresh.find("# Mouse & Keyboard controls for larp") != std::string::npos);
  CHECK(fresh.find("invert_y = 1\n") != std::string::npos);

  // CRLF line endings are preserved.
  const std::string crlf = upsert_ini_key("sensitivity = 1.0\r\n", "sensitivity", {}, "2.5");
  CHECK(crlf == "sensitivity = 2.5\r\n");
}

TEST(controls_writer_save_atomic_writes_and_replaces_file) {
  const Path dir = std::filesystem::temp_directory_path() / "larp_controls_writer_test";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);

  const Path ini = dir / "sub" / "controls.ini";
  const auto r1 = save_atomic(ini, "sensitivity = 1.25\n");
  CHECK(r1.has_value());
  const auto r2 = save_atomic(ini, "sensitivity = 2.00\n");
  CHECK(r2.has_value());

  std::ifstream in(ini, std::ios::binary);
  const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(content == "sensitivity = 2.00\n");

  std::filesystem::remove_all(dir, ec);
}

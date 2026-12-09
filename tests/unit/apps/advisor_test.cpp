#include <cstring>
#include <limits>
#include <string_view>
#include <vector>

#include "../../../apps/larp/advisor.h"
#include "check.h"

using namespace larp;

namespace {

std::vector<u8> make_type17(u16 mem_size, u16 rated, u16 configured, std::string_view strings) {
  std::vector<u8> t(0x28, 0);
  t[0] = 17;
  t[1] = static_cast<u8>(t.size());
  t[0x0C] = static_cast<u8>(mem_size & 0xFF);
  t[0x0D] = static_cast<u8>((mem_size >> 8) & 0xFF);
  t[0x15] = static_cast<u8>(rated & 0xFF);
  t[0x16] = static_cast<u8>((rated >> 8) & 0xFF);
  t[0x20] = static_cast<u8>(configured & 0xFF);
  t[0x21] = static_cast<u8>((configured >> 8) & 0xFF);
  if (strings.empty()) {
    t.push_back(0);
    t.push_back(0);
  } else {
    t.insert(t.end(), strings.begin(), strings.end());
    t.push_back(0);
  }
  return t;
}

}  // namespace

TEST(advisor_detects_xmp_off_and_picks_slowest_populated_dimm) {
  std::vector<u8> table = {0, 8, 0, 0, 0, 0, 0, 0, 'B', 'I', 'O', 'S', 0, 0};
  const auto ok_dimm = make_type17(16384, 3200, 3200, std::string_view("DIMM_A1\0", 8));
  table.insert(table.end(), ok_dimm.begin(), ok_dimm.end());
  CHECK(!app::advisor::parse_smbios_ram_below_rated(table).has_value());

  const auto slow1 = make_type17(16384, 3600, 2666, std::string_view("DIMM_A2\0", 8));
  const auto slow2 = make_type17(16384, 3200, 2133, std::string_view("DIMM_B2\0", 8));
  table.insert(table.end(), slow1.begin(), slow1.end());
  table.insert(table.end(), slow2.begin(), slow2.end());
  const auto res = app::advisor::parse_smbios_ram_below_rated(table);
  CHECK(res.has_value() && res->first == 2133 && res->second == 3200);
}

TEST(advisor_ignores_empty_and_unknown_size_slots) {
  std::vector<u8> table;
  const auto empty = make_type17(0, 3200, 2133, {});
  const auto unknown = make_type17(0xFFFF, 3200, 2133, {});
  table.insert(table.end(), empty.begin(), empty.end());
  table.insert(table.end(), unknown.begin(), unknown.end());
  CHECK(!app::advisor::parse_smbios_ram_below_rated(table).has_value());
}

TEST(advisor_ignores_out_of_range_configured_speeds_without_overflowing) {
  for (const u16 configured : {static_cast<u16>(std::numeric_limits<u16>::max() - 100),
                               std::numeric_limits<u16>::max()}) {
    const auto table = make_type17(16384, 3200, configured, {});
    CHECK(!app::advisor::parse_smbios_ram_below_rated(table).has_value());
  }
}

TEST(advisor_handles_truncated_and_malformed_tables) {
  CHECK(!app::advisor::parse_smbios_ram_below_rated({}).has_value());
  const std::vector<u8> tiny = {17, 2, 0, 0};
  const std::vector<u8> trunc = {17, 0x28, 0, 0, 0, 0};
  CHECK(!app::advisor::parse_smbios_ram_below_rated(tiny).has_value());
  CHECK(!app::advisor::parse_smbios_ram_below_rated(trunc).has_value());

  auto unterminated = make_type17(16384, 3200, 2133, {});
  unterminated.pop_back();
  const auto res = app::advisor::parse_smbios_ram_below_rated(unterminated);
  CHECK(res.has_value() && res->first == 2133 && res->second == 3200);
}

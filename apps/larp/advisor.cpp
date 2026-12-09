#include "advisor.h"

#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace larp::app::advisor {

namespace {

u16 read_u16_le(const u8* p) noexcept { return static_cast<u16>(p[0] | (u16{p[1]} << 8)); }

bool advisor_silenced() noexcept {
  const char* const v = std::getenv("LARP_NO_ADVISOR");
  if (v == nullptr) return false;
  std::string_view s(v);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s == "1";
}

}  // namespace

std::optional<std::pair<u16, u16>> parse_smbios_ram_below_rated(std::span<const u8> data) noexcept {
  usize i = 0;
  std::optional<std::pair<u16, u16>> worst;
  while (i + 4 <= data.size()) {
    const u8 kind = data[i];
    const usize len = data[i + 1];
    if (len < 4 || i + len > data.size()) break;

    // SMBIOS Type 17: Memory Device
    // Offset 0x0C: Size (u16; 0 = empty slot, 0xFFFF = unknown)
    // Offset 0x15: Speed (rated MT/s, u16)
    // Offset 0x20: Configured Memory Speed (MT/s, u16, SMBIOS 2.7+)
    if (kind == 17 && len >= 0x22) {
      const u16 mem_size = read_u16_le(data.data() + i + 0x0C);
      const u16 rated = read_u16_le(data.data() + i + 0x15);
      const u16 configured = read_u16_le(data.data() + i + 0x20);
      const u32 configured_plus_200 = static_cast<u32>(configured) + 200u;
      if (mem_size != 0 && mem_size != 0xFFFF && rated >= 2400 && rated < 20000 && configured >= 1600 &&
          configured_plus_200 < rated) {
        if (!worst || configured < worst->first) {
          worst = {configured, rated};
        }
      }
    }

    // Advance past formatted area + double-NUL string section.
    usize j = i + len;
    bool terminated = false;
    while (j + 1 < data.size()) {
      if (data[j] == 0 && data[j + 1] == 0) {
        j += 2;
        terminated = true;
        break;
      }
      ++j;
    }
    if (!terminated) break;
    i = j;
  }
  return worst;
}

std::optional<std::pair<u16, u16>> check_ram_below_rated() {
#if defined(_WIN32)
  constexpr DWORD kRsmb = ('R' << 24) | ('S' << 16) | ('M' << 8) | 'B';
  const UINT size = GetSystemFirmwareTable(kRsmb, 0, nullptr, 0);
  if (size < 16 || size > 4u * 1024u * 1024u) return std::nullopt;
  std::vector<u8> buf(size, 0);
  const UINT got = GetSystemFirmwareTable(kRsmb, 0, buf.data(), size);
  if (got < 16 || got > size) return std::nullopt;
  // RawSMBIOSData header is 8 bytes; table data starts at offset 8.
  return parse_smbios_ram_below_rated(std::span<const u8>(buf.data() + 8, got - 8));
#else
  return std::nullopt;
#endif
}

void check_ram_at_start(std::FILE* err) {
  if (advisor_silenced()) return;
  if (const auto slow = check_ram_below_rated()) {
    const std::string line =
        std::format("[advisor] Desktop RAM is running at {} MT/s (rated {} MT/s — XMP/EXPO appears off in BIOS).\n",
                    slow->first, slow->second);
    std::fwrite(line.data(), 1, line.size(), err);
    std::fflush(err);
  }
}

}  // namespace larp::app::advisor

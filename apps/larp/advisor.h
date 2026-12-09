// Startup hardware & driver health advisor for `larp` (port of
// apps/larp/src/advisor.rs, synced to 06c7b857).
//
// Reads SMBIOS Type 17 (Memory Device) tables via `GetSystemFirmwareTable('RSMB', 0)`
// to warn if desktop RAM is running meaningfully below its rated speed
// (XMP/EXPO off in BIOS). Set `LARP_NO_ADVISOR=1` to silence.
#pragma once

#include <cstdio>
#include <optional>
#include <span>
#include <utility>

#include "larp/core/base.h"

namespace larp::app::advisor {

// Parses raw SMBIOS table bytes (after the 8-byte `RawSMBIOSData` header)
// for Type 17 (Memory Device) entries running meaningfully below their rated
// speed. Returns `{configured_mts, rated_mts}` for the slowest populated DIMM.
[[nodiscard]] std::optional<std::pair<u16, u16>> parse_smbios_ram_below_rated(std::span<const u8> data) noexcept;

// Queries the system SMBIOS table for underclocked RAM.
[[nodiscard]] std::optional<std::pair<u16, u16>> check_ram_below_rated();

// Runs the RAM speed advisor check, printing a warning to `err` unless
// `LARP_NO_ADVISOR=1`.
void check_ram_at_start(std::FILE* err = stderr);

}  // namespace larp::app::advisor

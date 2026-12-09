// `larp translate`: offline batch shader translation (port of
// apps/larp/src/translate.rs, synced to 06c7b857).
//
// Scans files/directories (or `LARP_GAME_DIR`) for SGD5 shader records and
// embedded DXBC containers, deduplicates by BLAKE3 hash of the DXIL part,
// translates each native program through `larp::shader::emit::translate`,
// optionally validates emitted DXIL with `dxil.dll` (`--validate`), and
// tallies outcomes and failures.
#pragma once

#include <cstdio>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli.h"
#include "larp/core/base.h"
#include "larp/core/config.h"

namespace larp::app::translate {

// Parses `LARP_HOST_MAX_WAVE` (trimmed unsigned integer, e.g. 32 or 64).
[[nodiscard]] std::optional<u32> parse_host_max_wave(std::optional<std::string_view> value) noexcept;

// Resolves `paths`, defaulting to `LARP_GAME_DIR` when empty, and verifies
// every scan root exists.
[[nodiscard]] std::expected<std::vector<Path>, std::string> resolve_roots(const std::vector<std::string>& paths);

// Runs the offline batch translator; returns 0 on success or 1 on error.
[[nodiscard]] int run(const TranslateArgs& args, std::FILE* out = stdout, std::FILE* err = stderr);

}  // namespace larp::app::translate

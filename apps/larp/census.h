// `larp census`: aggregate the imports of every PE image under the given paths
// and show which ones our runtime covers (port of apps/larp/src/census.rs,
// synced to 06c7b857).
#pragma once

#include <cstdio>
#include <expected>
#include <string>
#include <vector>

#include "cli.h"
#include "larp/core/base.h"
#include "larp/core/config.h"

namespace larp::app::census {

// Resolves `paths`, defaulting to `LARP_GAME_DIR` when empty, and verifies every
// scan root exists.
[[nodiscard]] std::expected<std::vector<Path>, std::string> resolve_roots(const std::vector<std::string>& paths);

// Runs the census and writes the formatted table to `out`; returns 0 on success
// or 1 with an error message written to `err`.
[[nodiscard]] int run(const CensusArgs& args, std::FILE* out = stdout, std::FILE* err = stderr);

// Cheap pre-filter: an `MZ` header, regardless of extension.
[[nodiscard]] bool looks_like_pe(const Path& path) noexcept;

}  // namespace larp::app::census

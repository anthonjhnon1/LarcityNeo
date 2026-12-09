// `larp shader-info`: survey shader containers (bitcode, console additions and
// native GFX10 code; port of apps/larp/src/shader.rs, synced to 06c7b857).
#pragma once

#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "cli.h"
#include "larp/core/base.h"
#include "larp/core/config.h"
#include "larp/game/sgd5.h"

namespace larp::app::shader_info {

// Files above this size are skipped (read whole into memory for now).
inline constexpr u64 kMaxFile = u64{2} << 30;

// A shader container in a file: as is, or packed in an SGD5 record.
struct Source {
  bool packed = false;
  usize offset = 0;
  std::span<const u8> raw_data;
  sgd5::Record record{};

  // Container bytes; nullopt if a packed record is corrupt.
  [[nodiscard]] std::optional<std::vector<u8>> bytes() const;
  [[nodiscard]] std::string label() const;
};

// The packed records of SGD5 data, and every raw DXBC container stored as is.
[[nodiscard]] std::vector<Source> find_sources(std::span<const u8> data);

// Resolves `paths`, defaulting to `LARP_GAME_DIR` when empty, and verifies
// every scan root exists.
[[nodiscard]] std::expected<std::vector<Path>, std::string> resolve_roots(const std::vector<std::string>& paths);

// Runs `shader-info` and writes the report to `out` (warnings/errors to `err`).
[[nodiscard]] int run(const ShaderInfoArgs& args, std::FILE* out = stdout, std::FILE* err = stderr);

}  // namespace larp::app::shader_info

// COFF import libraries (`.lib`): port of larp-pe implib.rs (synced to 06c7b857).
//
// An umbrella import library tells us which DLL provides each API that a
// console title may link against.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "larp/core/base.h"

namespace larp::pe {

enum class LibImportKind : u8 {
  Code = 0,
  Data = 1,
  Const = 2,
};

// Owned `ImportSymbol` for an import library entry.
struct LibSymbol {
  bool by_ordinal = false;
  u16 ordinal = 0;
  std::string name;

  auto operator<=>(const LibSymbol&) const = default;
};

// One `dll!export` pair described by an import library.
struct LibImport {
  std::string dll;
  LibSymbol symbol;
  LibImportKind kind = LibImportKind::Code;

  auto operator<=>(const LibImport&) const = default;
};

// Result of reading a COFF `.lib` import library.
struct ImportLibrary {
  std::vector<LibImport> imports;
  // Members that are not short-format import objects (regular objects,
  // long-format import descriptors, or truncated members).
  usize other_members = 0;

  [[nodiscard]] static Result<ImportLibrary> parse(std::span<const u8> data);
};

}  // namespace larp::pe

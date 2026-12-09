#include "larp/pe/implib.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <optional>
#include <string_view>

namespace larp::pe {

namespace {

constexpr std::string_view kArchMagic = "!<arch>\n";
constexpr usize kMemberHeaderSize = 60;

u16 read_u16_le(const u8* p) noexcept { return static_cast<u16>(p[0] | (u16{p[1]} << 8)); }

u32 read_u32_le(const u8* p) noexcept {
  return u32{p[0]} | (u32{p[1]} << 8) | (u32{p[2]} << 16) | (u32{p[3]} << 24);
}

std::string_view trim_spaces(std::string_view s) noexcept {
  while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
  while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
  return s;
}

bool is_linker_member(std::string_view name_field) noexcept {
  const std::string_view trimmed = trim_spaces(name_field);
  return trimmed == "/" || trimmed == "//" || trimmed == "/SYM64/";
}

std::optional<usize> parse_decimal_size(std::string_view field) noexcept {
  const std::string_view trimmed = trim_spaces(field);
  if (trimmed.empty()) return std::nullopt;
  usize value = 0;
  const auto [end, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
  if (ec != std::errc{} || end != trimmed.data() + trimmed.size()) return std::nullopt;
  return value;
}

std::string_view strip_import_prefix(std::string_view name) noexcept {
  if (!name.empty() && (name.front() == '?' || name.front() == '@' || name.front() == '_')) {
    name.remove_prefix(1);
  }
  return name;
}

// Parses a short-format COFF import object (`IMPORT_OBJECT_HEADER`, 20 bytes
// followed by `symbol\0dll\0`).
std::optional<LibImport> parse_short_import(std::span<const u8> member) {
  if (member.size() < 20) return std::nullopt;
  const u16 sig1 = read_u16_le(member.data() + 0);
  const u16 sig2 = read_u16_le(member.data() + 2);
  if (sig1 != 0x0000 || sig2 != 0xFFFF) return std::nullopt;

  const u32 size_of_data = read_u32_le(member.data() + 12);
  const u16 ordinal_or_hint = read_u16_le(member.data() + 16);
  const u16 flags = read_u16_le(member.data() + 18);

  const u16 import_type = flags & 0x3u;
  if (import_type > 2) return std::nullopt;
  const u16 name_type = (flags >> 2) & 0x7u;
  if (name_type > 3) return std::nullopt;

  const usize data_end = 20 + static_cast<usize>(size_of_data);
  if (data_end > member.size()) return std::nullopt;

  const std::string_view payload(reinterpret_cast<const char*>(member.data() + 20), size_of_data);
  const usize nul1 = payload.find('\0');
  if (nul1 == std::string_view::npos) return std::nullopt;
  const std::string_view sym_raw = payload.substr(0, nul1);
  const std::string_view rest = payload.substr(nul1 + 1);
  const usize nul2 = rest.find('\0');
  if (nul2 == std::string_view::npos) return std::nullopt;
  const std::string_view dll_raw = rest.substr(0, nul2);

  LibImport out;
  out.dll = std::string(dll_raw);
  out.kind = static_cast<LibImportKind>(import_type);

  if (name_type == 0) {
    out.symbol = LibSymbol{true, ordinal_or_hint, {}};
  } else {
    std::string_view name = sym_raw;
    if (name_type == 2) {
      name = strip_import_prefix(name);
    } else if (name_type == 3) {
      name = strip_import_prefix(name);
      if (const usize at = name.find('@'); at != std::string_view::npos) {
        name = name.substr(0, at);
      }
    }
    out.symbol = LibSymbol{false, 0, std::string(name)};
  }
  return out;
}

}  // namespace

Result<ImportLibrary> ImportLibrary::parse(std::span<const u8> data) {
  if (data.size() < kArchMagic.size() ||
      std::memcmp(data.data(), kArchMagic.data(), kArchMagic.size()) != 0) {
    return std::unexpected(Error{Errc::BadMagic});
  }

  ImportLibrary lib;
  usize offset = kArchMagic.size();
  while (offset < data.size()) {
    if (data.size() - offset < kMemberHeaderSize) {
      return std::unexpected(Error{Errc::Truncated});
    }
    const u8* const hdr = data.data() + offset;
    if (hdr[58] != '`' || hdr[59] != '\n') {
      return std::unexpected(Error{Errc::Malformed});
    }
    const std::string_view name_field(reinterpret_cast<const char*>(hdr), 16);
    const std::string_view size_field(reinterpret_cast<const char*>(hdr + 48), 10);
    const auto member_size = parse_decimal_size(size_field);
    if (!member_size) return std::unexpected(Error{Errc::Malformed});

    offset += kMemberHeaderSize;
    if (*member_size > data.size() - offset) {
      // A member whose declared size runs past the archive data is malformed,
      // but it must not discard the whole library; count it like any other
      // unreadable member.
      if (!is_linker_member(name_field)) ++lib.other_members;
      break;
    }

    const std::span<const u8> member = data.subspan(offset, *member_size);
    offset += *member_size;
    if ((offset & 1u) != 0 && offset < data.size()) ++offset;

    if (is_linker_member(name_field)) continue;

    if (auto imp = parse_short_import(member)) {
      lib.imports.push_back(std::move(*imp));
    } else {
      ++lib.other_members;
    }
  }

  std::sort(lib.imports.begin(), lib.imports.end());
  lib.imports.erase(std::unique(lib.imports.begin(), lib.imports.end()), lib.imports.end());
  return lib;
}

}  // namespace larp::pe

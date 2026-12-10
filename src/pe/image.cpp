#include "larp/pe/image.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// ImageInfo::parse mirrors larp-pe's Rust `ImageInfo::parse` (larp_pe_image.rs
// on top of the `object` crate) check for check, so both accept and reject
// the same inputs. Each rejection site carries the Rust error message as a
// comment.
//
// Assumptions that the attached sources do not settle (verify against the
// Rust build if the fuzz-diff disagrees):
//  * `From<object::Error> for PeError` yields PeError::Malformed.
//  * `object` is built with its default read features (archive, coff, elf,
//    macho, pe, xcoff, unaligned; no wasm/goff). This only decides whether a
//    non-MZ file is Unsupported ("expected PE32+, found X") or Malformed
//    ("Unknown file magic"); it is rejected either way.
//  * ImageImportDescriptor::is_null / ImageDelayloadDescriptor::is_null test
//    every field of the descriptor (as in upstream object).
//  * usize is 64 bits on the Rust side (`u32 as usize` never truncates).
//
// Field-value conventions where image.h cannot express the Rust type:
//  * Strings are converted like String::from_utf8_lossy (U+FFFD per invalid
//    sequence).
//  * Export::rva of a forwarder keeps the raw address-table entry (Rust:
//    None); `forward` is "dll.name" or "dll.#ordinal" exactly as Rust formats.
//  * Tls::callback_vas holds VAs (Rust: RVAs); each one is still validated
//    with va_to_rva. Tls fields Rust never reads (raw_start, raw_end,
//    index_va, zero_fill, characteristics) are filled when the bytes exist
//    and never cause a rejection.
//  * export_name has no Rust counterpart and stays best effort.

namespace larp::pe {

namespace {

// Bounds-checked little-endian reads from the file (used by relocations()).
class Reader {
 public:
  explicit Reader(std::span<const u8> f) noexcept : f_(f) {}

  template <class T>
  Result<T> at(u64 off) const noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    if (off > f_.size() || f_.size() - off < sizeof(T)) return err(Errc::Truncated);
    T v;
    std::memcpy(&v, f_.data() + off, sizeof(T));
    return v;
  }

  // A NUL-terminated string at `off`, at most `max` bytes.
  Result<std::string_view> cstr(u64 off, usize max = 4096) const noexcept {
    if (off >= f_.size()) return err(Errc::OutOfRange);
    const usize avail = f_.size() - static_cast<usize>(off);
    const usize lim = avail < max ? avail : max;
    const char* p = reinterpret_cast<const char*>(f_.data() + off);
    const void* nul = std::memchr(p, 0, lim);
    if (!nul) return err(Errc::Malformed);
    return std::string_view(p, static_cast<const char*>(nul) - p);
  }

  usize size() const noexcept { return f_.size(); }

 private:
  std::span<const u8> f_;
};

template <class T>
std::span<const T> to_arena(Arena& a, const std::vector<T>& v) noexcept {
  if (v.empty()) return {};
  T* p = static_cast<T*>(a.alloc(sizeof(T) * v.size(), alignof(T)));
  std::memcpy(static_cast<void*>(p), v.data(), sizeof(T) * v.size());
  return {p, v.size()};
}

Result<u64> file_off(const ImageInfo& info, u32 rva) noexcept {
  if (auto o = info.rva_to_file_offset(rva)) return *o;
  return err(Errc::OutOfRange);
}

// ---------------------------------------------------------------------------
// Primitives with the semantics of object's ReadRef / Bytes.
// ---------------------------------------------------------------------------

using View = std::span<const u8>;

// ReadRef::read_bytes_at: `size` bytes at `off`; fails unless
// off <= len && size <= len - off (so an empty read at the very end is fine).
std::optional<View> bytes_at(View d, u64 off, u64 size) noexcept {
  if (off > d.size()) return std::nullopt;
  if (size > d.size() - off) return std::nullopt;
  return d.subspan(static_cast<usize>(off), static_cast<usize>(size));
}

template <class T>
std::optional<T> rd(View d, u64 off) noexcept {
  static_assert(std::is_trivially_copyable_v<T>);
  const auto b = bytes_at(d, off, sizeof(T));
  if (!b) return std::nullopt;
  T v;
  std::memcpy(&v, b->data(), sizeof(T));
  return v;
}

// A field of a fixed-size record whose extent the caller has already
// validated. Still checked: reads T{} instead of going out of bounds.
template <class T>
T field(View rec, u64 off) noexcept {
  return rd<T>(rec, off).value_or(T{});
}

// Bytes::read_string_at: the bytes from `off` up to (not including) the first
// NUL. Fails if `off` is past the data or no NUL follows (off == len fails
// too: nothing left to hold the terminator).
std::optional<View> str_at(View d, u64 off) noexcept {
  if (off >= d.size()) return std::nullopt;
  const View rest = d.subspan(static_cast<usize>(off));
  const void* nul = std::memchr(rest.data(), 0, rest.size());
  if (!nul) return std::nullopt;
  return rest.first(static_cast<usize>(static_cast<const u8*>(nul) - rest.data()));
}

bool all_zero(View v) noexcept {
  for (const u8 b : v)
    if (b != 0) return false;
  return true;
}

// String::from_utf8_lossy (core::str::Utf8Chunks): every maximal invalid
// sequence becomes one U+FFFD.
std::string lossy(View s) {
  std::string out;
  out.reserve(s.size());
  const usize n = s.size();
  const auto at = [&](usize k) noexcept -> u8 { return k < n ? s[k] : u8{0}; };
  const auto cont = [&](usize k) noexcept -> bool { return (at(k) & 0xC0) == 0x80; };
  usize i = 0;
  while (i < n) {
    const usize start = i;
    const u8 b = s[i++];
    bool ok = true;
    if (b >= 0x80) {
      if (b >= 0xC2 && b <= 0xDF) {
        if (cont(i)) ++i; else ok = false;
      } else if (b >= 0xE0 && b <= 0xEF) {
        const u8 c = at(i);
        const bool first = (b == 0xE0 && c >= 0xA0 && c <= 0xBF) || (b >= 0xE1 && b <= 0xEC && c >= 0x80 && c <= 0xBF) ||
                           (b == 0xED && c >= 0x80 && c <= 0x9F) || (b >= 0xEE && c >= 0x80 && c <= 0xBF);
        if (!first) {
          ok = false;
        } else {
          ++i;
          if (cont(i)) ++i; else ok = false;
        }
      } else if (b >= 0xF0 && b <= 0xF4) {
        const u8 c = at(i);
        const bool first = (b == 0xF0 && c >= 0x90 && c <= 0xBF) || (b >= 0xF1 && b <= 0xF3 && c >= 0x80 && c <= 0xBF) ||
                           (b == 0xF4 && c >= 0x80 && c <= 0x8F);
        if (!first) {
          ok = false;
        } else {
          ++i;
          if (!cont(i)) {
            ok = false;
          } else {
            ++i;
            if (cont(i)) ++i; else ok = false;
          }
        }
      } else {
        ok = false;
      }
    }
    if (ok) {
      out.append(reinterpret_cast<const char*>(s.data() + start), i - start);
    } else {
      out.append("\xEF\xBF\xBD");
    }
  }
  return out;
}

std::string_view copy_lossy(Arena& arena, View s) noexcept {
  if (s.empty()) return {};
  bool ascii = true;
  for (const u8 b : s) {
    if (b >= 0x80) {
      ascii = false;
      break;
    }
  }
  if (ascii) return arena.copy(std::string_view(reinterpret_cast<const char*>(s.data()), s.size()));
  const std::string conv = lossy(s);
  return arena.copy(std::string_view(conv));
}

// ---------------------------------------------------------------------------
// object::read::pe::SectionTable lookups (object_pe_section.rs).
// A section's file range is (PointerToRawData, min(VirtualSize, SizeOfRawData)).
// A section that fails any step is skipped and the search goes on (find_map).
// ---------------------------------------------------------------------------

struct SecData {
  View data;
  u32 va;
};

// SectionTable::pe_data_at: data from `va` to the end of its section.
std::optional<View> pe_data_at(std::span<const Section> secs, View file, u32 va) noexcept {
  for (const Section& s : secs) {
    if (va < s.rva) continue;
    const u32 off = va - s.rva;
    const u32 size = std::min(s.virtual_size, s.file_size);
    if (off >= size) continue;                           // must be inside, not at the end
    if (s.file_offset > 0xFFFFFFFFu - off) continue;     // checked_add overflow
    if (const auto b = bytes_at(file, u64{s.file_offset} + off, u64{size} - off)) return b;
  }
  return std::nullopt;
}

// The file data from `va` to the end of its section, mapped as
// ImageInfo::rva_to_file_offset maps it: a section whose VirtualSize is 0 is
// backed by its SizeOfRawData (upstream #5386). pe_data_at maps nothing of
// such a section.
std::optional<View> file_data_at(std::span<const Section> secs, View file, u32 va) noexcept {
  for (const Section& s : secs) {
    if (va < s.rva) continue;
    const u32 off = va - s.rva;
    const u32 size = s.virtual_size == 0 ? s.file_size : std::min(s.virtual_size, s.file_size);
    if (off >= size) continue;
    if (s.file_offset > 0xFFFFFFFFu - off) continue;
    if (const auto b = bytes_at(file, u64{s.file_offset} + off, u64{size} - off)) return b;
  }
  return std::nullopt;
}

// SectionTable::pe_data_containing: the whole data of the section holding `va`.
std::optional<SecData> pe_data_containing(std::span<const Section> secs, View file, u32 va) noexcept {
  for (const Section& s : secs) {
    if (va < s.rva) continue;
    const u32 off = va - s.rva;
    const u32 size = std::min(s.virtual_size, s.file_size);
    if (off >= size) continue;
    if (const auto b = bytes_at(file, s.file_offset, size)) return SecData{*b, s.rva};
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// FileKind::parse + the `kind != Pe64` test of larp-pe.
// ---------------------------------------------------------------------------

// True if FileKind::parse would recognise a non-MZ file as some other format
// (larp then reports Unsupported "expected PE32+, found ..."), false if it
// fails with "Unknown file magic" / "Unknown anon object file" (Malformed).
bool is_other_known_kind(View file, View m) noexcept {
  if (m.size() < 8) return false;
  if (std::memcmp(m.data(), "!<arch>\n", 8) == 0 || std::memcmp(m.data(), "!<thin>\n", 8) == 0) return true;  // Archive
  if (std::memcmp(m.data(), "dyld_v1 ", 8) == 0) return true;                                                   // DyldCache
  if (m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F' && (m[4] == 1 || m[4] == 2)) return true;       // Elf32/64
  if (m[0] == 0xFE && m[1] == 0xED && m[2] == 0xFA && (m[3] == 0xCE || m[3] == 0xCF)) return true;              // MachO BE
  if ((m[0] == 0xCE || m[0] == 0xCF) && m[1] == 0xFA && m[2] == 0xED && m[3] == 0xFE) return true;              // MachO LE
  if (m[0] == 0xCA && m[1] == 0xFE && m[2] == 0xBA && (m[3] == 0xBE || m[3] == 0xBF)) return true;              // MachO fat
  // COFF: arm, arm64, arm64ec, ppc (x3), x86, x86-64.
  if ((m[0] == 0xC4 && m[1] == 0x01) || (m[0] == 0x64 && m[1] == 0xAA) || (m[0] == 0x41 && m[1] == 0xA6) ||
      (m[0] == 0xF0 && m[1] == 0x01) || (m[0] == 0xF1 && m[1] == 0x01) || (m[0] == 0xF2 && m[1] == 0x01) ||
      (m[0] == 0x4C && m[1] == 0x01) || (m[0] == 0x64 && m[1] == 0x86))
    return true;
  if (m[0] == 0x00 && m[1] == 0x00 && m[2] == 0xFF && m[3] == 0xFF && m[5] == 0x00) {
    if (m[4] == 0x00) return true;  // CoffImport
    if (m[4] == 0x02) {
      // coff::anon_object_class_id: AnonObjectHeader (32 bytes), class id at 12.
      static constexpr u8 kBigObj[16] = {0xC7, 0xA1, 0xBA, 0xD1, 0xEE, 0xBA, 0xA9, 0x4B,
                                         0xAF, 0x20, 0xFA, 0xF6, 0x6A, 0xA4, 0xDC, 0xB8};
      const auto hdr = bytes_at(file, 0, 32);
      if (!hdr) return false;  // "Unknown anon object file"
      return std::memcmp(hdr->data() + 12, kBigObj, 16) == 0;  // CoffBig, else "Unknown anon object file"
    }
  }
  if (m[0] == 0x01 && (m[1] == 0xDF || m[1] == 0xF7)) return true;  // Xcoff32/64
  return false;
}

Result<void> require_pe64_kind(View file) noexcept {
  const auto magic = bytes_at(file, 0, 16);
  if (!magic) return err(Errc::Malformed);  // "Could not read file magic" / "File too short"
  const View m = *magic;
  if (m[0] == 'M' && m[1] == 'Z') {
    // pe::optional_header_magic; any failure in it is "Unknown MS-DOS file".
    if (!bytes_at(file, 0, 64)) return err(Errc::Malformed);  // "Unknown MS-DOS file" (DOS header size)
    const u32 lfanew = field<u32>(file, 0x3C);
    const auto nt32 = bytes_at(file, lfanew, 120);            // ImageNtHeaders32
    if (!nt32) return err(Errc::Malformed);                   // "Unknown MS-DOS file" (NT headers offset/size)
    if (field<u32>(*nt32, 0) != 0x00004550u) return err(Errc::Malformed);  // "Unknown MS-DOS file" (PE magic)
    const u16 opt_magic = field<u16>(*nt32, 24);
    if (opt_magic == 0x20B) return {};                        // FileKind::Pe64
    if (opt_magic == 0x10B) return err(Errc::Unsupported);    // "expected PE32+, found Pe32"
    return err(Errc::Malformed);                              // "Unknown MS-DOS file"
  }
  if (is_other_known_kind(file, m)) return err(Errc::Unsupported);  // "expected PE32+, found {kind:?}"
  return err(Errc::Malformed);                                      // "Unknown file magic"
}

// ---------------------------------------------------------------------------
// Imports (object_pe_import.rs + larp's `entries`).
// ---------------------------------------------------------------------------

// `thunks` is the import section data from the thunk table address onwards;
// `names`/`names_va` is the section used for hint/name lookups.
Result<std::span<const ImportEntry>> read_entries(View thunks, u32 iat_rva, u32 size_of_image, View names, u32 names_va,
                                                  Arena& arena) noexcept {
  std::vector<ImportEntry> out;
  u64 pos = 0;
  for (;;) {
    const auto raw = rd<u64>(thunks, pos);
    if (!raw) return err(Errc::Malformed);  // "Missing PE null import thunk"
    pos += 8;
    const u32 address = static_cast<u32>(*raw & 0x7FFFFFFFu);
    if (address == 0) break;  // null thunk: only the low 31 bits count

    // larp: the IAT slot must lie inside the image.
    const u64 slot = u64{iat_rva} + 8ULL * out.size();
    if (slot + 8 > size_of_image) return err(Errc::Malformed);  // "IAT at {iat_rva:#x} runs outside the image"

    ImportEntry e{};
    e.iat_rva = static_cast<u32>(slot);
    if ((*raw >> 63) != 0) {
      e.symbol = {true, static_cast<u16>(*raw & 0xFFFF), {}};
    } else {
      // hint_name
      const u64 off = static_cast<u32>(address - names_va);  // wrapping_sub
      if (off > names.size()) return err(Errc::Malformed);   // "Invalid PE import thunk address"
      const auto hint = rd<u16>(names, off);
      if (!hint) return err(Errc::Malformed);                // "Missing PE import thunk hint"
      const auto name = str_at(names, off + 2);
      if (!name || name->empty()) return err(Errc::Malformed);  // "Missing PE import thunk name"
      e.symbol = {false, *hint, copy_lossy(arena, *name)};
    }
    out.push_back(e);
  }
  return to_arena(arena, out);
}

Result<void> parse_imports(const ImageInfo& info, View file, Arena& arena, std::vector<ImportModule>& mods) noexcept {
  // DataDirectories::get: present iff index < count and VirtualAddress != 0
  // (the size is ignored, as the Windows loader does).
  const DataDir d = info.dirs[kDirImport];
  if (d.rva == 0) return {};

  // ImportTable::from_sections
  const auto sec = pe_data_containing(info.sections, file, d.rva);
  if (!sec) return err(Errc::Malformed);  // "Invalid import data dir virtual address"
  const View data = sec->data;
  const u32 data_va = sec->va;
  const u64 start = d.rva - data_va;  // < data.size(), so "Invalid PE import descriptor address" cannot occur

  // Names may live in another section: the one holding the first
  // descriptor's name. Errors here are ignored (they resurface below).
  View names = data;
  u32 names_va = data_va;
  if (const auto first = bytes_at(data, start, 20)) {
    if (!all_zero(*first)) {
      if (const auto ns = pe_data_containing(info.sections, file, field<u32>(*first, 12))) {
        names = ns->data;
        names_va = ns->va;
      }
    }
  }

  for (u64 pos = start;; pos += 20) {
    const auto desc = bytes_at(data, pos, 20);
    if (!desc) return err(Errc::Malformed);  // "Missing PE null import descriptor"
    if (all_zero(*desc)) break;              // ImageImportDescriptor::is_null
    const u32 oft = field<u32>(*desc, 0);
    const u32 name_rva = field<u32>(*desc, 12);
    const u32 iat_rva = field<u32>(*desc, 16);
    // Prefer the unbound name table; fall back to the IAT for old linkers.
    const u32 int_rva = oft != 0 ? oft : iat_rva;

    const auto name = str_at(names, static_cast<u32>(name_rva - names_va));
    if (!name) return err(Errc::Malformed);  // "Invalid PE import descriptor name"

    const u64 toff = static_cast<u32>(int_rva - data_va);
    if (toff > data.size()) return err(Errc::Malformed);  // "Invalid PE import thunk table address"
    LARP_TRY_LET(entries, read_entries(data.subspan(static_cast<usize>(toff)), iat_rva, info.size_of_image, names,
                                       names_va, arena));
    mods.push_back({copy_lossy(arena, *name), entries, false});
  }
  return {};
}

Result<void> parse_delay_imports(const ImageInfo& info, View file, Arena& arena,
                                 std::vector<ImportModule>& mods) noexcept {
  const DataDir d = info.dirs[kDirDelayImport];
  if (d.rva == 0) return {};

  const auto sec = pe_data_containing(info.sections, file, d.rva);
  if (!sec) return err(Errc::Malformed);  // "Invalid import data dir virtual address"
  const View data = sec->data;
  const u32 data_va = sec->va;
  const u64 start = d.rva - data_va;  // < data.size()

  // Note: larp-pe does not test IMAGE_DELAYLOAD_RVA_BASED (only object's
  // PeImportIterator does), so VA-based descriptors are parsed as RVAs here.
  for (u64 pos = start;; pos += 32) {
    const auto desc = bytes_at(data, pos, 32);
    if (!desc) return err(Errc::Malformed);  // "Missing PE null delay-load import descriptor"
    if (all_zero(*desc)) break;              // ImageDelayloadDescriptor::is_null
    const u32 name_rva = field<u32>(*desc, 4);
    const u32 iat_rva = field<u32>(*desc, 12);
    const u32 int_rva = field<u32>(*desc, 16);

    const auto name = str_at(data, static_cast<u32>(name_rva - data_va));
    if (!name) return err(Errc::Malformed);  // "Invalid PE import descriptor name"

    const u64 toff = static_cast<u32>(int_rva - data_va);
    if (toff > data.size()) return err(Errc::Malformed);  // "Invalid PE delay load import thunk table address"
    // Thunk errors: "Invalid PE delay load import thunk address" /
    // "Missing PE delay load import thunk hint" / "... thunk name".
    LARP_TRY_LET(entries,
                 read_entries(data.subspan(static_cast<usize>(toff)), iat_rva, info.size_of_image, data, data_va, arena));
    mods.push_back({copy_lossy(arena, *name), entries, true});
  }
  return {};
}

// ---------------------------------------------------------------------------
// Exports (object_pe_export.rs: ExportTable::parse + exports()).
// ---------------------------------------------------------------------------

enum class TargetKind : u8 { Address, ForwardByName, ForwardByOrdinal };

struct RawExport {
  u32 address = 0;
  TargetKind kind = TargetKind::Address;
  View library;       // forwarders
  View forward_name;  // ForwardByName
  u16 forward_ordinal = 0;
  bool has_name = false;
  View name;
};

// parse_ordinal: non-empty decimal digits that fit a u16.
std::optional<u16> parse_forward_ordinal(View digits) noexcept {
  if (digits.empty()) return std::nullopt;
  u32 result = 0;
  for (const u8 c : digits) {
    if (c < '0' || c > '9') return std::nullopt;
    result = result * 10 + static_cast<u32>(c - '0');
    if (result > 0xFFFF) return std::nullopt;  // checked_mul / checked_add
  }
  return static_cast<u16>(result);
}

Result<void> parse_exports(ImageInfo& info, View file, Arena& arena) noexcept {
  const DataDir d = info.dirs[kDirExport];
  if (d.rva == 0) return {};

  // ImageDataDirectory::data
  const auto sec_tail = pe_data_at(info.sections, file, d.rva);
  if (!sec_tail) return err(Errc::Malformed);                // "Invalid data dir virtual address"
  if (d.size > sec_tail->size()) return err(Errc::Malformed);  // "Invalid data dir size"
  const View data = sec_tail->first(d.size);

  // ExportTable::parse
  const auto dir = bytes_at(data, 0, 40);
  if (!dir) return err(Errc::Malformed);  // "Invalid PE export dir size"
  const u32 dll_name_rva = field<u32>(*dir, 12);
  const u32 base = field<u32>(*dir, 16);
  const u32 n_funcs = field<u32>(*dir, 20);
  const u32 n_names = field<u32>(*dir, 24);
  const u32 funcs_rva = field<u32>(*dir, 28);
  const u32 names_rva = field<u32>(*dir, 32);
  const u32 ords_rva = field<u32>(*dir, 36);

  if (base > 0xFFFF) return err(Errc::Malformed);  // "Invalid PE export ordinal base"

  View addresses;
  if (funcs_rva != 0) {
    // Ordinals must fit in a u16.
    if (n_funcs > (0xFFFFu - base) + 1u) return err(Errc::Malformed);  // "Invalid PE export number of functions"
    const auto t = bytes_at(data, static_cast<u32>(funcs_rva - d.rva), 4ULL * n_funcs);
    if (!t) return err(Errc::Malformed);  // "Invalid PE export address table"
    addresses = *t;
  }

  View names;
  View name_ordinals;
  if (names_rva != 0) {
    if (ords_rva == 0) return err(Errc::Malformed);  // "Missing PE export ordinal table"
    const auto n = bytes_at(data, static_cast<u32>(names_rva - d.rva), 4ULL * n_names);
    if (!n) return err(Errc::Malformed);  // "Invalid PE export name pointer table"
    const auto o = bytes_at(data, static_cast<u32>(ords_rva - d.rva), 2ULL * n_names);
    if (!o) return err(Errc::Malformed);  // "Invalid PE export ordinal table"
    names = *n;
    name_ordinals = *o;
  }

  // ExportTable::exports: first every address-table entry...
  const usize n_addr = addresses.size() / 4;
  std::vector<RawExport> raw(n_addr);
  for (usize i = 0; i < n_addr; ++i) {
    RawExport& e = raw[i];
    e.address = field<u32>(addresses, 4ULL * i);
    // target_from_address: an address inside the export data is a forwarder.
    const u64 fo = static_cast<u32>(e.address - d.rva);
    if (fo >= data.size()) continue;  // ExportTarget::Address
    const auto fwd = str_at(data, fo);
    if (!fwd) return err(Errc::Malformed);  // "Invalid PE forwarded export address"
    usize dot = fwd->size();
    while (dot > 0 && (*fwd)[dot - 1] != '.') --dot;
    if (dot == 0) return err(Errc::Malformed);  // "Missing PE forwarded export separator"
    e.library = fwd->first(dot - 1);
    const View rest = fwd->subspan(dot);
    if (!rest.empty() && rest[0] == '#') {
      const auto ord = parse_forward_ordinal(rest.subspan(1));
      if (!ord) return err(Errc::Malformed);  // "Invalid PE forwarded export ordinal"
      e.kind = TargetKind::ForwardByOrdinal;
      e.forward_ordinal = *ord;
    } else if (rest.empty()) {
      return err(Errc::Malformed);  // "Missing PE forwarded export name"
    } else {
      e.kind = TargetKind::ForwardByName;
      e.forward_name = rest;
    }
  }

  // ...then the names (a later name for the same index wins).
  const usize n_named = names.size() / 4;
  for (usize i = 0; i < n_named; ++i) {
    const u32 ptr = field<u32>(names, 4ULL * i);
    const u16 idx = field<u16>(name_ordinals, 2ULL * i);
    const auto name = str_at(data, static_cast<u32>(ptr - d.rva));
    if (!name) return err(Errc::Malformed);          // "Invalid PE export name pointer"
    if (idx >= raw.size()) return err(Errc::Malformed);  // "Invalid PE export ordinal"
    raw[idx].has_name = true;
    raw[idx].name = *name;
  }

  // larp: an address of 0 marks an unused slot (a gap in the ordinals).
  std::vector<Export> kept;
  kept.reserve(raw.size());
  for (usize i = 0; i < raw.size(); ++i) {
    const RawExport& e = raw[i];
    if (e.kind == TargetKind::Address && e.address == 0) continue;
    Export x{};
    x.ordinal = base + static_cast<u32>(i);
    x.rva = e.address;
    if (e.has_name) x.name = copy_lossy(arena, e.name);
    if (e.kind != TargetKind::Address) {
      std::string f = lossy(e.library);
      if (e.kind == TargetKind::ForwardByName) {
        f += '.';
        f += lossy(e.forward_name);
      } else {
        f += ".#";
        f += std::to_string(static_cast<unsigned>(e.forward_ordinal));
      }
      x.forward = arena.copy(std::string_view(f));
    }
    kept.push_back(x);
  }
  info.exports = to_arena(arena, kept);

  // The DLL name is not read by larp-pe: best effort, never an error.
  if (dll_name_rva != 0) {
    if (const auto no = info.rva_to_file_offset(dll_name_rva)) {
      const Reader r(file);
      if (auto s = r.cstr(*no, 512)) info.export_name = arena.copy(*s);
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// TLS (larp_pe_image.rs parse_tls).
// ---------------------------------------------------------------------------

constexpr usize kMaxTlsCallbacks = 1024;

std::optional<u32> va_to_rva(u64 va, u64 image_base) noexcept {
  if (va < image_base) return std::nullopt;
  const u64 rva = va - image_base;
  if (rva > 0xFFFFFFFFULL) return std::nullopt;
  return static_cast<u32>(rva);
}

Result<void> parse_tls(ImageInfo& info, View file, Arena& arena) noexcept {
  const DataDir d = info.dirs[kDirTls];
  if (d.rva == 0) return {};  // the directory size is not consulted

  const auto tls = file_data_at(info.sections, file, d.rva);
  if (!tls) return err(Errc::Malformed);  // "TLS directory outside of sections"
  const auto cb = rd<u64>(*tls, 24);      // TLS64_ADDRESS_OF_CALLBACKS
  if (!cb) return err(Errc::Malformed);   // "truncated TLS directory"

  Tls t{};
  t.directory_rva = d.rva;
  t.raw_start = field<u64>(*tls, 0);
  t.raw_end = field<u64>(*tls, 8);
  t.index_va = field<u64>(*tls, 16);
  t.callbacks_va = *cb;
  // Rust only needs the first 32 bytes; the last two fields read as 0 when
  // the section ends before them.
  t.zero_fill = field<u32>(*tls, 32);
  t.characteristics = field<u32>(*tls, 36);

  if (*cb != 0) {
    const auto array_rva = va_to_rva(*cb, info.image_base);
    if (!array_rva) return err(Errc::Malformed);  // "VA 0x{va:x} is outside the image"
    const auto array = file_data_at(info.sections, file, *array_rva);
    if (!array) return err(Errc::Malformed);      // "TLS callback array outside of sections"
    std::vector<u64> cbs;
    const usize slots = std::min<usize>(array->size() / 8, kMaxTlsCallbacks);
    for (usize i = 0; i < slots; ++i) {
      const u64 va = field<u64>(*array, 8ULL * i);
      if (va == 0) break;
      const auto rva = va_to_rva(va, info.image_base);
      if (!rva) return err(Errc::Malformed);  // "VA 0x{va:x} is outside the image"
      // Header values are untrusted: the callback RVA must lie inside the
      // image, not merely be convertible from a VA.
      if (*rva >= info.size_of_image) return err(Errc::Malformed);  // "TLS callback RVA {rva:#x} is outside the image"
      cbs.push_back(va);
    }
    t.callback_vas = to_arena(arena, cbs);
  }
  info.tls = t;
  return {};
}

// ---------------------------------------------------------------------------
// CodeView (object_pe_file.rs PeFile::pdb_info). Errors are fatal, as the
// Rust caller propagates them with `?`.
// ---------------------------------------------------------------------------

Result<void> parse_codeview(ImageInfo& info, View file, Arena& arena) noexcept {
  const DataDir d = info.dirs[kDirDebug];
  if (d.rva == 0) return {};

  const auto sec_tail = pe_data_at(info.sections, file, d.rva);
  if (!sec_tail) return err(Errc::Malformed);                  // "Invalid data dir virtual address"
  if (d.size > sec_tail->size()) return err(Errc::Malformed);  // "Invalid data dir size"
  const View dirs = sec_tail->first(d.size);
  if (dirs.size() % 28 != 0) return err(Errc::Malformed);      // "Invalid PE debug dir size"

  for (usize i = 0; i < dirs.size() / 28; ++i) {
    const u64 e = 28ULL * i;
    if (field<u32>(dirs, e + 12) != 2 /* IMAGE_DEBUG_TYPE_CODEVIEW */) continue;
    const u32 size_of_data = field<u32>(dirs, e + 16);
    const u32 pointer_to_raw_data = field<u32>(dirs, e + 24);

    const auto rec = bytes_at(file, pointer_to_raw_data, size_of_data);
    if (!rec) return err(Errc::Malformed);  // "Invalid CodeView Info address"
    const auto sig = rd<u32>(*rec, 0);
    if (!sig) return err(Errc::Malformed);  // "Invalid CodeView signature"
    if (*sig != 0x53445352u /* 'RSDS' */) continue;
    const auto guid = bytes_at(*rec, 4, 16);
    if (!guid) return err(Errc::Malformed);  // "Invalid CodeView GUID"
    const auto age = rd<u32>(*rec, 20);
    if (!age) return err(Errc::Malformed);   // "Invalid CodeView Age"
    const auto path = str_at(*rec, 24);
    if (!path) return err(Errc::Malformed);  // "Invalid CodeView file path"

    CodeView cv{};
    std::memcpy(cv.guid.data(), guid->data(), cv.guid.size());
    cv.age = *age;
    cv.pdb = copy_lossy(arena, *path);
    info.codeview = cv;
    return {};
  }
  return {};
}

}  // namespace

// Exactly larp-pe's rule (image.rs): the first section whose file-backed
// part holds `rva`. Headers are not mapped by it, and a section whose
// zero-fill part holds the RVA does not stop the search.
std::optional<u32> ImageInfo::rva_to_file_offset(u32 rva) const noexcept {
  for (const Section& s : sections) {
    if (rva < s.rva) continue;
    const u32 delta = rva - s.rva;
    // Raw data may be padded past the virtual size; that padding is not
    // part of the section in memory.
    const u32 backed = s.virtual_size == 0 ? s.file_size : (s.virtual_size < s.file_size ? s.virtual_size : s.file_size);
    if (delta >= backed) continue;
    if (s.file_offset > 0xFFFFFFFFu - delta) continue;  // offset near 4 GiB: overflow
    return s.file_offset + delta;
  }
  return std::nullopt;
}

const Section* ImageInfo::section_of(u32 rva) const noexcept {
  for (const Section& s : sections) {
    const u32 span = s.virtual_size ? s.virtual_size : s.file_size;
    if (rva >= s.rva && rva - s.rva < span) return &s;
  }
  return nullptr;
}

usize ImageInfo::import_count() const noexcept {
  usize n = 0;
  for (const ImportModule& m : imports) n += m.entries.size();
  return n;
}

Result<ImageInfo> ImageInfo::parse(std::span<const u8> file, Arena& arena) noexcept {
  // 1. object::FileKind::parse, then larp's `kind != FileKind::Pe64`.
  LARP_TRY(require_pe64_kind(file));

  // 2. PeFile64::parse.
  // ImageDosHeader::parse
  const auto dos = bytes_at(file, 0, 64);
  if (!dos) return err(Errc::Malformed);                          // "Invalid DOS header size or alignment"
  if (field<u16>(*dos, 0) != 0x5A4D) return err(Errc::Malformed);  // "Invalid DOS magic"
  const u64 lfanew = field<u32>(*dos, 0x3C);

  // ImageNtHeaders64::parse: signature + file header + optional header
  // (without the data directories) = 4 + 20 + 112 bytes.
  const auto nt = bytes_at(file, lfanew, 136);
  if (!nt) return err(Errc::Malformed);                                // "Invalid PE headers offset or size"
  if (field<u32>(*nt, 0) != 0x00004550u) return err(Errc::Malformed);  // "Invalid PE magic"
  if (field<u16>(*nt, 24) != 0x20B) return err(Errc::Malformed);       // "Invalid PE optional header magic"

  const u16 machine = field<u16>(*nt, 4);
  const u16 nsec = field<u16>(*nt, 6);
  const u16 opt_size = field<u16>(*nt, 20);
  const u16 chars = field<u16>(*nt, 22);
  const u32 ndirs = field<u32>(*nt, 24 + 108);

  if (opt_size < 112) return err(Errc::Malformed);  // "PE optional header size is too small"
  const u64 opt_rest_off = lfanew + 136;
  const u64 opt_rest_size = u64{opt_size} - 112;
  const auto opt_rest = bytes_at(file, opt_rest_off, opt_rest_size);
  if (!opt_rest) return err(Errc::Malformed);  // "Invalid PE optional header size"
  // DataDirectories::parse: all `ndirs` entries (not just 16) must fit.
  if (8ULL * ndirs > opt_rest->size()) return err(Errc::Malformed);  // "Invalid PE number of RVA and sizes"

  // SectionTable::parse: no limit on the count, only on the bounds.
  const auto sec_table = bytes_at(file, opt_rest_off + opt_rest_size, 40ULL * nsec);
  if (!sec_table) return err(Errc::Malformed);  // "Invalid COFF/PE section headers"
  // (A corrupt COFF symbol table is ignored by PeFile::parse.)

  // 3. larp: machine check.
  if (machine != kMachineAmd64) return err(Errc::Unsupported);  // "machine 0x{machine:04x} is not AMD64"

  ImageInfo info;
  info.machine = machine;
  info.characteristics = chars;
  info.entry_rva = field<u32>(*nt, 24 + 16);
  info.image_base = field<u64>(*nt, 24 + 24);
  info.section_alignment = field<u32>(*nt, 24 + 32);
  info.file_alignment = field<u32>(*nt, 24 + 36);
  info.size_of_image = field<u32>(*nt, 24 + 56);
  info.size_of_headers = field<u32>(*nt, 24 + 60);
  info.subsystem = field<u16>(*nt, 24 + 68);
  info.dll_characteristics = field<u16>(*nt, 24 + 70);
  info.stack_reserve = field<u64>(*nt, 24 + 72);
  info.stack_commit = field<u64>(*nt, 24 + 80);

  // Entries past `ndirs` stay {0, 0}; DataDirectories::get(i) is then
  // equivalent to `dirs[i].rva != 0`.
  const u32 nd = ndirs < 16 ? ndirs : 16;
  for (u32 i = 0; i < nd; ++i) {
    info.dirs[i] = {field<u32>(*opt_rest, 8ULL * i), field<u32>(*opt_rest, 8ULL * i + 4)};
  }

  // 4. Sections. Raw bounds are checked when the data is read, not here; the
  // mapped extent is checked against SizeOfImage below.
  std::vector<Section> secs;
  secs.reserve(nsec);
  for (u32 i = 0; i < nsec; ++i) {
    const auto sh = bytes_at(*sec_table, 40ULL * i, 40);
    if (!sh) return err(Errc::Malformed);  // unreachable: the table bounds were checked above
    usize len = 0;
    while (len < 8 && (*sh)[len] != 0) ++len;  // raw_name(): up to the first NUL
    Section s{};
    s.name = copy_lossy(arena, sh->first(len));
    s.virtual_size = field<u32>(*sh, 8);
    s.rva = field<u32>(*sh, 12);
    s.file_size = field<u32>(*sh, 16);
    s.file_offset = field<u32>(*sh, 20);
    s.characteristics = field<u32>(*sh, 36);
    secs.push_back(s);
  }
  // validate_section_ranges: as rva_to_file_offset, raw padding beyond a
  // nonzero VirtualSize is not mapped, while a zero VirtualSize falls back to
  // SizeOfRawData.
  for (const Section& s : secs) {
    const u32 mapped = s.virtual_size == 0 ? s.file_size : s.virtual_size;
    const u64 end = u64{s.rva} + mapped;
    if (end > 0xFFFFFFFFULL) return err(Errc::Malformed);    // "section {} RVA range ... overflows"
    if (end > info.size_of_image) return err(Errc::Malformed);  // "section {} RVA range ... exceeds SizeOfImage"
  }
  info.sections = to_arena(arena, secs);

  // 5. Imports, delay imports, exports, TLS, CodeView: in the Rust order.
  std::vector<ImportModule> mods;
  LARP_TRY(parse_imports(info, file, arena, mods));
  LARP_TRY(parse_delay_imports(info, file, arena, mods));
  info.imports = to_arena(arena, mods);
  LARP_TRY(parse_exports(info, file, arena));
  LARP_TRY(parse_tls(info, file, arena));
  LARP_TRY(parse_codeview(info, file, arena));
  return info;
}

Result<std::span<const Reloc>> relocations(const ImageInfo& info, std::span<const u8> file, Arena& arena) noexcept {
  const Reader r(file);
  const DataDir d = info.dirs[kDirBaseReloc];
  if (!d.rva || !d.size) return std::span<const Reloc>{};
  LARP_TRY_LET(off, file_off(info, d.rva));
  std::vector<Reloc> out;
  u64 at = 0;
  while (at + 8 <= d.size) {
    LARP_TRY_LET(page, r.at<u32>(off + at));
    LARP_TRY_LET(block, r.at<u32>(off + at + 4));
    if (block < 8 || block > d.size - at) return err(Errc::Malformed);
    for (u32 i = 0; i < (block - 8) / 2; ++i) {
      LARP_TRY_LET(e, r.at<u16>(off + at + 8 + 2ULL * i));
      const u8 type = static_cast<u8>(e >> 12);
      if (type == 0) continue;  // IMAGE_REL_BASED_ABSOLUTE: padding
      out.push_back({page + (e & 0xFFF), type});
    }
    at += block;
  }
  return to_arena(arena, out);
}

}  // namespace larp::pe

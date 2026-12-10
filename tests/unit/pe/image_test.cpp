#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "check.h"
#include "larp/pe/image.h"

using namespace larp;

namespace {
std::vector<u8> read_file(const char* path) {
  std::vector<u8> out;
  if (FILE* f = std::fopen(path, "rb")) {
    std::fseek(f, 0, SEEK_END);
    out.resize(static_cast<usize>(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(out.data(), 1, out.size(), f) != out.size()) out.clear();
    std::fclose(f);
  }
  return out;
}
const char* kKernel32 = "C:/Windows/System32/kernel32.dll";
}  // namespace

TEST(pe_kernel32_exports_imports) {
  const auto file = read_file(kKernel32);
  REQUIRE(!file.empty());
  Arena a;
  auto info = pe::ImageInfo::parse(file, a);
  REQUIRE(info.has_value());
  CHECK(info->machine == pe::kMachineAmd64);
  CHECK(info->is_dll());
  CHECK(info->export_name == "KERNEL32.dll");
  CHECK(info->exports.size() > 1000);
  bool create_file = false, forwarder = false;
  for (const auto& e : info->exports) {
    if (e.name == "CreateFileW") create_file = true;
    if (!e.forward.empty() && e.forward.find('.') != std::string_view::npos) forwarder = true;
  }
  CHECK(create_file);
  CHECK(forwarder);  // e.g. AcquireSRWLockExclusive -> NTDLL.RtlAcquireSRWLockExclusive
  CHECK(info->imports.size() > 0);
  CHECK(info->import_count() > 0);
  CHECK(!info->sections.empty() && info->sections[0].name == ".text");
  CHECK(info->codeview.has_value() && info->codeview->pdb.find("kernel32") != std::string_view::npos);
  auto rel = pe::relocations(*info, file, a);
  REQUIRE(rel.has_value());
  CHECK(!rel->empty());
  for (const auto& r : *rel) CHECK(r.type == 10 /* DIR64 */);
}

TEST(pe_rejects_non_pe) {
  Arena a;
  std::vector<u8> junk(4096, 0x41);
  // Error classes follow larp-pe: object errors are Malformed, wrong kinds Unsupported.
  CHECK(!pe::ImageInfo::parse(junk, a).has_value());
  CHECK(!pe::ImageInfo::parse({}, a).has_value());
}

// Every prefix and thousands of random corruptions: an Error or a parse,
// never a crash or an out-of-bounds read (run under ASan in CI).
TEST(pe_truncation_and_corruption_are_errors) {
  const auto file = read_file(kKernel32);
  REQUIRE(!file.empty());
  Arena a;
  for (usize n = 0; n < 4096 && n < file.size(); n += 7) {
    (void)pe::ImageInfo::parse(std::span<const u8>(file).first(n), a);
    a.reset();
  }
  for (usize n = 4096; n < file.size(); n += file.size() / 64) {
    (void)pe::ImageInfo::parse(std::span<const u8>(file).first(n), a);
    a.reset();
  }
  std::mt19937_64 rng(1181);
  std::vector<u8> m = file;
  for (int round = 0; round < 300; ++round) {
    m = file;
    for (int k = 0; k < 8; ++k) {
      // Bias corruptions to the headers and directories, where parsing lives.
      const usize at = (rng() % 3 == 0) ? rng() % m.size() : rng() % 4096;
      m[at] = static_cast<u8>(rng());
    }
    auto r = pe::ImageInfo::parse(m, a);
    if (r) (void)pe::relocations(*r, m, a);
    a.reset();
  }
  CHECK(true);
}

// larp-pe image.rs tests at 06c7b857: section extents and TLS callbacks are
// checked against SizeOfImage.
namespace {
constexpr u64 kImageBase = 0x140'000'000;
constexpr usize kSectionHeader = 0x188, kOptionalHeader = 0x98, kTlsDirectory = kOptionalHeader + 112 + 9 * 8;

template <class T>
void put(std::vector<u8>& d, usize at, T v) {
  std::memcpy(d.data() + at, &v, sizeof v);
}

// A minimal PE32+ whose TLS directory's callback array has `first_callback_va`
// in its first slot, followed by a null terminator.
std::vector<u8> pe_with_tls_callback(u64 first_callback_va) {
  std::vector<u8> d(0x400, 0);
  d[0] = 'M';
  d[1] = 'Z';
  put<u32>(d, 0x3C, 0x80);
  std::memcpy(d.data() + 0x80, "PE\0\0", 4);
  put<u16>(d, 0x84, pe::kMachineAmd64);
  put<u16>(d, 0x86, 1);    // NumberOfSections
  put<u16>(d, 0x94, 240);  // SizeOfOptionalHeader
  const usize opt = kOptionalHeader;
  put<u16>(d, opt, 0x20B);
  put<u32>(d, opt + 16, 0x1000);  // entry point
  put<u64>(d, opt + 24, kImageBase);
  put<u32>(d, opt + 32, 0x1000);  // SectionAlignment
  put<u32>(d, opt + 36, 0x200);   // FileAlignment
  put<u32>(d, opt + 56, 0x2000);  // SizeOfImage
  put<u32>(d, opt + 60, 0x200);   // SizeOfHeaders
  put<u16>(d, opt + 68, 3);       // Subsystem
  put<u32>(d, opt + 108, 16);     // NumberOfRvaAndSizes
  put<u32>(d, kTlsDirectory, 0x1000);
  put<u32>(d, kTlsDirectory + 4, 0x28);
  std::memcpy(d.data() + kSectionHeader, ".tls", 4);
  put<u32>(d, kSectionHeader + 8, 0x1000);   // VirtualSize
  put<u32>(d, kSectionHeader + 12, 0x1000);  // VirtualAddress
  put<u32>(d, kSectionHeader + 16, 0x200);   // SizeOfRawData
  put<u32>(d, kSectionHeader + 20, 0x200);   // PointerToRawData
  put<u64>(d, 0x200 + 24, kImageBase + 0x1100);  // AddressOfCallbacks: file offset 0x300
  put<u64>(d, 0x300, first_callback_va);
  return d;
}
}  // namespace

TEST(pe_tls_callback_rva_outside_image_is_rejected) {
  Arena a;
  const auto r = pe::ImageInfo::parse(pe_with_tls_callback(kImageBase + 0xF000'0000ULL), a);
  REQUIRE(!r.has_value());
  CHECK(r.error().code == Errc::Malformed);
}

TEST(pe_tls_callback_rva_inside_image_parses) {
  Arena a;
  const auto d = pe_with_tls_callback(kImageBase + 0x1200);
  const auto r = pe::ImageInfo::parse(d, a);
  REQUIRE(r.has_value());
  REQUIRE(r->tls.has_value());
  REQUIRE(r->tls->callback_vas.size() == 1);
  CHECK(r->tls->callback_vas[0] == kImageBase + 0x1200);
}

// Upstream #5386: a section whose VirtualSize is 0 is mapped over its
// SizeOfRawData, so a TLS directory in one is found.
TEST(pe_tls_in_a_section_with_virtual_size_zero_parses) {
  Arena a;
  auto d = pe_with_tls_callback(kImageBase + 0x1200);
  put<u32>(d, kSectionHeader + 8, 0);  // VirtualSize
  const auto r = pe::ImageInfo::parse(d, a);
  REQUIRE(r.has_value());
  REQUIRE(r->tls.has_value());
  REQUIRE(r->tls->callback_vas.size() == 1);
  CHECK(r->tls->callback_vas[0] == kImageBase + 0x1200);
}

TEST(pe_section_extent_past_image_is_rejected) {
  Arena a;
  // Virtual extent one byte past SizeOfImage.
  auto d = pe_with_tls_callback(kImageBase + 0x1200);
  put<u32>(d, kSectionHeader + 8, 0x1001);
  auto r = pe::ImageInfo::parse(d, a);
  REQUIRE(!r.has_value());
  CHECK(r.error().code == Errc::Malformed);

  // A zero VirtualSize uses the raw extent.
  d = pe_with_tls_callback(0);
  put<u32>(d, kSectionHeader + 8, 0);
  put<u32>(d, kSectionHeader + 12, 0x1fff);
  put<u64>(d, kTlsDirectory, 0);
  r = pe::ImageInfo::parse(d, a);
  REQUIRE(!r.has_value());
  CHECK(r.error().code == Errc::Malformed);

  // RVA + size overflows 32 bits.
  d = pe_with_tls_callback(0);
  put<u32>(d, kSectionHeader + 8, 0x20);
  put<u32>(d, kSectionHeader + 12, 0xFFFF'FFFFu - 0x0F);
  put<u64>(d, kTlsDirectory, 0);
  r = pe::ImageInfo::parse(d, a);
  REQUIRE(!r.has_value());
  CHECK(r.error().code == Errc::Malformed);
}

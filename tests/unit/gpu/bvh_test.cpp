// bvh.rs: its own tests of the packed index buffer's length; the length read
// from memory; structure views; the builder's calls forwarded to rt or the
// DLL; the memory functions; the title's arena.
#include <array>
#include <cstring>
#include <vector>

#include "check.h"
#include "larp/gpu/bvh.h"

using namespace larp;
namespace bv = larp::gpu::bvh;
namespace ds = larp::gpu::descriptor;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

// A 16-byte block record: `x` and `y` as the loaders read them.
void record(std::vector<u8>& out, u32 x, u32 y) {
  u8 r[16]{};
  std::memcpy(r, &x, 4);
  std::memcpy(r + 4, &y, 4);
  out.insert(out.end(), r, r + 16);
}

// host::read_into over this process's memory, refusing below 0x10000.
bool read_plain(u64 at, std::span<u8> into) {
  if (at < 0x10000) return false;
  std::memcpy(into.data(), reinterpret_cast<const void*>(static_cast<uptr>(at)), into.size());
  return true;
}

struct Seen {
  int prebuilt = 0, built = 0, rehydrated = 0, copied = 0, console = 0;
  usize list = 0;
  u32 count = 0;
  u64 dest = 0, source = 0, freed = 0;
} g_seen;

u64 title_block(u64 size) { return 0x7000'0000 + size; }

// The title's arena: an object whose first qword is its vtable.
struct Arena {
  const u64* vtable;
};
u64 arena_size(u64 self, u64 at) { return self != 0 && at == 0x5000 ? 0x300 : 0; }
u8 arena_owns(u64 self, u64 at) { return self != 0 && at >= 0x5000 && at < 0x9000 ? 1 : 0; }

}  // namespace

TEST(gpu_bvh_packed_indices_len_preserved_within_old_cap) {
  const u32 blocks = 100, d1 = 50;
  std::vector<u8> records;
  for (u32 i = 0; i < blocks; ++i) record(records, 0, i == 30 ? 0x1234 : 0);
  const u64 expected = 12 + 16 * u64{blocks} + 4 * u64{d1} + 2 * 0x1234 + 256 + 4;
  CK(bv::detail::packed_indices_len(blocks, d1, records) == expected);
}

TEST(gpu_bvh_packed_indices_len_scans_past_4096_records) {
  const u32 blocks = 5000, d1 = 10000;
  std::vector<u8> records;
  for (u32 i = 0; i < blocks; ++i) record(records, 0, i == 4500 ? 0xFFFF : 0);
  const u64 expected = 12 + 16 * u64{blocks} + 4 * u64{d1} + 2 * 0xFFFF + 256 + 4;
  CK(expected == 251342);
  CK(bv::detail::packed_indices_len(blocks, d1, records) == expected);
}

TEST(gpu_bvh_packed_indices_from_memory) {
  bv::detail::reset();
  // Bit 14 of x is bit 16 of the placement; no records: the maximum.
  std::vector<u8> one;
  record(one, 1u << 14, 0x10);
  CK(bv::detail::packed_indices_len(1, 2, one) == 12 + 16 + 8 + 2 * 0x1'0010 + 260);
  CK(bv::detail::packed_indices_len(0, 3, {}) == 12 + 12 + 2 * 0x1FFFF + 260);
  // Read: a header (3 records, 7 triangles), its records.
  std::vector<u8> buffer(12);
  const u32 d0 = 3 | 0xABC0'0000, d1 = 7;
  std::memcpy(buffer.data(), &d0, 4);
  std::memcpy(buffer.data() + 4, &d1, 4);
  record(buffer, 0, 5);
  record(buffer, 0, 0x40);
  record(buffer, 0, 9);
  const u64 at = reinterpret_cast<u64>(buffer.data());
  CK(bv::packed_indices(at) == 0);  // no reader: unreadable
  bv::set_bvh_hooks(bv::BvhHooks{.host_read_into = read_plain});
  CK(bv::packed_indices(at) == 12 + 48 + 28 + 2 * 0x40 + 260);
  CK(bv::packed_indices(0x100) == 0);
  // A piece's address read from its system copy.
  static u64 copy_at = 0;
  copy_at = at;
  bv::set_bvh_hooks(bv::BvhHooks{.host_read_into = read_plain, .pieces_readable = [](u64, u64) { return copy_at; }});
  CK(bv::packed_indices(0x200) == 12 + 48 + 28 + 2 * 0x40 + 260);
  bv::set_bvh_hooks({});
}

TEST(gpu_bvh_structure_views_only_when_hooked) {
  bv::detail::reset();
  std::array<u32, 10> d{};
  d[1] = 11;
  d[4] = 0x1000;
  d[5] = 0x2;
  const ds::View view = ds::Shader{0, d};
  CK(!bv::structure_view(view));
  bv::now_hooked(0);
  CK(bv::hooked() && bv::structure_view(view) == std::optional<u64>(0x2'0000'1000));
  auto other = d;
  other[1] = 1;
  CK(!bv::structure_view(ds::View(ds::Shader{0, other})) && !bv::structure_view(ds::View(ds::Shader{0, std::nullopt})));
  auto zero = d;
  zero[4] = zero[5] = 0;
  CK(!bv::structure_view(ds::View(ds::Shader{0, zero})) && !bv::structure_view(ds::View(ds::Constant{})));
  bv::detail::reset();
}

TEST(gpu_bvh_the_builder_calls_and_memory) {
  bv::detail::reset();
  g_seen = {};
  // Without host ray tracing: the DLL's prebuild; the title's memory.
  using Console = void (*)(usize, const u8*, const u8*, u8*);
  const Console console = [](usize, const u8*, const u8*, u8* info) {
    ++g_seen.console;
    const u64 sizes[3] = {1, 2, 3};
    std::memcpy(info, sizes, 24);
  };
  bv::now_hooked(reinterpret_cast<uptr>(console));
  u64 info[3]{};
  bv::prebuild(0, nullptr, nullptr, reinterpret_cast<u8*>(info));
  CK(g_seen.console == 1 && info[2] == 3);
  CK(bv::structure_block(0x100, title_block) == 0x7000'0100 && bv::structure_freed(0x7000'0100));
  CK(bv::rehydrate(0, 1, 1, nullptr, nullptr) == 0);
  // With it: rt's answers.
  bv::set_bvh_hooks(bv::BvhHooks{
      .rt_prebuild = [](u64, u64) { return std::optional<std::array<u64, 3>>(std::array<u64, 3>{10, 20, 30}); },
      .rt_built = [](usize list, u32 count, const u8*) { ++g_seen.built, g_seen.list = list, g_seen.count = count; },
      .rt_rehydrated = [](usize, u32, const u8*, const u64*) { ++g_seen.rehydrated; },
      .rt_copied = [](usize, u64 dest, u64 source, u32) { ++g_seen.copied, g_seen.dest = dest, g_seen.source = source; },
      .rt_block = [](u64 size, u64 (*title)(u64)) { return size == 1 ? title(size) : 0xC000'0000 + size; },
      .rt_freed = [](u64 at) { return g_seen.freed = at, at == 1; },
  });
  bv::prebuild(0, nullptr, nullptr, reinterpret_cast<u8*>(info));
  CK(g_seen.console == 1 && info[0] == 10 && info[2] == 30);
  bv::prebuild(0, nullptr, nullptr, nullptr);  // no out-parameter: nothing written
  bv::build(0, 77, 3, nullptr);
  CK(g_seen.built == 1 && g_seen.list == 77 && g_seen.count == 3);
  CK(bv::rehydrate(0, 77, 1, nullptr, nullptr) == 0 && g_seen.rehydrated == 1);
  bv::copy(0, 77, 0xD, 0x5, 1);
  CK(g_seen.copied == 1 && g_seen.dest == 0xD && g_seen.source == 0x5);
  CK(bv::structure_block(0x40, title_block) == 0xC000'0040 && bv::structure_block(1, title_block) == 0x7000'0001);
  CK(!bv::structure_freed(0x99) && g_seen.freed == 0x99 && bv::structure_freed(1));
  bv::set_bvh_hooks({});
  bv::detail::reset();
}

TEST(gpu_bvh_the_titles_arena) {
  bv::detail::reset();
  bv::set_bvh_hooks(bv::BvhHooks{.host_read_into = read_plain});
  // Not known, or none made yet.
  CK(bv::handed_out(0x5000) == 0 && !bv::in_arena(0x5000));
  static std::array<u64, 0xC8 / 8 + 1> vtable{};
  vtable[0x48 / 8] = reinterpret_cast<u64>(&arena_size);
  vtable[0xC0 / 8] = reinterpret_cast<u64>(&arena_owns);
  static Arena arena{vtable.data()};
  static u64 global = 0;
  bv::arena_at(reinterpret_cast<uptr>(&global), std::nullopt);
  CK(bv::handed_out(0x5000) == 0 && !bv::in_arena(0x5000));
  global = reinterpret_cast<u64>(&arena);
  CK(bv::handed_out(0x5000) == 0x300 && bv::handed_out(0x5100) == 0);
  CK(bv::in_arena(0x8FFF) && !bv::in_arena(0x9000));
  // An entry that is null: none.
  vtable[0xC0 / 8] = 0;
  CK(!bv::in_arena(0x5000) && bv::handed_out(0x5000) == 0x300);
  bv::set_bvh_hooks({});
  bv::detail::reset();
}

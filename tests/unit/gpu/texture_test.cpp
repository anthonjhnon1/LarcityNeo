// texture.rs (in part): committed memory by the kernel's pages, textures the
// host wrote kept by address for the views placed in their memory, and the
// hooks install() fills.
#include <windows.h>

#include "check.h"
#include "larp/gpu/list.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/texture.h"

using namespace larp;
namespace tx = larp::gpu::texture;

#define CK(...) CHECK((__VA_ARGS__))

TEST(gpu_texture_committed_pages) {
  // Four pages reserved, the first two committed, the third no access.
  constexpr usize kPage = 4096;
  u8* const base = static_cast<u8*>(VirtualAlloc(nullptr, 4 * kPage, MEM_RESERVE, PAGE_NOACCESS));
  REQUIRE(base != nullptr);
  REQUIRE(VirtualAlloc(base, 2 * kPage, MEM_COMMIT, PAGE_READWRITE) != nullptr);
  REQUIRE(VirtualAlloc(base + 2 * kPage, kPage, MEM_COMMIT, PAGE_NOACCESS) != nullptr);
  base[0] = 1;  // the first page in the working set; the second never touched
  CK(tx::committed(base, 0) && tx::committed(base + 4 * kPage, 0));
  CK(tx::committed(base, 2 * kPage) && tx::committed(base + kPage - 1, 2));
  CK(!tx::committed(base, 2 * kPage + 1) && !tx::committed(base + 2 * kPage, 1) && !tx::committed(base + 3 * kPage, 8));
  CK(tx::detail::readable(reinterpret_cast<uptr>(base), 4 * kPage, false) == std::pair<usize, usize>(2, 4));
  CK(tx::detail::readable(reinterpret_cast<uptr>(base) + 10, 4 * kPage, true) == std::pair<usize, usize>(2, 5));
  // Past 256 pages: asked in batches.
  std::vector<u8> big(300 * kPage, 7);
  CK(tx::committed(big.data(), big.size()));
  VirtualFree(base, 0, MEM_RELEASE);
}

TEST(gpu_texture_views_placed_in_host_written_memory) {
  tx::detail::reset();
  tx::detail::keep(0x10'0000, {0x4000, 256, 64, 0x10001, 28, 0xA1});
  tx::detail::keep(0x20'0000, {0x100, 8, 8, 1, 87, 0xB2});
  CK(!tx::detail::holding(0xF'FFFF) && !tx::detail::holding(0x10'4000) && !tx::detail::holding(0x20'0100));
  const auto hit = tx::detail::holding(0x10'3FFF);
  REQUIRE(hit.has_value());
  CK(hit->first == 0x10'0000 && hit->second.width == 256 && hit->second.resource == 0xA1);
  // Said for a view inside, not for one outside.
  gpu::resource::Words desc{};
  desc[4] = 32;
  tx::placed_in_host_written(0x9'0000, desc);
  CK(tx::detail::said() == 0);
  tx::placed_in_host_written(0x10'1000, desc);
  tx::placed_in_host_written(0x20'0000, desc);
  CK(tx::detail::said() == 2);
  // A released texture's memory forgotten; the other kept.
  tx::forget(0xA1);
  CK(!tx::detail::holding(0x10'1000) && tx::detail::holding(0x20'0000));
  tx::detail::reset();
}

TEST(gpu_texture_install_fills_the_callers_hooks) {
  const auto list_before = gpu::list::list_hooks();
  const auto resource_before = gpu::resource::resource_hooks();
  tx::install();
  const auto l = gpu::list::list_hooks();
  const auto& r = gpu::resource::resource_hooks();
  REQUIRE(l.texture_committed != nullptr && l.texture_host_written != nullptr && r.texture_forget != nullptr &&
          r.texture_placed_in_host_written != nullptr);
  u8 byte = 0;
  CK(l.texture_committed(&byte, 1));
  tx::detail::keep(0x30'0000, {0x10, 1, 1, 1, 1, 0xC3});
  r.texture_forget(0xC3);
  CK(!tx::detail::holding(0x30'0000));
  gpu::list::set_list_hooks(list_before);
  gpu::resource::set_resource_hooks(resource_before);
  tx::detail::reset();
}

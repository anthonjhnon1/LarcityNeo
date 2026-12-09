// formatviews.rs: the pair table, the formats a host texture is made
// castable to, the counts through the hooks it fills, and the host's answer
// asked of a WARP device.
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "check.h"
#include "larp/gpu/descriptor_host.h"
#include "larp/gpu/formats.h"
#include "larp/gpu/formatviews.h"
#include "larp/gpu/present_hooks.h"
#include "larp/gpu/resource.h"

using namespace larp;
namespace fv = larp::gpu::formatviews;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

ID3D12Device* g_device = nullptr;
ID3D12Device* host_device() { return g_device; }
ID3D12Device* no_device() { return nullptr; }

bool make_device() {
  if (g_device != nullptr) return true;
  const HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (module == nullptr) return false;
  using Create = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  const auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(module, "D3D12CreateDevice")));
  if (create == nullptr) return false;
  return SUCCEEDED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_device))) &&
         g_device != nullptr;
}

constexpr u32 kUnordered = 0x4, kDepth = 0x2, kRender = 0x1;

}  // namespace

TEST(gpu_formatviews_pairs_and_casts) {
  CK(fv::pair(42, 67) && !fv::pair(67, 42) && !fv::pair(42, 42) && !fv::pair(0, 0));
  // A texture shaders write, R32_UINT, one sample: castable to R9G9B9E5.
  CK((fv::casts_for(42, kUnordered, 1, {}) == std::vector<u32>{67}));
  CK((fv::casts_for(42, kUnordered | kRender, 0, {}) == std::vector<u32>{67}));
  // Not written by shaders, a depth texture, more samples, another format:
  // nothing of the table.
  CK(fv::casts_for(42, kRender, 1, {}).empty() && fv::casts_for(42, kUnordered | kDepth, 1, {}).empty());
  CK(fv::casts_for(42, kUnordered, 4, {}).empty() && fv::casts_for(41, kUnordered, 1, {}).empty());
  // The title's list in the host's formats: none of 0, the texture's own, or
  // twice; after the table's.
  std::vector<u32> title;
  for (u32 f = 1; f < 120 && title.size() < 6; ++f)
    if (gpu::formats::pc_format(f) != 0 && gpu::formats::pc_format(f) != 42 && gpu::formats::pc_format(f) != 67)
      title.push_back(f);
  REQUIRE(title.size() == 6);
  std::vector<u32> want{67};
  for (const u32 t : title) {
    const u32 pc = gpu::formats::pc_format(t);
    if (std::find(want.begin(), want.end(), pc) == want.end()) want.push_back(pc);
  }
  std::vector<u32> listed = title;
  listed.push_back(title[0]);
  listed.push_back(0);
  CK(fv::casts_for(42, kUnordered, 1, listed) == want);
  want.erase(want.begin());
  CK(fv::casts_for(42, kRender, 1, listed) == want);
}

TEST(gpu_formatviews_counts_through_the_hooks_it_fills) {
  fv::detail::reset();
  const auto resource_before = gpu::resource::resource_hooks();
  const auto host_before = gpu::descriptor::host::host_hooks();
  fv::install();
  const auto& r = gpu::resource::resource_hooks();
  const auto& h = gpu::descriptor::host::host_hooks();
  REQUIRE(r.formatviews_pair && r.formatviews_casts_for && r.formatviews_casting && r.formatviews_add &&
          r.formatviews_sub && h.formatviews_add);
  CK(r.formatviews_pair(42, 67) && !r.formatviews_pair(42, 1));
  CK((r.formatviews_casts_for(42, kUnordered, 1, {}) == std::vector<u32>{67}));
  r.formatviews_add(gpu::resource::CastCount::Made, 2);
  r.formatviews_add(gpu::resource::CastCount::AliveBytes, 4096);
  r.formatviews_sub(gpu::resource::CastCount::AliveBytes, 1024);
  r.formatviews_add(gpu::resource::CastCount::TitleLists, 1);
  h.formatviews_add(gpu::descriptor::host::FormatCount::Views, 3);
  h.formatviews_add(gpu::descriptor::host::FormatCount::LeftNotCastable, 1);
  CK(fv::count(fv::N::Made) == 2 && fv::count(fv::N::AliveBytes) == 3072 && fv::count(fv::N::TitleLists) == 1);
  CK(fv::count(fv::N::Views) == 3 && fv::count(fv::N::LeftNotCastable) == 1 && fv::count(fv::N::Alive) == 0 &&
     fv::count(fv::N::OtherFamily) == 0);
  gpu::resource::set_resource_hooks(resource_before);
  gpu::descriptor::host::set_host_hooks(host_before);
  fv::detail::reset();
}

TEST(gpu_formatviews_the_host_answer) {
  const auto before = gpu::present::present_hooks();
  auto hooks = before;
  fv::detail::reset();
  // No host: nothing.
  hooks.host_device = no_device;
  gpu::present::set_present_hooks(hooks);
  CK(fv::casting() == nullptr);
  CK(!fv::detail::ask(nullptr).relaxed && fv::detail::ask(nullptr).device == nullptr);
  if (!make_device()) {
    std::printf("  (no D3D12 device: skipped)\n");
    gpu::present::set_present_hooks(before);
    return;
  }
  const fv::detail::Answer a = fv::detail::ask(g_device);
  std::printf("  (this device: ID3D12Device10 %d, relaxed format casting %d)\n", a.device10, a.relaxed);
  CK(a.device == nullptr || (a.relaxed && a.device10));
  CK((a.device != nullptr) == (a.relaxed && a.device10));
  if (a.device != nullptr) a.device->Release();
  hooks.host_device = host_device;
  gpu::present::set_present_hooks(hooks);
  ID3D12Device10* const d = fv::casting();
  CK((d != nullptr) == (a.relaxed && a.device10));
  // Asked once: the same answer after.
  CK(fv::casting() == d);
  fv::detail::reset();
  gpu::present::set_present_hooks(before);
}

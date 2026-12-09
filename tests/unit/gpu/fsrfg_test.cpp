// fsrfg.rs: the context's creation flags, and the three calls of a frame's
// generation as the runtime is given them (a stand-in runtime that keeps
// what it is given, and textures of a WARP device).
#include <windows.h>
#include <d3d12.h>

#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/ffx.h"
#include "larp/gpu/fsrfg.h"
#include "larp/gpu/present_hooks.h"

using namespace larp;
namespace fg = larp::gpu::fsrfg;
namespace fx = larp::gpu::ffx;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

ID3D12Device* g_device = nullptr;
ID3D12Device* host_device() { return g_device; }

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

ID3D12Resource* texture(u32 width, DXGI_FORMAT format, bool unordered) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = width;
  d.Height = 4;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Flags = unordered ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  ID3D12Resource* made = nullptr;
  if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               __uuidof(ID3D12Resource), reinterpret_cast<void**>(&made))))
    return nullptr;
  return made;
}

// The stand-in runtime: what it was given.
int g_context_stand_in = 0;
std::vector<u64> g_create_chain;
fg::CreateDesc g_create;
u32 g_create_version = 0;
std::vector<fg::Configure> g_configures;
std::vector<fg::Prepare> g_prepares;
std::vector<fg::Generate> g_generates;
std::vector<u64> g_kinds;
int g_destroyed = 0;
// The kind whose call fails (0: none).
u64 g_fail = 0;

u32 __cdecl create(fx::Context* context, fx::Header* desc, const void*) {
  g_create_chain.clear();
  for (const fx::Header* h = desc; h != nullptr; h = h->next) g_create_chain.push_back(h->kind);
  g_create = *reinterpret_cast<const fg::CreateDesc*>(desc);
  g_create_version = reinterpret_cast<const fg::CreateVersion*>(desc->next)->version;
  if (g_fail == fx::kCreateFramegeneration) return fx::kError;
  *context = &g_context_stand_in;
  return fx::kOk;
}
u32 __cdecl destroy(fx::Context* context, const void*) {
  ++g_destroyed;
  return *context == &g_context_stand_in ? fx::kOk : fx::kError;
}
u32 __cdecl configure(fx::Context* context, const fx::Header* desc) {
  if (*context != &g_context_stand_in) return fx::kParameter;
  g_kinds.push_back(desc->kind);
  g_configures.push_back(*reinterpret_cast<const fg::Configure*>(desc));
  return g_fail == desc->kind ? fx::kError : fx::kOk;
}
u32 __cdecl query(fx::Context*, fx::Header* desc) {
  if (desc->kind != fx::kQueryFramegenerationGpuMemoryUsage) return fx::kUnknownDesctype;
  reinterpret_cast<fg::MemoryQuery*>(desc)->usage->total = 3 << 20;
  return fx::kOk;
}
u32 __cdecl dispatch(fx::Context* context, const fx::Header* desc) {
  if (*context != &g_context_stand_in) return fx::kParameter;
  g_kinds.push_back(desc->kind);
  if (desc->kind == fx::kDispatchFramegeneration) {
    g_generates.push_back(*reinterpret_cast<const fg::Generate*>(desc));
  } else {
    g_prepares.push_back(*reinterpret_cast<const fg::Prepare*>(desc));
  }
  return g_fail == desc->kind ? 7 : fx::kOk;
}

void forget() {
  g_create_chain.clear();
  g_configures.clear();
  g_prepares.clear();
  g_generates.clear();
  g_kinds.clear();
  g_destroyed = 0;
  g_fail = 0;
}

}  // namespace

TEST(gpu_fsrfg_creation_flags) {
  CK(fg::flags(false, false, false, 28) == 0);
  CK(fg::flags(true, false, false, 28) == fg::kDepthInverted);
  CK(fg::flags(false, true, false, 28) == fg::kMotionVectorsJittered);
  CK(fg::flags(false, false, true, 28) == fg::kMotionVectorsAtOutput);
  CK(fg::flags(true, true, true, fg::kHalfFloatPicture) ==
     (fg::kDepthInverted | fg::kMotionVectorsJittered | fg::kMotionVectorsAtOutput | fg::kHighDynamicRange));
  CK(fg::flags(false, false, false, fg::kHalfFloatPicture) == 32u);
  CK(fg::kHeadersVersion == 0x0100'0002u);
}

TEST(gpu_fsrfg_a_context_made_used_and_destroyed_through_the_runtime) {
  if (!make_device()) {
    std::printf("  (no D3D12 device: skipped)\n");
    return;
  }
  const gpu::present::PresentHooks before = gpu::present::present_hooks();
  forget();
  // No runtime, then no host device.
  fx::detail::set_api(fx::Library::Amd, nullptr);
  auto none = fg::Context::make(fx::Library::Amd, {64, 4}, 28, {32, 2}, 0);
  CK(!none && none.error() == "no FidelityFX runtime");
  static fx::Api api{create, destroy, configure, query, dispatch};
  fx::detail::set_api(fx::Library::Amd, &api);
  fx::detail::set_api(fx::Library::Ditto, &api);
  gpu::present::PresentHooks hooks = before;
  hooks.host_device = nullptr;
  gpu::present::set_present_hooks(hooks);
  none = fg::Context::make(fx::Library::Amd, {64, 4}, 28, {32, 2}, 0);
  CK(!none && none.error() == "no host device");
  hooks.host_device = host_device;
  gpu::present::set_present_hooks(hooks);
  g_fail = fx::kCreateFramegeneration;
  none = fg::Context::make(fx::Library::Amd, {64, 4}, 28, {32, 2}, 0);
  CK(!none && none.error() == "the context could not be made (FidelityFX 1)");
  g_fail = 0;

  // Made: the description, its version and the backend chained.
  const u32 made_flags = fg::flags(true, false, false, fg::kHalfFloatPicture);
  auto made = fg::Context::make(fx::Library::Amd, {64, 4}, fg::kHalfFloatPicture, {32, 2}, made_flags);
  REQUIRE(made.has_value());
  CK(g_create_chain ==
     std::vector<u64>{fx::kCreateFramegeneration, fx::kCreateFramegenerationVersion, fx::kCreateBackendDx12});
  CK(g_create_version == fg::kHeadersVersion && g_create.flags == made_flags);
  CK(g_create.display == std::array<u32, 2>{64, 4} && g_create.max_render == std::array<u32, 2>{32, 2});
  CK(g_create.format == fx::surface_format(fg::kHalfFloatPicture) && g_create.format != 0);
  CK(made->library() == fx::Library::Amd && made->provider() == "?" && made->memory() == (3u << 20));

  ID3D12Resource* const depth = texture(32, DXGI_FORMAT_R32_FLOAT, false);
  ID3D12Resource* const vectors = texture(32, DXGI_FORMAT_R16G16_FLOAT, false);
  ID3D12Resource* const picture = texture(64, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
  ID3D12Resource* const output = texture(64, DXGI_FORMAT_R16G16B16A16_FLOAT, true);
  ID3D12Resource* const hudless = texture(64, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
  REQUIRE(depth && vectors && picture && output && hudless);
  int swap_chain = 0, list_stand_in = 0;
  auto* const list = reinterpret_cast<ID3D12GraphicsCommandList*>(&list_stand_in);
  fg::Frame f;
  f.swap_chain = &swap_chain;
  f.depth = depth;
  f.vectors = vectors;
  f.picture = picture;
  f.output = output;
  f.size = {64, 4};
  f.format = fg::kHalfFloatPicture;
  f.render = {32, 2};
  f.jitter = {0.25f, -0.5f};
  f.vectors_scale = {0.0f, -32.0f};
  f.planes = {1000.0f, 0.1f};
  f.fov = 1.2f;
  f.frame_ms = 16.6f;
  f.reset = true;
  f.position = {1, 2, 3};
  f.up = {0, 1, 0};
  f.right = {1, 0, 0};
  f.forward = {0, 0, 1};

  // Two frames: the three calls each, in order, one frame number each.
  CK(made->generate(list, f).has_value());
  f.reset = false;
  f.hudless = hudless;
  f.format = 28;
  CK(made->generate(list, f).has_value());
  CK(g_kinds == std::vector<u64>{fx::kConfigureFramegeneration, fx::kDispatchFramegenerationPrepareV2,
                                 fx::kDispatchFramegeneration, fx::kConfigureFramegeneration,
                                 fx::kDispatchFramegenerationPrepareV2, fx::kDispatchFramegeneration});
  REQUIRE(g_configures.size() == 2 && g_prepares.size() == 2 && g_generates.size() == 2);
  const fg::Configure& c = g_configures[0];
  CK(c.swap_chain == &swap_chain && c.enabled && !c.allow_async && c.flags == fg::kNoSwapChain && !c.only_generated);
  CK(c.present_callback == nullptr && c.generation_callback == nullptr && c.hudless.resource == nullptr);
  CK(c.rect == std::array<i32, 4>{0, 0, 64, 4} && c.frame == 0 && g_configures[1].frame == 1);
  CK(g_configures[1].hudless.resource == hudless && g_configures[1].hudless.state == fx::kStateComputeRead &&
     g_configures[1].hudless.description.width == 64);
  const fg::Prepare& p = g_prepares[0];
  CK(p.frame == 0 && p.flags == fg::kNoSwapChain && p.list == list && p.render == std::array<u32, 2>{32, 2});
  CK(p.jitter == std::array<f32, 2>{0.25f, -0.5f} && p.vectors_scale == std::array<f32, 2>{1.0f, -32.0f});
  CK(p.frame_ms == 16.6f && p.reset && p.near_plane == 1000.0f && p.far_plane == 0.1f && p.fov == 1.2f &&
     p.meters == 0.0f);
  CK(p.depth.resource == depth && p.depth.state == fx::kStateComputeRead && p.depth.description.width == 32);
  CK(p.vectors.resource == vectors && p.vectors.state == fx::kStateComputeRead);
  CK(p.position == std::array<f32, 3>{1, 2, 3} && p.up == std::array<f32, 3>{0, 1, 0} &&
     p.right == std::array<f32, 3>{1, 0, 0} && p.forward == std::array<f32, 3>{0, 0, 1});
  CK(g_prepares[1].frame == 1 && !g_prepares[1].reset);
  const fg::Generate& g = g_generates[0];
  CK(g.list == list && g.picture.resource == picture && g.picture.state == fx::kStateComputeRead);
  CK(g.outputs[0].resource == output && g.outputs[0].state == fx::kStateUnorderedAccess);
  CK(g.outputs[1].resource == nullptr && g.outputs[3].resource == nullptr && g.count == 1 && g.reset);
  CK(g.transfer == fg::kTransferScrgb && g.luminance == std::array<f32, 2>{0.0f, 80.0f});
  CK(g.rect == std::array<i32, 4>{0, 0, 64, 4} && g.frame == 0);
  CK(g_generates[1].frame == 1 && g_generates[1].transfer == fg::kTransferSrgb &&
     g_generates[1].luminance == std::array<f32, 2>{0.0f, 0.0f} && !g_generates[1].reset);

  // A call that fails: said, and the frame number still taken.
  g_fail = fx::kDispatchFramegenerationPrepareV2;
  auto failed = made->generate(list, f);
  CK(!failed && failed.error() == "the preparation returned FidelityFX 7");
  g_fail = fx::kDispatchFramegeneration;
  failed = made->generate(list, f);
  CK(!failed && failed.error() == "the generation returned FidelityFX 7");
  g_fail = fx::kConfigureFramegeneration;
  failed = made->generate(list, f);
  CK(!failed && failed.error() == "configuring returned FidelityFX 1");
  g_fail = 0;
  CK(made->generate(list, f).has_value() && g_generates.back().frame == 5);

  // Moved, destroyed once.
  {
    fg::Context moved = std::move(*made);
    CK(g_destroyed == 0 && moved.memory() == (3u << 20));
  }
  CK(g_destroyed == 1);

  // DittoSR: FSR 3.1's preparation, its own name.
  g_kinds.clear();
  {
    auto ditto = fg::Context::make(fx::Library::Ditto, {64, 4}, 28, {32, 2}, 0);
    REQUIRE(ditto.has_value());
    CK(ditto->provider() == "DittoSR" && ditto->library() == fx::Library::Ditto);
    CK(ditto->generate(list, f).has_value());
    CK(g_kinds == std::vector<u64>{fx::kConfigureFramegeneration, fx::kDispatchFramegenerationPrepare,
                                   fx::kDispatchFramegeneration});
  }
  CK(g_destroyed == 2);

  for (ID3D12Resource* r : {depth, vectors, picture, output, hudless}) r->Release();
  fx::detail::set_api(fx::Library::Amd, nullptr);
  fx::detail::set_api(fx::Library::Ditto, nullptr);
  gpu::present::set_present_hooks(before);
  forget();
}

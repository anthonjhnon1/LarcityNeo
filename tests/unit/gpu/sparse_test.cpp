// sparse.rs: its own tests of the chunk arithmetic; the switch words; and on
// the host device, reserved buffers whose chunks are taken by spans, mapped
// by a send (bytes copied through them read back), unmapped when idle, and
// ended.
#include <windows.h>
#include <d3d12.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "check.h"
#include "larp/gpu/sparse.h"

using namespace larp;
namespace sp = larp::gpu::sparse;
namespace hp = larp::gpu::heaps;

#define CK(...) CHECK((__VA_ARGS__))

TEST(gpu_sparse_rounds_nonempty_width_without_overflow) {
  CK(sp::detail::round_up_to_chunk(0, 4) == std::optional<u64>(4));
  CK(sp::detail::round_up_to_chunk(4, 4) == std::optional<u64>(4));
  CK(sp::detail::round_up_to_chunk(5, 4) == std::optional<u64>(8));
  CK(!sp::detail::round_up_to_chunk(UINT64_MAX, 4));
  CK(!sp::detail::round_up_to_chunk(1, 0));
}

TEST(gpu_sparse_span_uses_one_byte_for_zero_length_and_clamps_to_width) {
  using P = std::optional<std::pair<u32, u32>>;
  CK(sp::detail::span_chunks(16, 4, 3, 0) == P({0, 0}));
  CK(sp::detail::span_chunks(16, 4, 3, 2) == P({0, 1}));
  CK(sp::detail::span_chunks(16, 4, 12, 100) == P({3, 3}));
  CK(!sp::detail::span_chunks(16, 4, 16, 1));
  // overflowing_span_end_saturates_at_buffer_end
  CK(sp::detail::span_chunks(16, 4, 15, UINT64_MAX) == P({3, 3}));
  CK(sp::detail::span_chunks(16, 4, 8, UINT64_MAX) == P({2, 3}));
}

TEST(gpu_sparse_switch_words) {
  for (const char* v : {"1", "on", "yes", "TRUE", " 1 ", "odd"}) CK(sp::detail::switch_on("LARP_X", std::string_view(v)));
  for (const char* v : {"0", "", "off", "OFF", "false", "No", " 0", "0\r", " off "})
    CK(!sp::detail::switch_on("LARP_X", std::string_view(v)));
  CK(!sp::detail::switch_on("LARP_X", std::nullopt));
}

namespace {

ID3D12Device* g_device = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
u64 g_now = 0;
int g_sends[2] = {0, 0}, g_geometry = 0;
std::vector<hp::Tiles> g_retired_tiles;
std::vector<ID3D12Resource*> g_retired;

// Runs a list made by `record` on the queue and waits for it.
template <class F>
void run(F&& record) {
  ID3D12CommandAllocator* alloc = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  ID3D12Fence* fence = nullptr;
  g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));
  record(list);
  list->Close();
  ID3D12CommandList* lists[] = {list};
  g_queue->ExecuteCommandLists(1, lists);
  g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
  g_queue->Signal(fence, 1);
  const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  fence->SetEventOnCompletion(1, done);
  WaitForSingleObject(done, 10'000);
  CloseHandle(done);
  fence->Release();
  list->Release();
  alloc->Release();
}

ID3D12Resource* committed(D3D12_HEAP_TYPE type, u64 size, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = type;
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = size;
  d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc = {1, 0};
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource* r = nullptr;
  g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}

// `n` bytes of `pattern` copied into `sparse` at `at` and read back.
bool round_trip(ID3D12Resource* sparse, u64 at, u32 n, u8 pattern) {
  ID3D12Resource* up = committed(D3D12_HEAP_TYPE_UPLOAD, n, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource* down = committed(D3D12_HEAP_TYPE_READBACK, n, D3D12_RESOURCE_STATE_COPY_DEST);
  void* p = nullptr;
  up->Map(0, nullptr, &p);
  std::memset(p, pattern, n);
  up->Unmap(0, nullptr);
  run([&](ID3D12GraphicsCommandList* l) { l->CopyBufferRegion(sparse, at, up, 0, n); });
  run([&](ID3D12GraphicsCommandList* l) { l->CopyBufferRegion(down, 0, sparse, at, n); });
  down->Map(0, nullptr, &p);
  bool same = true;
  for (u32 i = 0; i < n; ++i) same &= static_cast<const u8*>(p)[i] == pattern;
  const D3D12_RANGE none{0, 0};
  down->Unmap(0, &none);
  up->Release();
  down->Release();
  return same;
}

}  // namespace

TEST(gpu_sparse_reserved_buffers_on_the_host_device) {
  sp::detail::reset();
  const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  REQUIRE(d3d12 != nullptr);
  using Create = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  const auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
  REQUIRE(create != nullptr);
  if (FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_device)))) {
    std::printf("  (no host D3D12 device: reserved buffers not tested)\n");
    return;
  }
  D3D12_COMMAND_QUEUE_DESC qd{};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  REQUIRE(SUCCEEDED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue))));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  g_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options);

  // No host: nothing made.
  CK(sp::Sparse::make(1 << 20, sp::kTile, 0, sp::Class::Structures) == nullptr);
  sp::set_sparse_hooks(sp::SparseHooks{
      .host_device = [] { return g_device; },
      .host_now_us = [] { return g_now; },
      .host_on_wine = [] { return false; },
      .host_retire =
          [](std::vector<ID3D12Resource*> ended, std::vector<hp::Tiles> back) {
            g_retired.insert(g_retired.end(), ended.begin(), ended.end());
            for (auto& t : back) g_retired_tiles.push_back(std::move(t));
          },
      .host_tiles_send =
          [](bool unmaps, void (*record)(ID3D12CommandQueue*, void*), void* context) {
            ++g_sends[unmaps ? 1 : 0];
            record(g_queue, context);
          },
      .host_geometry_tiles_sent = [] { ++g_geometry; },
  });
  if (options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_1) {
    CK(sp::Sparse::make(1 << 20, sp::kTile, 0, sp::Class::Structures) == nullptr);
    std::printf("  (no tiled resources on the host device: reserved buffers not tested)\n");
  } else {
    // A chunk that is not whole tiles: nothing.
    CK(sp::Sparse::make(1 << 20, sp::kTile + 1, 0, sp::Class::Structures) == nullptr);
    constexpr u64 kChunk = 2 * sp::kTile;
    auto buffer = sp::Sparse::make(5 * kChunk - 100, kChunk, D3D12_RESOURCE_STATE_COMMON, sp::Class::Structures);
    REQUIRE(buffer != nullptr);
    CK(buffer->width() == 5 * kChunk && buffer->resource()->GetDesc().Width == 5 * kChunk);
    auto c = sp::detail::counts(sp::Class::Structures);
    CK(c.tier >= 1 && c.buffers == 1 && c.reserved == 5 * kChunk && c.held == 0);
    // A span over chunks 1 and 2: taken now, mapped at the send.
    {
      auto span = buffer->span(kChunk + 10, kChunk);
      REQUIRE(span.has_value());
      CK(std::get<1>(span->chunks()) == 1 && std::get<2>(span->chunks()) == 2);
      CK(sp::detail::counts(sp::Class::Structures).held == 2 * kChunk);
      CK(!buffer->span(5 * kChunk, 1));
      sp::send();
      CK(g_sends[0] == 1 && g_sends[1] == 0 && g_geometry == 0);
      c = sp::detail::counts(sp::Class::Structures);
      CK(c.mapped == 2 && c.maps == 2 && c.unmaps == 0);
      // The mapped chunks hold bytes; a chunk across their boundary too.
      CK(round_trip(buffer->resource(), kChunk + 64, 256, 0x5A));
      CK(round_trip(buffer->resource(), 2 * kChunk - 128, 256, 0xC3));
      sp::send();  // nothing to do
      CK(g_sends[0] == 1);
      // A second span of chunk 2 keeps it while the first goes.
      auto again = buffer->span(2 * kChunk, 1);
      REQUIRE(again.has_value());
      span.reset();
      g_now = 1'000;
      sp::send();
      CK(g_sends[1] == 0 && sp::detail::counts(sp::Class::Structures).mapped == 2);
      // Chunk 1 idle for kIdleUs: unmapped, its piece retired.
      g_now = 1'000 + sp::kIdleUs;
      sp::send();
      c = sp::detail::counts(sp::Class::Structures);
      CK(g_sends[1] == 1 && c.mapped == 1 && c.unmaps == 1 && c.held == kChunk && g_retired_tiles.size() == 1);
    }
    // A taken chunk (never sent) whose span goes gives its piece back at once.
    {
      auto taken = buffer->span(4 * kChunk, 8);
      CK(taken.has_value() && sp::detail::counts(sp::Class::Structures).held == 2 * kChunk);
    }
    CK(sp::detail::counts(sp::Class::Structures).held == kChunk);
    sp::send();
    CK(sp::detail::counts(sp::Class::Structures).maps == 0);
    // The buffer ends with chunk 2 mapped: unmapped at the next send, then
    // retired.
    ID3D12Resource* const resource = buffer->resource();
    buffer.reset();
    CK(sp::detail::counts(sp::Class::Structures).buffers == 1 && g_retired.empty());
    sp::send();
    c = sp::detail::counts(sp::Class::Structures);
    CK(c.buffers == 0 && c.reserved == 0 && c.held == 0 && c.mapped == 0 && c.unmaps == 1);
    CK(g_retired.size() == 1 && g_retired[0] == resource && g_retired_tiles.size() == 2);
    for (ID3D12Resource* r : g_retired) r->Release();
    g_retired.clear();
    g_retired_tiles.clear();
    // A buffer ended with nothing mapped is retired at once.
    auto plain = sp::Sparse::make(kChunk, kChunk, D3D12_RESOURCE_STATE_COMMON, sp::Class::Positions);
    REQUIRE(plain != nullptr);
    plain.reset();
    CK(g_retired.size() == 1 && sp::detail::counts(sp::Class::Positions).buffers == 0);
    for (ID3D12Resource* r : g_retired) r->Release();
    g_retired.clear();
    // The pieces' buffers need tier 2; their maps tell the geometry fence.
    auto geometry = sp::Sparse::make(kChunk, kChunk, D3D12_RESOURCE_STATE_COMMON, sp::Class::Geometry);
    if (options.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2) {
      REQUIRE(geometry != nullptr);
      auto s = geometry->span(0, 1);
      sp::send();
      CK(g_geometry == 1);
    } else {
      CK(geometry == nullptr);
    }
    sp::whole(sp::Class::Geometry);
    CK(sp::detail::counts(sp::Class::Geometry).whole == 1);
    geometry.reset();
    sp::send();
    for (ID3D12Resource* r : g_retired) r->Release();
    g_retired.clear();
    g_retired_tiles.clear();
  }
  sp::set_sparse_hooks({});
  sp::detail::reset();
  g_queue->Release();
  g_device->Release();
  g_queue = nullptr;
  g_device = nullptr;
}

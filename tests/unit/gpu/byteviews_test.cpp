// byteviews.rs: a buffer view as a view by byte offset, LARP_BYTE_VIEWS, and
// views made on a WARP device by whichever way it has.
#include <windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdio>
#include <optional>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/gpu/byteviews.h"

using namespace larp;
namespace bv = larp::gpu::byteviews;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

ID3D12Device* g_device = nullptr;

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

D3D12_SHADER_RESOURCE_VIEW_DESC raw_view(u64 first, u32 count) {
  D3D12_SHADER_RESOURCE_VIEW_DESC d{};
  d.Format = DXGI_FORMAT_R32_TYPELESS;
  d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  d.Buffer.FirstElement = first;
  d.Buffer.NumElements = count;
  d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  return d;
}

// A stand-in ID3D12Device15: IUnknown's three, then nothing until
// TryCreateShaderResourceView, which keeps what it is given.
struct Fake {
  void* const* table;
  ULONG refs = 1;
};
std::vector<bv::detail::Desc> g_made;
std::vector<usize> g_slots;
ID3D12Resource* g_buffer_given = nullptr;
HRESULT g_answer = S_OK;
HRESULT STDMETHODCALLTYPE fake_query(void*, REFIID, void** out) {
  *out = nullptr;
  return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE fake_add_ref(void* self) { return ++static_cast<Fake*>(self)->refs; }
ULONG STDMETHODCALLTYPE fake_release(void* self) { return --static_cast<Fake*>(self)->refs; }
HRESULT STDMETHODCALLTYPE fake_try_create(void*, ID3D12Resource* buffer, const bv::detail::Desc* desc,
                                          D3D12_CPU_DESCRIPTOR_HANDLE at) {
  g_buffer_given = buffer;
  g_made.push_back(*desc);
  g_slots.push_back(at.ptr);
  return g_answer;
}

}  // namespace

TEST(gpu_byteviews_a_buffer_view_by_byte_offset) {
  // The layout the runtime reads: D3D12_SHADER_RESOURCE_VIEW_DESC's size.
  static_assert(sizeof(bv::detail::Desc) == sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
  static_assert(offsetof(bv::detail::Desc, offset) == 16 && offsetof(bv::detail::Desc, size) == 24 &&
                offsetof(bv::detail::Desc, stride) == 32 && offsetof(bv::detail::Desc, flags) == 36);
  D3D12_SHADER_RESOURCE_VIEW_DESC d{};
  d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  d.Shader4ComponentMapping = 0x1688;
  d.Buffer.FirstElement = 0x2000'0001;
  d.Buffer.NumElements = 0xffff'ffff;
  d.Buffer.StructureByteStride = 0;
  d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
  const bv::detail::Desc b = bv::detail::by_bytes(d, 8);
  CK(b.format == DXGI_FORMAT_R16G16B16A16_FLOAT && b.dimension == bv::detail::kByteOffset && b.mapping == 0x1688);
  // Past 4 GiB: the offset and size in 64 bits.
  CK(b.offset == 0x1'0000'0008ull && b.size == 0x7'ffff'fff8ull && b.stride == 0 && b.flags == 0);
  d.Buffer.StructureByteStride = 48;
  d.Buffer.FirstElement = 3;
  d.Buffer.NumElements = 5;
  d.Format = DXGI_FORMAT_UNKNOWN;
  const bv::detail::Desc s = bv::detail::by_bytes(d, 48);
  CK(s.offset == 144 && s.size == 240 && s.stride == 48 && s.format == 0);
  d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  CK(bv::detail::by_bytes(d, 4).flags == 1);
}

TEST(gpu_byteviews_larp_byte_views) {
  CK(!bv::detail::turned_off(std::nullopt));
  CK(bv::detail::turned_off(std::string_view("0")) && bv::detail::turned_off(std::string_view("off")));
  CK(bv::detail::turned_off(std::string_view("  off\n")) && bv::detail::turned_off(std::string_view("\t0 ")));
  CK(!bv::detail::turned_off(std::string_view("")) && !bv::detail::turned_off(std::string_view("  ")));
  CK(!bv::detail::turned_off(std::string_view("1")) && !bv::detail::turned_off(std::string_view("OFF")) &&
     !bv::detail::turned_off(std::string_view("false")) && !bv::detail::turned_off(std::string_view("00")));
}

TEST(gpu_byteviews_views_on_a_device) {
  if (!make_device()) {
    std::printf("  (no D3D12 device: skipped)\n");
    return;
  }
  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 4;
  ID3D12DescriptorHeap* heap = nullptr;
  REQUIRE(SUCCEEDED(g_device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&heap))));
  D3D12_HEAP_PROPERTIES props{};
  props.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC rd{};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rd.Width = 1 << 16;
  rd.Height = 1;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.SampleDesc.Count = 1;
  rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource* buffer = nullptr;
  REQUIRE(SUCCEEDED(g_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, __uuidof(ID3D12Resource),
                                                     reinterpret_cast<void**>(&buffer))));
  const usize at = heap->GetCPUDescriptorHandleForHeapStart().ptr;
  const usize step = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const D3D12_SHADER_RESOURCE_VIEW_DESC view = raw_view(16, 64);

  // Turned off: by element, whatever the device has.
  bv::detail::reset();
  SetEnvironmentVariableW(L"LARP_BYTE_VIEWS", L"0");
  CK(!bv::by_offset(g_device));
  bv::srv(g_device, buffer, &view, 4, at);
  SetEnvironmentVariableW(L"LARP_BYTE_VIEWS", nullptr);
  // Asked once: the answer stays until reset.
  CK(!bv::by_offset(g_device));

  // As the device has it (WARP may or may not): views made either way, and
  // one with no element size by element; the device stays.
  bv::detail::reset();
  const bool has = bv::by_offset(g_device);
  std::printf("  (views by byte offset on this device: %s)\n", has ? "yes" : "no");
  bv::srv(g_device, buffer, &view, 4, at + step);
  bv::srv(g_device, buffer, &view, 0, at + 2 * step);
  CK(g_device->GetDeviceRemovedReason() == S_OK);

  bv::detail::reset();
  buffer->Release();
  heap->Release();
}

TEST(gpu_byteviews_through_try_create_shader_resource_view) {
  std::vector<void*> table(bv::detail::kTryCreateIndex + 1, nullptr);
  table[0] = reinterpret_cast<void*>(&fake_query);
  table[1] = reinterpret_cast<void*>(&fake_add_ref);
  table[2] = reinterpret_cast<void*>(&fake_release);
  table[bv::detail::kTryCreateIndex] = reinterpret_cast<void*>(&fake_try_create);
  Fake fake{table.data()};
  bv::detail::use_device15(&fake);
  CK(fake.refs == 2);
  // `device` is not asked again: the method of the object given is used.
  auto* const device = reinterpret_cast<ID3D12Device*>(&fake);
  auto* const buffer = reinterpret_cast<ID3D12Resource*>(&table);
  CK(bv::by_offset(device));
  const D3D12_SHADER_RESOURCE_VIEW_DESC view = raw_view(0x4000'0000, 16);
  bv::srv(device, buffer, &view, 4, 0x1230);
  REQUIRE(g_made.size() == 1);
  CK(g_buffer_given == buffer && g_slots[0] == 0x1230);
  CK(g_made[0].dimension == bv::detail::kByteOffset && g_made[0].offset == 0x1'0000'0000ull && g_made[0].size == 64 &&
     g_made[0].flags == D3D12_BUFFER_SRV_FLAG_RAW && g_made[0].format == DXGI_FORMAT_R32_TYPELESS);
  // Refused: said once, nothing else done.
  g_answer = E_INVALIDARG;
  bv::srv(device, buffer, &view, 4, 0x1240);
  bv::srv(device, buffer, &view, 4, 0x1250);
  CK(g_made.size() == 3);
  g_answer = S_OK;
  bv::detail::reset();
  CK(fake.refs == 1);
  g_made.clear();
  g_slots.clear();
}

#include "larp/gpu/byteviews.h"

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <format>
#include <mutex>
#include <optional>
#include <string>

#include "env_win.h"
#include "larp/core/log.h"

namespace larp::gpu::byteviews {

namespace {

// ID3D12Device15.
constexpr GUID kDevice15 = {0x76cff76f, 0x1e9b, 0x4450, {0x8c, 0xdc, 0x34, 0xf1, 0xaf, 0x78, 0x8e, 0x5b}};

using TryCreate = HRESULT(STDMETHODCALLTYPE*)(void* self, ID3D12Resource* buffer, const detail::Desc* desc,
                                               D3D12_CPU_DESCRIPTOR_HANDLE at);

// The device as ID3D12Device15, with its TryCreateShaderResourceView; its
// reference is kept for the process, as the Rust's OnceLock keeps it.
struct ByOffset {
  IUnknown* device = nullptr;
  TryCreate create = nullptr;
};

std::mutex g_mu;
std::optional<ByOffset> g_by_offset;
bool g_asked = false;
std::atomic<bool> g_refused_said{false};

// A COM object's first word is its table of methods, which for
// ID3D12Device15 has more than kTryCreateIndex entries.
ByOffset with_table(IUnknown* device15) {
  const auto table = *reinterpret_cast<void* const* const*>(device15);
  return ByOffset{device15, reinterpret_cast<TryCreate>(table[detail::kTryCreateIndex])};
}

std::optional<ByOffset> ask(ID3D12Device* device) {
  if (detail::turned_off(env::var(L"LARP_BYTE_VIEWS"))) {
    LARP_LOG(Info, "gpu", "buffer views by byte offset: off (LARP_BYTE_VIEWS=0), every buffer view is made by element");
    return std::nullopt;
  }
  // D3D12_FEATURE_DATA_D3D12_OPTIONS22: BOOL
  // ShaderExecutionReorderingActuallyReorders, BOOL
  // CreateByteOffsetViewsSupported, UINT Max1DDispatchSize, UINT
  // Max1DDispatchMeshSize.
  i32 options[4] = {};
  const HRESULT asked =
      device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(detail::kOptions22), options, sizeof options);
  const bool supported = SUCCEEDED(asked) && options[1] != 0;
  void* raw = nullptr;
  IUnknown* device15 = SUCCEEDED(device->QueryInterface(kDevice15, &raw)) ? static_cast<IUnknown*>(raw) : nullptr;
  const bool has_device15 = device15 != nullptr;
  const std::string asked_error = SUCCEEDED(asked) ? std::string("none") : std::format("{:#010x}", static_cast<u32>(asked));
  LARP_LOG(Info, "gpu",
           "buffer views by byte offset (ID3D12Device15, D3D12_OPTIONS22): without them a view ending past a buffer's "
           "first 4 GiB is refused by Microsoft's runtime, which removes the device",
           LARP_KV(has_device15), LARP_KV(asked_error), LARP_KV(supported));
  if (device15 == nullptr) return std::nullopt;
  if (!supported) {
    device15->Release();
    return std::nullopt;
  }
  return with_table(device15);
}

std::optional<ByOffset> asked_of(ID3D12Device* device) {
  const std::lock_guard lock(g_mu);
  if (!g_asked) {
    g_by_offset = ask(device);
    g_asked = true;
  }
  return g_by_offset;
}

}  // namespace

bool by_offset(ID3D12Device* device) { return asked_of(device).has_value(); }

void srv(ID3D12Device* device, ID3D12Resource* buffer, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, u64 element,
         usize at) {
  const D3D12_CPU_DESCRIPTOR_HANDLE slot{at};
  const std::optional<ByOffset> made_by = element > 0 ? asked_of(device) : std::nullopt;
  if (!made_by) {
    // A live buffer and a slot of a heap of ours.
    device->CreateShaderResourceView(buffer, desc, slot);
    return;
  }
  const detail::Desc by_bytes = detail::by_bytes(*desc, element);
  // The device's own method, a live buffer, a slot of a heap of ours.
  const HRESULT made = made_by->create(made_by->device, buffer, &by_bytes, slot);
  if (FAILED(made) && !g_refused_said.exchange(true, std::memory_order_relaxed)) {
    const std::string error = std::format("{:#010x}", static_cast<u32>(made));
    const u32 format = by_bytes.format;
    const std::string offset = std::format("{:#x}", by_bytes.offset);
    const std::string size = std::format("{:#x}", by_bytes.size);
    const u32 stride = by_bytes.stride;
    const u32 flags = by_bytes.flags;
    LARP_LOG(Warn, "gpu", "buffer view by byte offset: refused, its slot is left as it was", LARP_KV(error),
             LARP_KV(format), LARP_KV(offset), LARP_KV(size), LARP_KV(stride), LARP_KV(flags));
  }
}

namespace detail {

Desc by_bytes(const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, u64 element) noexcept {
  const D3D12_BUFFER_SRV& view = desc.Buffer;
  return Desc{static_cast<u32>(desc.Format),
              kByteOffset,
              desc.Shader4ComponentMapping,
              view.FirstElement * element,
              static_cast<u64>(view.NumElements) * element,
              view.StructureByteStride,
              static_cast<u32>(view.Flags)};
}

bool turned_off(std::optional<std::string_view> value) noexcept {
  if (!value) return false;
  std::string_view v = *value;
  constexpr std::string_view space = " \t\n\r\f\v";
  const usize from = v.find_first_not_of(space);
  if (from == std::string_view::npos) return false;
  v = v.substr(from, v.find_last_not_of(space) - from + 1);
  return v == "0" || v == "off";
}

void reset() {
  const std::lock_guard lock(g_mu);
  if (g_by_offset) g_by_offset->device->Release();
  g_by_offset.reset();
  g_asked = false;
  g_refused_said.store(false, std::memory_order_relaxed);
}

void use_device15(void* device15) {
  reset();
  auto* const object = static_cast<IUnknown*>(device15);
  object->AddRef();
  const std::lock_guard lock(g_mu);
  g_by_offset = with_table(object);
  g_asked = true;
}

}  // namespace detail

}  // namespace larp::gpu::byteviews

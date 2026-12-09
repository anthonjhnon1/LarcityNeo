// Buffer shader resource views by byte offset (port of larp-gpu byteviews.rs
// at 06c7b857).
//
// ID3D12Device::CreateShaderResourceView places a buffer view by element and,
// on Microsoft's runtime, takes none that ends past the buffer's first 4 GiB:
// it removes the device (DXGI_ERROR_INVALID_CALL), with or without the debug
// layer, for raw, typed and structured views alike (measured on D3D12Core
// 10.0.26100.9278 and on the Agility SDK's 1.620.2; unordered access views
// are not held to it; vkd3d-proton takes any). A view inside a host copy
// longer than 4 GiB needs a byte offset; the buffers of pieces are far
// shorter.
//
// ID3D12Device15::TryCreateShaderResourceView with
// D3D12_SRV_DIMENSION_BUFFER_BYTE_OFFSET places the view by a 64-bit byte
// offset and size (Microsoft's D3D12RevisedCreateViews.md), is taken anywhere
// in the buffer, and answers a view it refuses with an error in place of the
// removal. It needs the Agility SDK's runtime and a driver that reports
// D3D12_OPTIONS22.CreateByteOffsetViewsSupported. Where the device has it
// every buffer view is made that way; where it has not (vkd3d-proton), by
// element as before.
//
// LARP_BYTE_VIEWS=0 (or off) makes every buffer view by element, as on a
// device without them, so a device removal that goes with this path can be
// told from one that does not.
//
// `srv` has the shape of DescriptorHostHooks::byteviews_srv. Not ported: the
// note to `shows`, which does nothing without the `diagnostics` feature.
#pragma once

#include <optional>
#include <string_view>

#include "larp/core/base.h"

struct ID3D12Device;
struct ID3D12Resource;
struct D3D12_SHADER_RESOURCE_VIEW_DESC;

namespace larp::gpu::byteviews {

// The buffer view `desc` (dimension BUFFER) of `buffer` into the slot `at`: by
// byte offset where the device has it, else by element. `element` is the
// bytes of one of its elements (4 for a raw view, the stride of a structured
// one, the format's size of a typed one; 0: by element). A view the runtime
// refuses by byte offset leaves the slot as it was, said once.
void srv(ID3D12Device* device, ID3D12Resource* buffer, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, u64 element,
         usize at);

// Whether buffer views are made by byte offset (asked of `device` the first
// time, and said).
[[nodiscard]] bool by_offset(ID3D12Device* device);

namespace detail {

// D3D12_FEATURE_D3D12_OPTIONS22.
inline constexpr u32 kOptions22 = 65;
// D3D12_SRV_DIMENSION_BUFFER_BYTE_OFFSET.
inline constexpr u32 kByteOffset = 12;
// TryCreateShaderResourceView's place in ID3D12Device15's table of methods:
// ID3D12Device14's 83 (IUnknown's three included), then
// RegisterTrimNotificationCallback and UnregisterTrimNotificationCallback.
inline constexpr usize kTryCreateIndex = 85;

// D3D12_SHADER_RESOURCE_VIEW_DESC with its D3D12_BUFFER_SRV_BYTE_OFFSET.
struct Desc {
  u32 format = 0;
  u32 dimension = 0;
  u32 mapping = 0;
  u64 offset = 0;
  u64 size = 0;
  u32 stride = 0;
  u32 flags = 0;
};
static_assert(sizeof(Desc) == 40);

// The buffer view `desc` as a view by byte offset, of elements of `element`
// bytes.
[[nodiscard]] Desc by_bytes(const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, u64 element) noexcept;
// Whether LARP_BYTE_VIEWS's value turns the views by byte offset off.
[[nodiscard]] bool turned_off(std::optional<std::string_view> value) noexcept;
// Tests: ask the device again at the next view.
void reset();
// Tests: views by byte offset through `device15`, an object whose table of
// methods is ID3D12Device15's (as asked of a device that has them); a
// reference is taken.
void use_device15(void* device15);

}  // namespace detail

}  // namespace larp::gpu::byteviews

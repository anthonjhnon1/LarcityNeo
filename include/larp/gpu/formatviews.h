// Views of a texture in another format (port of larp-gpu formatviews.rs at
// 06c7b857).
//
// The title packs light as R9G9B9E5 into R32_UINT textures with compute
// shaders and reads them through shader views it places at the textures'
// addresses in R9G9B9E5. Such a texture's host copy is made castable to the
// other format (resource's host_texture), and the placed view is made a view
// of it (resource::cast_at, descriptor host's placed_texture): the view names
// the texture the shaders write, whose state the title's own barriers set.
// Without the host's answer the view has a texture of its own, copied into
// from the written one (texture::alias).
//
// The host's answer (host.rs's Host::format_casting: ID3D12Device10 and
// D3D12_OPTIONS12.RelaxedFormatCastingSupported) is asked here, of the host
// device present's hooks name. Not ported: the diagnostics-only parts (the
// commands that write a texture and read its cast view, the same-family
// views by pair, the report line).
#pragma once

#include <array>
#include <span>
#include <vector>

#include "larp/core/base.h"

struct ID3D12Device;
struct ID3D12Device10;

namespace larp::gpu::formatviews {

// The pairs (format written, format read through a placed view): the title
// states one (R32_UINT written, R9G9B9E5 read). A pair is added only when a
// copy's first line ("read from that texture by a copy on the host") names
// it.
inline constexpr std::array<std::pair<u32, u32>, 1> kCasts{{{42, 67}}};

// The host device to make castable textures with: if the host has
// ID3D12Device10 and reports relaxed format casting (null: not). Asked once,
// and said.
[[nodiscard]] ID3D12Device10* casting();
// Whether the pair table casts textures written as `written` to `read`.
[[nodiscard]] bool pair(u32 written, u32 read) noexcept;
// The formats outside its family a host texture of `format` (the host's),
// with resource `flags` and `samples`, is made castable to: those the pair
// table pairs with its format, for a texture shaders write (unordered access)
// that is no depth texture and has one sample; and the title's own castable
// list `title` (resource's create_committed3), in the host's formats.
[[nodiscard]] std::vector<u32> casts_for(u32 format, u32 flags, u32 samples, std::span<const u32> title);

// Counts, since the start (copies: per frame), in formatviews.rs's order.
enum class N : u8 {
  // Host textures made castable.
  Made,
  // Of them alive, their bytes, and those alive with a cast view made.
  Alive,
  AliveBytes,
  AliveViewed,
  // Host textures that would have been castable, made as before: the host
  // has no answer; its creation failed.
  NoCap,
  Failed,
  // Slots of cast views made: views of the written texture.
  Views,
  // Slots of views of a pair at a texture the host writes left to the copy:
  // shapes the rule does not take, the texture's host copy not castable.
  LeftShape,
  LeftNotCastable,
  // The copies texture::alias recorded.
  Copies,
  // Views refused as of another family (descriptor host's fits).
  OtherFamily,
  // The title's committed resources (device 0x3f8) with a castable list.
  TitleLists,
};
inline constexpr usize kCounts = 12;
void add(N n, u64 by) noexcept;
void sub(N n, u64 by) noexcept;
[[nodiscard]] u64 count(N n) noexcept;

// Fills the hooks of the modules that call into this one: ResourceHooks'
// formatviews_pair, _casts_for, _casting, _add and _sub, and
// descriptor::HostHooks' formatviews_add.
void install();

namespace detail {
// The answer as asked of `device` (none: no device): the device to cast with
// (null unless relaxed), whether it reports relaxed casting, whether it is an
// ID3D12Device10. The caller owns the reference to the first.
struct Answer {
  ID3D12Device10* device = nullptr;
  bool relaxed = false;
  bool device10 = false;
};
[[nodiscard]] Answer ask(ID3D12Device* device);
// Tests: the answer asked again, the counts at zero.
void reset();
}  // namespace detail

}  // namespace larp::gpu::formatviews

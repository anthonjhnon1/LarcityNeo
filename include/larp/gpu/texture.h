// Host copies of the title's textures beside the statements that fill them
// (part of a port of larp-gpu texture.rs at 06c7b857): what the host GPU
// writes into them by a copy or resolve (`host_written`), the views the title
// places in such a texture's memory (`placed_in_host_written`), and whether
// title memory is committed (`committed`).
//
// A texture the title fills gets its bytes only at a statement of the
// title's or a copy on the card; until the first, its host copy holds zeros.
// Nothing reads title memory at a use.
//
// Ported in part: `alias` (the copy that brings a view placed in another
// format up to date with the texture the host writes, through a buffer) and
// its buffers record into host.rs's HostList and stay the Rust's, with the
// part of `forget` that drops them. detile_into is texevents'
// (gpu/texevents.h). Not ported: the diagnostics-only counts of uses of
// unfed textures, title_written and mapped_bytes.
#pragma once

#include <optional>

#include "larp/core/base.h"
#include "larp/gpu/resource.h"

namespace larp::gpu::texture {

// A host copy or resolve writes `resource`: its contents are on the host,
// not in title memory, which stays as it was (resource::host_wrote). The
// first time, its title memory is kept by address for placed_in_host_written.
void host_written(resource::This resource);
// A texture the title placed at `address` (description words `desc`) was
// made: said (the first 200) if it lies in the memory of a texture the host
// copied into. Its own host copy is not where the copy wrote.
void placed_in_host_written(u64 address, const resource::Words& desc);
// Whether the host GPU wrote `resource` by a copy or resolve: its host copy
// cannot be made again from title memory. A live resource.
[[nodiscard]] bool host_wrote(usize resource);
// The title released a resource: its memory may be given to other textures.
void forget(usize resource);
// Whether [at, at + len) is committed memory that can be read (streamed
// textures may be unmapped until their pages arrive).
[[nodiscard]] bool committed(const u8* at, usize len) noexcept;

// Fills the hooks of the modules that call into this one: ListHooks'
// texture_host_written and texture_committed, ResourceHooks' texture_forget
// and texture_placed_in_host_written.
void install();

namespace detail {
// The title memory of a texture the host copied into: bytes, description
// words 4, 6, 7 and 8, and the resource.
struct Written {
  u64 bytes;
  u32 width, height, layers_levels, format;
  usize resource;
};
// Keeps `w` at `at`, as host_written does.
void keep(u64 at, const Written& w);
// The kept texture whose memory holds `address`, with its address.
[[nodiscard]] std::optional<std::pair<u64, Written>> holding(u64 address);
// Of the kernel's pages that hold [at, at + len) (len > 0): how many can be
// read, and how many there are; with `all`, it stops at the first that
// cannot.
[[nodiscard]] std::pair<usize, usize> readable(uptr at, usize len, bool all) noexcept;
// Placed views said so far.
[[nodiscard]] u64 said() noexcept;
// Tests: nothing kept, nothing said.
void reset() noexcept;
}  // namespace detail

}  // namespace larp::gpu::texture

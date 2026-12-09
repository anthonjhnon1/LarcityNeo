// The title's views of its physical pages, as the runtime maps them (the
// HLE's xmem: each allocation of physical pages a section, each mapping a
// view of consecutive pages of it): which title memory views show now
// (`shown`, what makes it readable in place), and which other addresses show
// the same bytes (`aliases_of_block`, for the write guards) (port of
// larp-gpu titleviews.rs at 06c7b857).
//
// watch.rs (the write guards) is told of views mapped through TitleviewsHooks
// until it is ported. The runtime's calls (hle::GpuHooks title_memory_view)
// still reach the Rust's.
#pragma once

#include <functional>
#include <vector>

#include "larp/core/base.h"

namespace larp::gpu::titleviews {

// The unit of the index by section bytes: the write guards' block.
inline constexpr usize kAliasBlock = usize{64} << 10;

// What titleviews takes from watch.rs.
struct TitleviewsHooks {
  // watch::views_mapped(at, len): guarded blocks at other addresses of these
  // bytes are noted written (null: nothing).
  void (*watch_views_mapped)(usize at, usize len) = nullptr;
};
void set_titleviews_hooks(const TitleviewsHooks& hooks) noexcept;

// The other addresses (block starts) whose views show the same section bytes
// as the block at `block` (a block start), if a view holds it.
[[nodiscard]] std::vector<usize> aliases_of_block(usize block);
// For each block of [at, at + len) (block starts, from the one `at` lies in):
// the other addresses that show its bytes, as aliases_of_block gives them,
// where they are fewer than `fewer_than` (else none). One look at the views
// for the whole range.
void aliases_of_range(usize at, usize len, usize fewer_than, const std::function<void(usize)>& each);
// The runtime mapped [at, at + len) as a view of `section` from `offset` on.
// Call after watch's title_memory_remapped of the range.
void title_memory_view(usize at, usize len, usize section, u64 offset);
// What [at, at + len) showed is gone (watch's title_memory_remapped): the
// views that touch it are forgotten (the runtime tells again those it maps
// anew).
void views_gone(usize at, usize len);
// Whether views the runtime mapped show every byte of [at, at + len) now
// (safecopy's read: what makes a step's source readable in place). Holds
// only while the caller excludes changes of the mapping over the range.
[[nodiscard]] bool shown(usize at, usize len);

// Fills the hooks of the modules that call into this one: HeapfeedHooks'
// titleviews_shown.
void install();

namespace detail {
// Maps the view as title_memory_view does, without telling the write guards
// (the Rust's tests' `map`).
void map(usize at, usize len, usize section, u64 offset);
// Tests: every view forgotten.
void reset();
}  // namespace detail

}  // namespace larp::gpu::titleviews

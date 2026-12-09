// The title's write-combined heap, committed as it is used (port of larp-gpu
// wcdemand.rs).
//
// The title commits the whole heap at start (`xmem_init_memtype_heaps`, the
// console's size for it) and its allocator hands out ranges of it; an
// allocation that finds no room stops the title at a break. The allocator
// keeps its books beside the heap, not in it, and takes and frees through two
// entries of its class (`xmem_extheap_alloc_vfn`, `xmem_extheap_free_vfn`).
// Nothing of the title's needs a byte of the heap outside a live allocation,
// and none relies on an allocation's memory being cleared.
//
// So the heap is only reserved here (`on_demand`, asked by
// `XMemVirtualAlloc`), at a size no quality option reaches, and the two
// entries are detoured: an allocation's pages are committed when the
// allocator hands it out (`allocated`), and when it is freed the pages no
// neighbour shares are given back (`freeing`). The process then holds what
// the title has allocated, not the console's worst case.
//
// The pages are given back before the allocator hears of the free: until
// then no other allocation can be handed their range, and one handed a
// neighbouring range meanwhile commits its own pages again before its caller
// has the address.
//
// On the console a freed range stays readable. A read or write of the heap
// outside a live allocation (the title's after a free, or one of ours of a
// buffer just released) faults here; the handler commits the page and has
// the instruction run again, and the count is in the memory line (`figures`).
//
// Callers: the runtime's xmem asks `on_demand` and tells `reserved` (through
// hle::GpuHooks' wcdemand entries); the title hooks call `arm`, `allocated`
// and `freeing` (apps/larp/layer.h); `install()` fills
// hostmem::HostmemHooks::wcdemand_figures for the memory line.
#pragma once

#include <algorithm>
#include <optional>

#include "larp/core/base.h"
#include "larp/gpu/hostmem.h"

namespace larp::gpu::wcdemand {

// The host's page.
inline constexpr usize kPage = 4096;

// The detours on the allocator's entries are in place for the allocator
// object at `allocator`: from now on the heap's reservation is not
// committed. Call before the title runs.
void arm(usize allocator) noexcept;

// Whether a reservation with these arguments of `XMemVirtualAlloc` is the
// heap's and is to be made without its commit.
[[nodiscard]] bool on_demand(u32 kind, u64 flags, u32 protect) noexcept;

// The heap was reserved at [base, base + len), its pages to be committed with
// the host protection `protect`. Installs the handler for an access outside a
// live allocation (once).
void reserved(usize base, usize len, u32 protect);

// The allocator object `allocator` handed out [at, at + len): its pages are
// committed before the caller has the address.
void allocated(usize allocator, usize at, usize len);

// The allocator object `allocator` is about to free the allocation at `at`:
// the pages no live neighbour shares are given back.
void freeing(usize allocator, usize at);

// Bytes of the heap committed for live allocations now and at most (a page
// two allocations share counted for each), pages the handler committed for
// an access outside a live allocation, and commits the host refused; then
// per frame since the last call, commits, milliseconds in them, decommits and
// milliseconds in them. None while the heap is the title's own commit.
[[nodiscard]] std::optional<hostmem::WcDemand> figures();

// Fills hostmem's wcdemand_figures (the rest of its table is kept).
void install();

// Whether the title's write-combined heap is this port's (the default) or the
// Rust layer's (`LARP_WCDEMAND=rust`): read once. The runtime's GpuHooks
// entries and apps/larp/layer.h's calls follow it, all five together.
[[nodiscard]] bool in_use() noexcept;

// Once a second (the Rust layer's every-report callback): every 30 seconds,
// a line of `figures` (the Rust's memory line has them only for its own
// wcdemand). Nothing while the heap is the title's own commit.
void report();

namespace detail {

// A range of whole pages, [from, to); empty where from >= to.
struct Pages {
  usize from = 0;
  usize to = 0;
  bool operator==(const Pages&) const = default;
};

[[nodiscard]] constexpr usize page_down(usize at) noexcept { return at & ~(kPage - 1); }
// Wraps where the Rust's release build wraps (next_multiple_of past the top).
[[nodiscard]] constexpr usize page_up(usize at) noexcept { return (at + (kPage - 1)) & ~(kPage - 1); }

// The pages `allocated` commits for [at, at + len) (a length of 0 is 1).
[[nodiscard]] constexpr Pages commit_pages(usize at, usize len) noexcept {
  if (len == 0) len = 1;
  return {page_down(at), page_up(at + len)};
}

// The pages `freeing` gives back of [at, at + len), where the live
// allocation below it ends at `below` (0: none) and the one above it starts
// at `above` (usize max: none).
[[nodiscard]] constexpr Pages free_pages(usize at, usize len, usize below, usize above) noexcept {
  return {std::max(page_down(at), page_up(below)), std::min(page_up(at + len), page_down(above))};
}

// What a free takes off the committed bytes: the allocation's whole pages, as
// its commit counted them.
[[nodiscard]] constexpr u64 counted(usize at, usize len) noexcept { return page_up(at + len) - page_down(at); }

// Tests: forgets the allocator, the range, the live allocations and the
// counts (the handler stays installed and answers nothing without a range).
void reset();

}  // namespace detail

}  // namespace larp::gpu::wcdemand

// The title's write-combined heap, committed as it is used (port of
// larp-gpu wcdemand.rs at 06c7b857).
//
// The title commits the whole heap at start and its allocator hands out
// ranges of it, keeping its books beside the heap, not in it; it takes and
// frees through two entries of its class. Nothing of the title's needs a
// byte of the heap outside a live allocation, and none relies on an
// allocation's memory being cleared.
//
// So the heap is only reserved (`on_demand`, asked by XMemVirtualAlloc) and
// the two entries are detoured: an allocation's pages are committed when the
// allocator hands it out (`allocated`), and when it is freed the pages no
// neighbour shares are given back (`freeing`), before the allocator hears of
// the free. A read or write of the heap outside a live allocation faults; a
// vectored handler commits the page and has the instruction run again, and
// counts it (`figures`).
//
// Who calls it: XMemVirtualAlloc (`on_demand`, `reserved`: hle::GpuHooks's
// `wcdemand_on_demand` and `wcdemand_reserved`), the title hooks (`arm`,
// `allocated`, `freeing`: apps/larp/layer.h), and hostmem's memory line
// (`figures`: HostmemHooks::wcdemand_figures). They still reach the Rust's;
// moving them over is the bridge's change, not this port's.
#pragma once

#include <utility>

#include "larp/core/base.h"
#include "larp/gpu/hostmem.h"

namespace larp::gpu::wcdemand {

// The host's page.
inline constexpr usize kPage = 4096;

// The detours on the allocator's entries are in place for the allocator
// object at `allocator`: from now on the heap's reservation is not
// committed. Call before the title runs.
void arm(usize allocator) noexcept;
// Whether a reservation with these arguments of XMemVirtualAlloc is the
// heap's and is to be made without its commit.
[[nodiscard]] bool on_demand(u32 kind, u64 flags, u32 protect) noexcept;
// The heap was reserved at `[base, base + len)`, its pages to be committed
// with the host protection `protect`. Installs the handler, once.
void reserved(usize base, usize len, u32 protect) noexcept;
// The allocator object `allocator` handed out `[at, at + len)`: its pages are
// committed before the caller has the address.
void allocated(usize allocator, usize at, usize len);
// The allocator object `allocator` is about to free the allocation at `at`:
// the pages no live neighbour shares are given back.
void freeing(usize allocator, usize at);
// Bytes of the heap committed for live allocations now and at most (a page
// two allocations share counted for each), pages the handler committed for
// an access outside a live allocation, and commits the host refused; then
// per frame since the last call, commits, milliseconds in them, decommits
// and milliseconds in them. False while the heap is the title's own commit.
[[nodiscard]] bool figures(hostmem::WcDemand* out) noexcept;

namespace detail {

// The pages `allocated` commits for `[at, at + len)` (`len` at least 1).
[[nodiscard]] constexpr std::pair<usize, usize> commit_span(usize at, usize len) noexcept {
  if (len == 0) len = 1;
  return {at & ~(kPage - 1), (at + len + kPage - 1) / kPage * kPage};
}
// The pages `freeing` gives back of `[at, at + len)`, the nearest live
// allocation below ending at `below` (0: none) and the nearest above
// starting at `above` (~0: none): empty where `first >= second`.
[[nodiscard]] constexpr std::pair<usize, usize> free_span(usize at, usize len, usize below, usize above) noexcept {
  const usize up_below = (below + kPage - 1) / kPage * kPage;
  const usize from = (at & ~(kPage - 1)) > up_below ? (at & ~(kPage - 1)) : up_below;
  const usize end = (at + len + kPage - 1) / kPage * kPage;
  const usize cap = above & ~(kPage - 1);
  return {from, end < cap ? end : cap};
}

// Tests: the live allocations, the counts and the arming gone; the
// reservation forgotten (the handler stays installed, answering for no
// range).
void reset() noexcept;

}  // namespace detail

}  // namespace larp::gpu::wcdemand

// Host objects made, counted by who asked: one line beside the frame line, in
// every build (port of larp-gpu made.rs).
//
// On Microsoft's runtime a committed buffer, a heap, a command allocator or a
// command list made on its own is an allocation of the graphics kernel's:
// mapped into the card's address space when made and taken out when freed,
// each with paging work on the card, and NVIDIA's driver then has every queue
// of the device wait on one fence at a later submission (kernel traces of two
// runs: 230 allocations a second, 580 paging operations, each queue told to
// wait eight times a frame). Under vkd3d-proton they are pieces of larger
// Vulkan allocations and cost nothing there. So what a frame makes is said by
// its maker, to be kept and used again instead.
//
// A site is the kind named and the place in the source that asked (the
// Rust's `#[track_caller]` Location; here the caller's std::source_location,
// passed through the hooks of heaps, allocators and texheap as they already
// take it). `install()` fills those three `made_at` entries; host.rs, when it
// is ported, calls `at` for its own buffers and lists and `log` beside the
// frame line.
#pragma once

#include <array>
#include <source_location>
#include <string>

#include "larp/core/base.h"

namespace larp::gpu::made {

// One host object of kind `what` (a string that lives as long as the
// program), `bytes` long, was made for `caller`.
void at(const char* what, u64 bytes, const std::source_location& caller = std::source_location::current());

// Says what was made since the last line, per frame, most made first (and
// forgets it), with heaps' counts since the start.
void log(f64 frames);

// Fills the made_at entries of heaps', allocators' and texheap's hook
// tables (the rest of each table is kept).
void install();

namespace detail {
// The line `log` writes: takes what was made since the last call. `heaps` is
// heaps::counts() {placed, given back, lost, heaps held, released}. Sites
// with as many objects keep an order of their own (the Rust's is the hash
// map's); only the first 16 are named.
[[nodiscard]] std::string take_line(f64 frames, const std::array<u64, 5>& heaps);
// Tests: forgets every site.
void reset();
}  // namespace detail

}  // namespace larp::gpu::made

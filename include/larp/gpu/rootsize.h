// The sizes of root views, as the engine has them, and the use of them (port
// of larp-gpu rootsize.rs at 06c7b857).
//
// The title binds a root view by address alone, so a view is taken as all
// that is left of its buffer, and all of that is brought up to date for every
// draw. The engine knows the size: its setters store it beside the address
// before the bind. The front end replaces those setters (apps/larp's
// pieces.rs) and passes on what each stores (`learned`): the address as it
// will be bound, the size, and whether it is the compute setter or the
// graphics one.
//
// Carried, not looked up: what a setter stored is kept for the thread that
// ran it and for its kind (compute or graphics), and the next root shader
// resource view bind of that kind on that thread takes it if it binds that
// very address, in the same frame or the next (`bound`); it is then used up.
// An address-to-size map gave sizes to binds the setters never saw. What is
// left to chance: code of the title other than the engine's view setup
// binding, on the same thread, the same address between the setter and the
// engine's own bind; it would take the engine's size.
//
// A root shader resource view with a size is brought up to date for exactly
// that many bytes (host's Step::Exact); without one, as before. What it
// assumes: a shader reads no further than the engine's size.
//
// The front end's calls (apps/larp/layer.h) still reach the Rust's. Not
// ported: the diagnostics-only tallies of binds and uses and their report.
#pragma once

#include <optional>

#include "larp/core/base.h"

namespace larp::gpu::rootsize {

// The setters are replaced: binds take the sizes they store from here on.
void hooked() noexcept;
// A setter of the compute kind (`compute`) or the graphics one stored
// `address` for a bind to come on this thread, with the view's `size` in
// bytes.
void learned(bool compute, u64 address, u64 size) noexcept;
// The title bound a root shader resource view (or, with `uav`, an unordered
// access view) at `address` at root parameter `slot`, on this thread. The
// size the engine's setter of that kind stored on this thread for this
// address in this frame or the last, if one did and no bind took it yet (it
// is used up now); never for an unordered access view. Nothing without the
// hooks.
[[nodiscard]] std::optional<u64> bound(bool compute, bool uav, u32 slot, u64 address) noexcept;

// Fills the hooks of the modules that call into this one: ListHooks'
// rootsize_bound.
void install();

namespace detail {
// Tests: the setters not replaced, this thread's stored sizes forgotten.
void reset() noexcept;
}  // namespace detail

}  // namespace larp::gpu::rootsize

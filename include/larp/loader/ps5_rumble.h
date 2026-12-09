// Single-strength rumble with the PS5 build's motor curve (port of
// larp-loader ps5_rumble.rs at 06c7b857).
//
// With strength `v` in [0, 1]:
// - PS5: below 0.1 only the small motor runs, at `5.8333 v + 0.41667`; from
//   0.1 the large motor runs at `0.925 v + 0.075`, and from 0.9 the small
//   motor also runs at full.
// - Replaces the Xbox single-strength emitter's vtable slot (`0x619_4e18`)
//   and delegates to the title's two-motor emitter (`0x140c16170`) when active,
//   or falls back to the original Xbox emitter when inactive.
#pragma once

#include <utility>

#include "larp/core/base.h"

namespace larp::ps5_rumble {

/// Enables or disables the PS5 rumble curve at runtime (e.g. when a
/// PlayStation pad connects or disconnects after startup).
void set_active(bool on) noexcept;

/// Whether the PS5 rumble curve is currently active.
[[nodiscard]] bool active() noexcept;

/// The PS5's split of strength `x`: `{large_motor (target 0), small_motor (target 1)}`.
/// Levels above 1 are clamped to full; NaN or negative values produce `{0, 0}`.
[[nodiscard]] std::pair<float, float> split(float x) noexcept;

#ifdef _WIN32
/// Points the single-strength emitter's table entry at our PS5 split emitter.
/// `base` is the mapped title image of `size` bytes and no title code runs yet.
void install(uptr base, usize size, bool active) noexcept;
#endif

}  // namespace larp::ps5_rumble

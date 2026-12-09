// Experimental redirection of the title's shared interface dimensions
// (port of apps/larp/src/hud_virtual.rs at 06c7b857).
//
// Restricted to the verified retail executable and enabled explicitly while
// target allocation and pause-map behavior are being validated.
#pragma once

#include <array>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"

namespace larp::app::hud_virtual {

/// Callbacks supplied by the GPU/HUD layout layer so `hud_virtual` stays
/// decoupled from `src/gpu`.
struct LayerCallbacks {
  std::optional<std::pair<u32, u32>> (*selected_virtual_size)(std::pair<u32, u32> output) = nullptr;
  void (*enable_live)(std::pair<u32, u32> stage) = nullptr;
  void (*set_active_virtual_size)(std::pair<u32, u32> stage) = nullptr;
  u32 (*ui_pool_bytes_for_layout)(std::pair<u32, u32> stage, std::pair<u32, u32> output) = nullptr;
};

/// Sets the callbacks used by `configure_live`, `frame_begins`, `resetting`, and `install`.
void set_callbacks(const LayerCallbacks& cb) noexcept;

/// Shared `(width, height)` atomic storage address read by the patched title UI
/// references, or `std::nullopt` until `install()` succeeds.
[[nodiscard]] std::optional<uptr> stage_address() noexcept;

/// Separate aligned word (`stage_address() + 8`) for the UI pool allocation size.
[[nodiscard]] std::optional<uptr> pool_address() noexcept;

/// Called only after both frame hooks are installed.
void configure_live(uptr base, uptr request, std::pair<u32, u32> output) noexcept;

/// Request the reset only from the render thread, before its first test at
/// frame end, just like a change of upscaler.
void frame_begins() noexcept;

/// Take a pending HUD size in the first reset callback, before the next
/// callback recreates the UI pool and its surfaces.
void resetting() noexcept;

/// Installs only after every instruction has been checked against the original
/// image and decoded with Zydis. Rolls back earlier writes if a later one fails.
[[nodiscard]] std::expected<void, std::string> install(uptr base, std::string_view hash,
                                                       std::span<const u8> original,
                                                       std::pair<u32, u32> output);

/// Internals exposed for unit testing.
namespace detail {

inline constexpr std::string_view RETAIL_HASH =
    "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";
inline constexpr usize TITLE_SIZE_RVA = 0x092d'7924;

/// All 66 RIP-relative instruction RVAs referencing the title's interface-size pair.
[[nodiscard]] std::span<const u32> references() noexcept;

/// Builds the x86-64 compare stub that consumes a pending UI-recreate byte once
/// on the render thread while preserving the original comparison flags otherwise.
[[nodiscard]] std::vector<u8> recreate_ui_compare_stub(uptr request, uptr title_flag);

/// Test hook to reset/override static state in unit tests.
void reset_for_test() noexcept;
void set_stage_address_for_test(uptr addr) noexcept;

}  // namespace detail

}  // namespace larp::app::hud_virtual

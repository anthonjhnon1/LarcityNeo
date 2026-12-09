// DualSense haptics (`LARP_DS_HAPTICS`, default on when a PlayStation
// controller is detected; `0` disables): the PS5 build's haptic sounds,
// played on the controller's actuators (port of larp-hle
// modules/gameinput/haptics.rs at 06c7b857).
//
// Hooks the title's mixer per-group output step (`0x144e59960`), copies the
// `PadHaptics` stereo submix into a lock-protected ring buffer, and plays it on
// channels 3 and 4 (actuators) of the DualSense's 4-channel USB WASAPI endpoint
// in shared mode.
#pragma once

#include <array>
#include <chrono>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"

namespace larp::hle::gameinput::haptics {

/// Samples per channel in a mixer frame.
inline constexpr usize FRAME = 256;
/// The mixer's and the controller's rate.
inline constexpr u32 RATE = 48'000;
/// Ring capacity in stereo frames (~85 ms); older audio is dropped beyond it.
inline constexpr usize RING_CAPACITY = 4096;
/// Most frames kept waiting for the player (~43 ms).
inline constexpr usize BACKLOG = 2048;
/// Default actuator gain in dB (`LARP_HAPTICS_GAIN_DB` overrides it).
inline constexpr float DEFAULT_GAIN_DB = 8.0f;

/// Parsed `LARP_DS_HAPTICS` mode.
enum class HapticsSetting : u8 {
  Off,
  Auto,
  ForceOn,
};

[[nodiscard]] HapticsSetting parse_haptics_setting(std::optional<std::string_view> raw) noexcept;

/// Stereo frames from the mixer to the WASAPI player.
struct Ring {
  std::vector<std::array<float, 2>> data;
  usize start = 0;
  usize len = 0;
  /// For the log: mixer frames seen, frames dropped, peak before gain.
  u64 frames = 0;
  u64 dropped = 0;
  float peak = 0.0f;

  explicit Ring(usize capacity) : data(capacity, {0.0f, 0.0f}) {}

  void push(std::span<const float> left, std::span<const float> right) noexcept;

  /// Takes up to `out.size()` frames; returns how many.
  [[nodiscard]] usize pop_into(std::span<std::array<float, 2>> out) noexcept;

  /// Drops the oldest frames beyond `max`, so latency stays bounded when
  /// the mixer runs a little faster than the controller.
  void trim(usize max) noexcept;

  void clear() noexcept {
    start = 0;
    len = 0;
  }
};

/// Writes `frames` (stereo, before gain) into `out`, an interleaved buffer of
/// `channels` channels, on channels 3 and 4; every other channel is zero.
void interleave(std::span<const std::array<float, 2>> frames, float gain, usize channels,
                std::span<float> out) noexcept;

/// Whether a WASAPI render endpoint friendly name is a DualSense controller.
[[nodiscard]] bool is_dualsense_endpoint(std::string_view name) noexcept;

/// Picks the first matching DualSense candidate whose probed channel count
/// is 4, skipping non-DualSense endpoints and any candidate whose probe fails.
template <typename Device, typename ProbeFn>
[[nodiscard]] std::optional<std::pair<Device, std::string>> select_endpoint(
    std::vector<std::pair<Device, std::string>> candidates, ProbeFn&& probe_channels) {
  for (auto& [device, name] : candidates) {
    if (!is_dualsense_endpoint(name)) {
      continue;
    }
    auto res = probe_channels(device, std::string_view(name));
    if (res.has_value() && *res == 4) {
      return std::pair<Device, std::string>{std::move(device), std::move(name)};
    }
  }
  return std::nullopt;
}

/// Updates the USB actuator gain live in dB (clamped to `-24..=24` dB).
void set_gain_db(float db) noexcept;
/// Current linear actuator gain scale.
[[nodiscard]] float gain_linear() noexcept;

#ifdef _WIN32
/// Whether the PadHaptics mixer hook is installed (so live toggling is available).
[[nodiscard]] bool is_hooked() noexcept;

/// Called when a PlayStation pad connects after launch so USB PadHaptics
/// starts automatically and wakes an already-running player thread on USB replug.
void on_playstation_connected() noexcept;

/// Applies a live USB PadHaptics mode (`"0"`, `"1"`, or `"auto"`) from the F10
/// menu. Returns `true` if applied immediately, or `false` if the mixer hook
/// was disabled at startup (requires restart).
[[nodiscard]] bool set_live_mode(std::string_view mode, bool playstation_present = false) noexcept;

/// Stops ring capture and signals the WASAPI player thread to stop on exit.
/// Safe and idempotent when called repeatedly or when haptics was never started.
void stop() noexcept;

/// Installs the mixer output-step hook in the mapped title image `[base, base+size)`
/// and starts the WASAPI player when enabled.
void apply_asked(uptr base, usize size, bool playstation_present = false) noexcept;

/// Hooks the mixer once in the title's main image.
void install(bool playstation_present = false) noexcept;

/// Reconnect wait helpers (exposed for unit testing).
[[nodiscard]] u64 wake_seq() noexcept;
void wake_player() noexcept;
void wait_for_retry(u64 since_seq, std::chrono::milliseconds timeout) noexcept;
#endif

}  // namespace larp::hle::gameinput::haptics

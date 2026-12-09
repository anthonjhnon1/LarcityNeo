// Diagnostic and fallback detour for the title's spatial audio endpoint
// initializer (`larp::game::hooks::SpatialAudioInit`, port of larp-hle
// spatial_fallback.rs, synced to 06c7b857).
//
// On setups where the default playback device is a virtual audio router (such
// as SteelSeries GG Sonar) or rejects `ISpatialAudioClient`, the title's
// initializer returns 0, leaving the title silent.
//
// Fast path: calls the original initializer untouched and returns immediately
// on non-zero return.
//
// Failure path (`(ret & 0xFF) == 0`):
// 1. Probes the failed `IMMDevice` to log the failing COM step and HRESULT.
// 2. If `ISpatialAudioClient` reports supported formats, retries once on the
//    same device with `*force_stereo = 1` (restoring the previous byte on failure).
// 3. Otherwise enumerates active render endpoints, ranks working spatial
//    physical endpoints ahead of broken/virtual ones, and retries until one
//    succeeds.
#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"
#include "larp/game/hooks.h"
#include "larp/loader/detour.h"

namespace larp::hle::spatial_fallback {

// Signature of the title's spatial audio initializer.
using SpatialInitFn = u32 (*)(void* self, void* device, u32 headphones, u32 device_changed, const void* config);

// Installs the detour for `SpatialAudioInit` before any title thread runs.
[[nodiscard]] detour::Res<> install(uptr base, const game::hooks::SpatialAudioInit& spec) noexcept;

// Summary of an active render endpoint used by the pure candidate selector.
struct CandidateInfo {
  usize index = 0;
  std::optional<std::string> id;
  std::optional<std::string> friendly_name;
  std::optional<u32> form_factor;
  bool spatial_ok = false;
  u32 format_count = 0;

  friend bool operator==(const CandidateInfo&, const CandidateInfo&) = default;
};

// Priority tier for Windows `EndpointFormFactor` values (lower is preferred):
// 0 = Headphones (3) / Headset (5), 1 = Speakers (1),
// 2 = LineLevel (2) / Handset (6) / UnknownDigitalPassthrough (7) / SPDIF (8) / DigitalAudioDisplayDevice (9),
// 3 = RemoteNetworkDevice (0) / UnknownFormFactor (10) / unreadable / virtual.
[[nodiscard]] u8 form_factor_rank(std::optional<u32> form_factor) noexcept;

// Maps `EndpointFormFactor` to the title's `headphones` argument (`r8d`),
// preserving `original_headphones` when unknown/unreadable.
[[nodiscard]] u32 headphones_flag_for_form_factor(std::optional<u32> form_factor, u32 original_headphones) noexcept;

// Filters and orders active render endpoint candidates for spatial fallback.
[[nodiscard]] std::vector<usize> rank_fallback_candidates(std::span<const CandidateInfo> candidates,
                                                          std::optional<std::string_view> failed_id);

// Temporarily sets `*force_stereo_ptr = 1` when it is currently 0, runs `call`,
// and restores the previous byte if `(ret & 0xFF) == 0`.
[[nodiscard]] u32 retry_with_force_stereo(u8* force_stereo_ptr, const std::function<u32()>& call);

namespace detail {

enum class SpatialStepKind : u8 {
  ActivateFailed,
  EnumeratorFailed,
  GetCountFailed,
  EmptyFormats,
  GetFormatFailed,
  FormatUnsupported,
  PostFormatStage,
};

struct SpatialStep {
  SpatialStepKind kind = SpatialStepKind::EmptyFormats;
  u32 hr = 0;
  u32 format_count = 0;

  [[nodiscard]] bool ready() const noexcept {
    return kind == SpatialStepKind::PostFormatStage && format_count > 0;
  }
  [[nodiscard]] u32 formats() const noexcept {
    return kind == SpatialStepKind::PostFormatStage ? format_count : 0;
  }
  [[nodiscard]] std::string_view step_name() const noexcept;
  [[nodiscard]] std::optional<u32> hresult() const noexcept;
};

}  // namespace detail

}  // namespace larp::hle::spatial_fallback

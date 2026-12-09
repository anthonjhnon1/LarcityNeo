// Opus audio decoding (48 kHz, mono or stereo, float PCM out), backed by
// Xiph.Org libopus (BSD-3-Clause, third_party/opus).
//
// Replaces the Rust bridge's `opus-pure` crate for `xapu.dll`
// (`larp/hle/modules/apu.h`), so both hybrid and pure C++ builds decode Opus
// natively with no Rust dependency.
#pragma once

#include <optional>
#include <span>

#include "larp/core/base.h"

namespace larp::opus {

inline constexpr u32 kSampleRate = 48'000;
// The longest Opus packet duration at 48 kHz (120 ms).
inline constexpr usize kMaxFrames = 5760;

// C-ABI-shaped functions matching `larp::hle::apu::Decoder`.
// A decoder at 48 kHz for 1 or 2 channels; null if it cannot be made.
[[nodiscard]] void* create_decoder(u32 channels) noexcept;
void destroy_decoder(void* decoder) noexcept;
// Resets the decoder to its initial state; false if that failed.
[[nodiscard]] bool reset_decoder(void* decoder) noexcept;
// Decodes one non-empty Opus packet into interleaved float PCM (`pcm` has room
// for `max_frames` frames of the decoder's channels). Returns the frames
// decoded, or a negative value on error.
[[nodiscard]] i32 decode_packet(void* decoder, const u8* packet, usize len, f32* pcm, usize max_frames) noexcept;

// RAII wrapper around an Opus decoder at 48 kHz (1 or 2 channels).
class Decoder {
 public:
  Decoder() noexcept = default;
  ~Decoder() noexcept { reset_handle(nullptr, 0); }

  Decoder(const Decoder&) = delete;
  Decoder& operator=(const Decoder&) = delete;

  Decoder(Decoder&& other) noexcept : handle_(other.handle_), channels_(other.channels_) {
    other.handle_ = nullptr;
    other.channels_ = 0;
  }
  Decoder& operator=(Decoder&& other) noexcept {
    if (this != &other) {
      reset_handle(other.handle_, other.channels_);
      other.handle_ = nullptr;
      other.channels_ = 0;
    }
    return *this;
  }

  [[nodiscard]] static std::optional<Decoder> create(u32 channels) noexcept;

  [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }
  [[nodiscard]] u32 channels() const noexcept { return channels_; }

  [[nodiscard]] bool reset() noexcept;
  // Decodes one non-empty packet into `pcm` (interleaved floats, at least
  // `channels` samples per frame). Returns the number of decoded frames.
  [[nodiscard]] std::optional<usize> decode(std::span<const u8> packet, std::span<f32> pcm) noexcept;

 private:
  Decoder(void* handle, u32 channels) noexcept : handle_(handle), channels_(channels) {}
  void reset_handle(void* next, u32 channels) noexcept;

  void* handle_ = nullptr;
  u32 channels_ = 0;
};

namespace detail {
// Minimal 48 kHz Opus encoder for unit tests (mono or stereo, audio mode).
class Encoder {
 public:
  Encoder() noexcept = default;
  ~Encoder() noexcept { reset_handle(nullptr, 0); }

  Encoder(const Encoder&) = delete;
  Encoder& operator=(const Encoder&) = delete;

  Encoder(Encoder&& other) noexcept : handle_(other.handle_), channels_(other.channels_) {
    other.handle_ = nullptr;
    other.channels_ = 0;
  }
  Encoder& operator=(Encoder&& other) noexcept {
    if (this != &other) {
      reset_handle(other.handle_, other.channels_);
      other.handle_ = nullptr;
      other.channels_ = 0;
    }
    return *this;
  }

  [[nodiscard]] static std::optional<Encoder> create(u32 channels) noexcept;
  // Encodes `frame_size` interleaved frames (120, 240, 480, 960, 1920, or 2880
  // at 48 kHz) into `out`. Returns the encoded packet size in bytes.
  [[nodiscard]] std::optional<usize> encode(std::span<const f32> pcm, usize frame_size,
                                            std::span<u8> out) noexcept;

 private:
  Encoder(void* handle, u32 channels) noexcept : handle_(handle), channels_(channels) {}
  void reset_handle(void* next, u32 channels) noexcept;

  void* handle_ = nullptr;
  u32 channels_ = 0;
};
}  // namespace detail

}  // namespace larp::opus

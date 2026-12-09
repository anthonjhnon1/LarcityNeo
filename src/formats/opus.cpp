#include "larp/formats/opus.h"

#include <limits>

#include <opus.h>

namespace larp::opus {

void* create_decoder(u32 channels) noexcept {
  if (channels < 1 || channels > 2) return nullptr;
  int err = OPUS_OK;
  OpusDecoder* const dec = opus_decoder_create(static_cast<opus_int32>(kSampleRate), static_cast<int>(channels), &err);
  if (err != OPUS_OK || dec == nullptr) {
    if (dec != nullptr) opus_decoder_destroy(dec);
    return nullptr;
  }
  return dec;
}

void destroy_decoder(void* decoder) noexcept {
  if (decoder != nullptr) opus_decoder_destroy(static_cast<OpusDecoder*>(decoder));
}

bool reset_decoder(void* decoder) noexcept {
  if (decoder == nullptr) return false;
  return opus_decoder_ctl(static_cast<OpusDecoder*>(decoder), OPUS_RESET_STATE) == OPUS_OK;
}

i32 decode_packet(void* decoder, const u8* packet, usize len, f32* pcm, usize max_frames) noexcept {
  if (decoder == nullptr || packet == nullptr || len == 0 || pcm == nullptr || max_frames == 0) return -1;
  if (len > static_cast<usize>(std::numeric_limits<opus_int32>::max())) return -1;
  if (max_frames > static_cast<usize>(std::numeric_limits<int>::max())) return -1;
  const int frames = opus_decode_float(static_cast<OpusDecoder*>(decoder), packet, static_cast<opus_int32>(len), pcm,
                                       static_cast<int>(max_frames), 0);
  return frames >= 0 ? static_cast<i32>(frames) : -1;
}

void Decoder::reset_handle(void* next, u32 channels) noexcept {
  if (handle_ != nullptr) destroy_decoder(handle_);
  handle_ = next;
  channels_ = channels;
}

std::optional<Decoder> Decoder::create(u32 channels) noexcept {
  void* const raw = create_decoder(channels);
  if (raw == nullptr) return std::nullopt;
  return Decoder(raw, channels);
}

bool Decoder::reset() noexcept { return reset_decoder(handle_); }

std::optional<usize> Decoder::decode(std::span<const u8> packet, std::span<f32> pcm) noexcept {
  if (handle_ == nullptr || channels_ == 0 || packet.empty()) return std::nullopt;
  const usize max_frames = pcm.size() / channels_;
  if (max_frames == 0) return std::nullopt;
  const i32 frames = decode_packet(handle_, packet.data(), packet.size(), pcm.data(), max_frames);
  if (frames < 0) return std::nullopt;
  return static_cast<usize>(frames);
}

namespace detail {

void Encoder::reset_handle(void* next, u32 channels) noexcept {
  if (handle_ != nullptr) opus_encoder_destroy(static_cast<OpusEncoder*>(handle_));
  handle_ = next;
  channels_ = channels;
}

std::optional<Encoder> Encoder::create(u32 channels) noexcept {
  if (channels < 1 || channels > 2) return std::nullopt;
  int err = OPUS_OK;
  OpusEncoder* const enc =
      opus_encoder_create(static_cast<opus_int32>(kSampleRate), static_cast<int>(channels), OPUS_APPLICATION_AUDIO, &err);
  if (err != OPUS_OK || enc == nullptr) {
    if (enc != nullptr) opus_encoder_destroy(enc);
    return std::nullopt;
  }
  return Encoder(enc, channels);
}

std::optional<usize> Encoder::encode(std::span<const f32> pcm, usize frame_size, std::span<u8> out) noexcept {
  if (handle_ == nullptr || channels_ == 0 || frame_size == 0 || out.empty()) return std::nullopt;
  if (pcm.size() < frame_size * channels_) return std::nullopt;
  if (frame_size > static_cast<usize>(std::numeric_limits<int>::max())) return std::nullopt;
  if (out.size() > static_cast<usize>(std::numeric_limits<opus_int32>::max())) return std::nullopt;
  const opus_int32 n = opus_encode_float(static_cast<OpusEncoder*>(handle_), pcm.data(), static_cast<int>(frame_size),
                                         out.data(), static_cast<opus_int32>(out.size()));
  if (n < 0) return std::nullopt;
  return static_cast<usize>(n);
}

}  // namespace detail

}  // namespace larp::opus

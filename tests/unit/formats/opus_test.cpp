#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include "check.h"
#include "larp/formats/opus.h"

#if defined(_WIN32)
#include "larp/hle/modules/apu.h"
#endif

using namespace larp;

namespace {

constexpr f32 kTwoPi = 6.28318530717958647692f;

std::vector<f32> make_tone(u32 channels, usize frame_offset, usize frames) {
  std::vector<f32> pcm(frames * channels);
  for (usize i = 0; i < frames; ++i) {
    const f32 t = static_cast<f32>(frame_offset + i) / static_cast<f32>(opus::kSampleRate);
    for (u32 c = 0; c < channels; ++c) {
      const f32 hz = 440.0f + 220.0f * static_cast<f32>(c);
      pcm[i * channels + c] = 0.4f * std::sin(t * kTwoPi * hz);
    }
  }
  return pcm;
}

std::vector<std::vector<u8>> encode_tone_packets(u32 channels, usize count, usize frame_size = 960) {
  auto enc = opus::detail::Encoder::create(channels);
  CHECK(enc.has_value());
  std::vector<std::vector<u8>> packets;
  if (!enc) return packets;
  packets.reserve(count);
  std::vector<u8> buf(4000);
  for (usize p = 0; p < count; ++p) {
    const auto pcm = make_tone(channels, p * frame_size, frame_size);
    const auto n = enc->encode(pcm, frame_size, buf);
    CHECK(n.has_value() && *n > 0);
    if (!n) break;
    packets.emplace_back(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(*n));
  }
  return packets;
}

}  // namespace

TEST(opus_create_rejects_invalid_channels) {
  CHECK(!opus::Decoder::create(0).has_value());
  CHECK(!opus::Decoder::create(3).has_value());
  CHECK(!opus::Decoder::create(8).has_value());
  CHECK(opus::create_decoder(0) == nullptr);
  CHECK(opus::create_decoder(3) == nullptr);

  auto mono = opus::Decoder::create(1);
  auto stereo = opus::Decoder::create(2);
  CHECK(mono.has_value() && mono->valid() && mono->channels() == 1);
  CHECK(stereo.has_value() && stereo->valid() && stereo->channels() == 2);
}

TEST(opus_round_trip_mono_and_stereo) {
  for (const u32 channels : {1u, 2u}) {
    const auto packets = encode_tone_packets(channels, 12, 960);
    CHECK(packets.size() == 12);

    auto dec = opus::Decoder::create(channels);
    CHECK(dec.has_value());
    if (!dec) continue;

    std::vector<f32> pcm(opus::kMaxFrames * channels, 0.0f);
    f32 max_abs = 0.0f;
    for (const auto& pkt : packets) {
      const auto frames = dec->decode(pkt, pcm);
      CHECK(frames.has_value() && *frames == 960);
      if (!frames) break;
      for (usize i = 0; i < (*frames) * channels; ++i) {
        CHECK(std::isfinite(pcm[i]));
        max_abs = std::max(max_abs, std::fabs(pcm[i]));
      }
    }
    CHECK(max_abs > 0.1f && max_abs < 1.5f);
    CHECK(dec->reset());

    // After reset, decoding the first packet again succeeds.
    const auto after_reset = dec->decode(packets.front(), pcm);
    CHECK(after_reset.has_value() && *after_reset == 960);
  }
}

TEST(opus_frame_sizes) {
  for (const usize frame_size : {usize{120}, usize{240}, usize{480}, usize{960}, usize{1920}, usize{2880}}) {
    const auto packets = encode_tone_packets(2, 3, frame_size);
    CHECK(packets.size() == 3);
    auto dec = opus::Decoder::create(2);
    CHECK(dec.has_value());
    if (!dec) continue;
    std::vector<f32> pcm(opus::kMaxFrames * 2, 0.0f);
    for (const auto& pkt : packets) {
      const auto frames = dec->decode(pkt, pcm);
      CHECK(frames.has_value() && *frames == frame_size);
    }
  }
}

TEST(opus_rejects_bad_and_empty_packets) {
  auto dec = opus::Decoder::create(2);
  CHECK(dec.has_value());
  if (!dec) return;

  std::vector<f32> pcm(opus::kMaxFrames * 2, 0.0f);
  CHECK(!dec->decode({}, pcm).has_value());

  // Code 3 with a frame count of zero (RFC 6716 3.2.5) is invalid.
  constexpr std::array<u8, 2> kBad = {0x03, 0x00};
  CHECK(!dec->decode(kBad, pcm).has_value());
  CHECK(opus::decode_packet(nullptr, kBad.data(), kBad.size(), pcm.data(), opus::kMaxFrames) < 0);
  CHECK(!opus::reset_decoder(nullptr));

  // Reset and decode a valid packet after the failure.
  CHECK(dec->reset());
  const auto packets = encode_tone_packets(2, 1, 960);
  CHECK(packets.size() == 1);
  const auto ok = dec->decode(packets.front(), pcm);
  CHECK(ok.has_value() && *ok == 960);
}

#if defined(_WIN32)
TEST(opus_through_xapu) {
  namespace apu = larp::hle::apu;
  struct RestoreDecoder {
    ~RestoreDecoder() { apu::set_decoder({}); }
  } restore;

  apu::set_decoder(apu::Decoder{
      .create = &opus::create_decoder,
      .destroy = &opus::destroy_decoder,
      .reset = &opus::reset_decoder,
      .decode = &opus::decode_packet,
  });
  CHECK(apu::has_decoder());

  const apu::ConnectInput input{apu::kDecodeOpus, 4, 4, 1 << 20, 0, 0};
  apu::ConnectOutput output{};
  apu::Connection* connection = nullptr;
  CHECK(apu::XApuConnect(&input, &output, &connection) == 0);
  if (connection == nullptr) return;

  u8* const memory = static_cast<u8*>(output.memory);
  u8* const packet_at = memory;
  u8* const pcm_at = memory + (64 << 10);

  for (u32 stream = 0; stream < 2; ++stream) {
    const u32 channels = stream + 1;
    apu::Activate activate{};
    activate.id = apu::CommandId{apu::kActivate, stream, 0, 0, 0};
    activate.channels = channels;
    apu::ApuResult result{};
    CHECK(apu::XApuEnqueueCommand(connection, &activate.id, nullptr) == 0);
    CHECK(apu::XApuDequeueResult(connection, &result) == 0 && result.error == 0);

    const auto packets = encode_tone_packets(channels, 6, 960);
    f32 max_abs = 0.0f;
    for (u32 n = 0; n < packets.size(); ++n) {
      std::memcpy(packet_at, packets[n].data(), packets[n].size());
      apu::Process process{};
      process.id = apu::CommandId{apu::kProcess, stream, n + 1, 0, n};
      process.frame_count = static_cast<u32>(apu::kMaxFrames);
      process.input = packet_at;
      process.input_length = static_cast<u32>(packets[n].size());
      process.output = pcm_at;
      process.output_length = static_cast<u32>(apu::kMaxFrames * channels * sizeof(f32));
      CHECK(apu::XApuEnqueueCommand(connection, &process.id, nullptr) == 0);
      CHECK(apu::XApuDequeueResult(connection, &result) == 0);
      CHECK(result.error == 0);
      CHECK(result.frames == 960);
      CHECK(result.output_length == 960 * channels * sizeof(f32));
      const auto* samples = reinterpret_cast<const f32*>(pcm_at);
      for (usize i = 0; i < usize{result.frames} * channels; ++i) {
        max_abs = std::max(max_abs, std::fabs(samples[i]));
      }
    }
    CHECK(max_abs > 0.1f);

    // Invalid packet fails with kBadPacket; reset recovers.
    packet_at[0] = 0x03;
    packet_at[1] = 0x00;
    apu::Process bad{};
    bad.id = apu::CommandId{apu::kProcess, stream, 99, 0, 99};
    bad.frame_count = static_cast<u32>(apu::kMaxFrames);
    bad.input = packet_at;
    bad.input_length = 2;
    bad.output = pcm_at;
    bad.output_length = static_cast<u32>(apu::kMaxFrames * channels * sizeof(f32));
    CHECK(apu::XApuEnqueueCommand(connection, &bad.id, nullptr) == 0);
    CHECK(apu::XApuDequeueResult(connection, &result) == 0 && result.error == apu::kBadPacket);

    apu::CommandId reset{apu::kReset, stream, 100, apu::kResetDecoder, 100};
    CHECK(apu::XApuEnqueueCommand(connection, &reset, nullptr) == 0);
    CHECK(apu::XApuDequeueResult(connection, &result) == 0 && result.error == 0);
  }

  CHECK(apu::XApuDisconnect(connection) == 0);
}
#endif

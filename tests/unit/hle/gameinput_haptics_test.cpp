#include "larp/hle/modules/gameinput/haptics.h"

#include <array>
#include <chrono>
#include <cmath>
#include <expected>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "check.h"

using namespace larp;
using namespace larp::hle::gameinput::haptics;

TEST(gameinput_haptics_ring_keeps_order_and_drops_oldest) {
  Ring r(4);
  const std::array<float, 3> l1 = {1.0f, 2.0f, 3.0f};
  const std::array<float, 3> r1 = {-1.0f, -2.0f, -3.0f};
  r.push(l1, r1);
  const std::array<float, 2> l2 = {4.0f, 5.0f};
  const std::array<float, 2> r2 = {-4.0f, -5.0f};
  r.push(l2, r2);
  CHECK(r.dropped == 1);
  CHECK(r.frames == 2);
  CHECK(r.peak == 5.0f);

  std::array<std::array<float, 2>, 8> out{};
  CHECK(r.pop_into(out) == 4);
  CHECK(out[0] == (std::array<float, 2>{2.0f, -2.0f}));
  CHECK(out[1] == (std::array<float, 2>{3.0f, -3.0f}));
  CHECK(out[2] == (std::array<float, 2>{4.0f, -4.0f}));
  CHECK(out[3] == (std::array<float, 2>{5.0f, -5.0f}));
  CHECK(r.pop_into(out) == 0);

  const std::array<float, 3> zeros = {0.0f, 0.0f, 0.0f};
  r.push(l1, zeros);
  r.trim(1);
  CHECK(r.pop_into(out) == 1);
  CHECK(out[0] == (std::array<float, 2>{3.0f, 0.0f}));
}

TEST(gameinput_haptics_interleaves_on_channels_3_and_4) {
  const std::array<std::array<float, 2>, 2> frames = {{{0.1f, -0.2f}, {0.5f, 0.9f}}};
  std::array<float, 8> out{};
  out.fill(9.0f);
  interleave(frames, 2.0f, 4, out);
  CHECK(out[0] == 0.0f);
  CHECK(out[1] == 0.0f);
  CHECK(std::fabs(out[2] - 0.2f) < 1e-6f);
  CHECK(std::fabs(out[3] - (-0.4f)) < 1e-6f);
  CHECK(out[4] == 0.0f);
  CHECK(out[5] == 0.0f);
  CHECK(out[6] == 1.0f);
  CHECK(out[7] == 1.0f);

  // Fewer than 4 channels: nothing is played.
  std::array<float, 4> out2{};
  out2.fill(9.0f);
  interleave(frames, 1.0f, 2, out2);
  for (float v : out2) CHECK(v == 0.0f);
}

TEST(gameinput_haptics_endpoint_names_and_selection) {
  CHECK(is_dualsense_endpoint("Speakers (DualSense Wireless Controller)"));
  CHECK(is_dualsense_endpoint("Speakers (Wireless Controller)"));
  CHECK(!is_dualsense_endpoint("Speakers (Realtek(R) Audio)"));

  std::vector<std::pair<u32, std::string>> candidates = {
      {0, "Speakers (Realtek(R) Audio)"},
      {1, "Speakers (Wireless Controller)"},
      {2, "Headset (Wireless Controller)"},
      {3, "Speakers (DualSense Wireless Controller)"},
  };
  bool probed_non_dualsense = false;
  auto picked = select_endpoint(
      std::move(candidates),
      [&](u32 id, std::string_view) -> std::expected<u16, const char*> {
        if (id == 1) return std::unexpected("AUDCLNT_E_DEVICE_INVALIDATED");
        if (id == 2) return u16{2};
        if (id == 3) return u16{4};
        probed_non_dualsense = true;
        return std::unexpected("unexpected");
      });
  CHECK(!probed_non_dualsense);
  CHECK(picked.has_value());
  CHECK(picked->first == 3);
  CHECK(picked->second == "Speakers (DualSense Wireless Controller)");

  std::vector<std::pair<u32, std::string>> none_candidates = {
      {10, "Speakers (Wireless Controller)"},
      {11, "Headset (DualSense Wireless Controller)"},
  };
  auto none = select_endpoint(
      std::move(none_candidates),
      [](u32 id, std::string_view) -> std::expected<u16, const char*> {
        if (id == 10) return std::unexpected("unavailable");
        return u16{2};
      });
  CHECK(!none.has_value());
}

TEST(gameinput_haptics_env_parser_trims_whitespace) {
  CHECK(parse_haptics_setting(std::nullopt) == HapticsSetting::Auto);
  CHECK(parse_haptics_setting("") == HapticsSetting::Auto);
  CHECK(parse_haptics_setting("   ") == HapticsSetting::Auto);
  CHECK(parse_haptics_setting("0") == HapticsSetting::Off);
  CHECK(parse_haptics_setting("0 ") == HapticsSetting::Off);
  CHECK(parse_haptics_setting(" off ") == HapticsSetting::Off);
  CHECK(parse_haptics_setting("FALSE") == HapticsSetting::Off);
  CHECK(parse_haptics_setting("1") == HapticsSetting::ForceOn);
  CHECK(parse_haptics_setting("1 ") == HapticsSetting::ForceOn);
  CHECK(parse_haptics_setting(" true ") == HapticsSetting::ForceOn);
}

TEST(gameinput_haptics_live_gain_updates_and_clamps) {
  set_gain_db(0.0f);
  CHECK(std::fabs(gain_linear() - 1.0f) < 1e-5f);
  set_gain_db(6.0f);
  CHECK(std::fabs(gain_linear() - 1.995262f) < 1e-4f);
  set_gain_db(100.0f);
  const float max_scale = std::pow(10.0f, 24.0f / 20.0f);
  CHECK(std::fabs(gain_linear() - max_scale) < 1e-4f);
  set_gain_db(-100.0f);
  const float min_scale = std::pow(10.0f, -24.0f / 20.0f);
  CHECK(std::fabs(gain_linear() - min_scale) < 1e-5f);
  set_gain_db(std::numeric_limits<float>::quiet_NaN());
  set_gain_db(std::numeric_limits<float>::infinity());
  CHECK(std::fabs(gain_linear() - min_scale) < 1e-5f);
}

#ifdef _WIN32
TEST(gameinput_haptics_wake_player_interrupts_retry_wait) {
  const u64 seq = wake_seq();
  std::thread waker([]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    wake_player();
  });
  const auto started = std::chrono::steady_clock::now();
  wait_for_retry(seq, std::chrono::seconds(3));
  const auto elapsed = std::chrono::steady_clock::now() - started;
  waker.join();
  CHECK(elapsed < std::chrono::milliseconds(500));
}
#endif

#include <vector>

#include "check.h"
#include "larp/hle/spatial_fallback.h"

using namespace larp;
namespace sf = larp::hle::spatial_fallback;

namespace {

sf::CandidateInfo cand(usize index, const char* id, const char* name, std::optional<u32> form_factor,
                       bool spatial_ok, u32 format_count) {
  return sf::CandidateInfo{
      .index = index,
      .id = std::string(id),
      .friendly_name = std::string(name),
      .form_factor = form_factor,
      .spatial_ok = spatial_ok,
      .format_count = format_count,
  };
}

}  // namespace

TEST(spatial_fallback_skips_failed_virtual_sonar_and_ranks_physical_endpoints_first) {
  const std::vector<sf::CandidateInfo> candidates = {
      cand(0, "{sonar-game}", "SteelSeries Sonar - Gaming", 10, true, 4),
      cand(1, "{vb-cable}", "CABLE Input (VB-Audio)", 10, false, 0),
      cand(2, "{sonar-chat}", "SteelSeries Sonar - Chat", 10, true, 8),
      cand(3, "{hdmi}", "NVIDIA High Definition Audio", 9, true, 4),
      cand(4, "{speakers}", "Speakers (Realtek Audio)", 1, true, 2),
      cand(5, "{headset}", "Headphones (Arctis Nova Pro)", 3, true, 2),
      cand(6, "{empty}", "Empty Spatial", 5, true, 0),
  };

  const auto order = sf::rank_fallback_candidates(candidates, "{SONAR-GAME}");
  CHECK(order == (std::vector<usize>{5, 4, 3, 2}));
}

TEST(spatial_fallback_ties_within_same_form_factor_prefer_higher_format_count_then_index) {
  const std::vector<sf::CandidateInfo> candidates = {
      cand(0, "{hp-a}", "Headphones A", 3, true, 2),
      cand(1, "{hp-b}", "Headset B", 5, true, 6),
      cand(2, "{hp-c}", "Headphones C", 3, true, 6),
  };
  const auto order = sf::rank_fallback_candidates(candidates, std::nullopt);
  CHECK(order == (std::vector<usize>{1, 2, 0}));
}

TEST(spatial_fallback_headphones_flag_matches_form_factor_or_preserves_original) {
  CHECK(sf::headphones_flag_for_form_factor(3, 0) == 1);
  CHECK(sf::headphones_flag_for_form_factor(5, 0) == 1);
  CHECK(sf::headphones_flag_for_form_factor(1, 1) == 0);
  CHECK(sf::headphones_flag_for_form_factor(9, 1) == 0);
  CHECK(sf::headphones_flag_for_form_factor(10, 1) == 1);
  CHECK(sf::headphones_flag_for_form_factor(std::nullopt, 0) == 0);
}

TEST(spatial_fallback_force_stereo_retry_restores_on_failure_and_keeps_on_success) {
  u8 flag = 0;

  const u32 r_fail = sf::retry_with_force_stereo(&flag, [&] {
    CHECK(flag == 1);
    return 0u;
  });
  CHECK(r_fail == 0);
  CHECK(flag == 0);

  const u32 r_ok = sf::retry_with_force_stereo(&flag, [&] {
    CHECK(flag == 1);
    return 1u;
  });
  CHECK(r_ok == 1);
  CHECK(flag == 1);

  bool called = false;
  const u32 r_skip = sf::retry_with_force_stereo(&flag, [&] {
    called = true;
    return 1u;
  });
  CHECK(r_skip == 0);
  CHECK(!called);
  CHECK(flag == 1);

  const u32 r_null = sf::retry_with_force_stereo(nullptr, [] { return 1u; });
  CHECK(r_null == 0);
}

TEST(spatial_fallback_step_summary_never_reports_fake_zero_hresult) {
  using sf::detail::SpatialStep;
  using sf::detail::SpatialStepKind;

  const SpatialStep s1{SpatialStepKind::ActivateFailed, 0x88890008u, 0};
  CHECK(s1.step_name() == "Activate(ISpatialAudioClient)");
  CHECK(s1.hresult() == 0x88890008u && s1.formats() == 0 && !s1.ready());

  const SpatialStep s2{SpatialStepKind::GetFormatFailed, 0x80070057u, 0};
  CHECK(s2.step_name() == "IAudioFormatEnumerator::GetFormat(0)");
  CHECK(s2.hresult() == 0x80070057u);

  const SpatialStep s3{SpatialStepKind::FormatUnsupported, 0x88890008u, 0};
  CHECK(s3.step_name() == "ISpatialAudioClient::IsAudioObjectFormatSupported");
  CHECK(s3.hresult() == 0x88890008u);

  const SpatialStep s4{SpatialStepKind::EmptyFormats, 0, 0};
  CHECK(s4.step_name() == "IAudioFormatEnumerator::GetCount(0)");
  CHECK(!s4.hresult().has_value() && !s4.ready());

  const SpatialStep s5{SpatialStepKind::PostFormatStage, 0, 4};
  CHECK(!s5.hresult().has_value());
  CHECK(s5.formats() == 4 && s5.ready());
  CHECK(s5.step_name().find("unavailable") != std::string_view::npos);
}

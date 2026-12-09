#ifdef _WIN32

#include "larp/hle/sound_class.h"

#include "check.h"

using namespace larp;
using namespace larp::hle::sound_class;

TEST(sound_class_pacing_detects_light_short_sleep_loop) {
  PacingDetector d;
  u64 now = 1'000'000;
  // 200 us work + 1800 us sleep -> 10% busy (< 30%), 1 ms requested sleep.
  for (u32 i = 0; i < kPacingThreshold - 1; ++i) {
    const u64 before = now + 200'000;
    const u64 after = before + 1'800'000;
    CHECK(!d.observe(1, before, after));
    now = after;
  }
  const u64 before = now + 200'000;
  const u64 after = before + 1'800'000;
  CHECK(d.observe(2, before, after));
  CHECK(d.decided);
  // Once decided, never fires again.
  CHECK(!d.observe(1, after + 100'000, after + 1'900'000));
}

TEST(sound_class_pacing_rejects_busy_threads) {
  PacingDetector d;
  u64 now = 1'000'000;
  // 1000 us work + 1000 us sleep -> 50% busy (>= 30%).
  for (u32 i = 0; i < kPacingThreshold * 2; ++i) {
    const u64 before = now + 1'000'000;
    const u64 after = before + 1'000'000;
    CHECK(!d.observe(1, before, after));
    now = after;
  }
  CHECK(!d.decided);
}

TEST(sound_class_pacing_resets_on_zero_or_long_sleep) {
  PacingDetector d;
  u64 now = 1'000'000;
  for (u32 i = 0; i < kPacingThreshold - 5; ++i) {
    const u64 before = now + 100'000;
    const u64 after = before + 1'900'000;
    CHECK(!d.observe(1, before, after));
    now = after;
  }
  // A 10 ms sleep resets the streak.
  CHECK(!d.observe(10, now + 100'000, now + 10'100'000));
  CHECK(d.short_sleeps == 0);
  now += 10'100'000;
  // Sleep(0) also resets.
  CHECK(!d.observe(1, now + 100'000, now + 1'100'000));
  CHECK(d.short_sleeps == 1);
  CHECK(!d.observe(0, now + 1'200'000, now + 1'200'000));
  CHECK(d.short_sleeps == 0);
}

#endif

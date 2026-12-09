#include "larp/loader/ps5_rumble.h"

#include <cmath>
#include <limits>

#include "check.h"

using namespace larp::ps5_rumble;

TEST(loader_ps5_rumble_split_curve) {
  {
    const auto [l, s] = split(0.0f);
    CHECK(l == 0.0f && s == 0.0f);
  }
  {
    const auto [l, s] = split(-1.0f);
    CHECK(l == 0.0f && s == 0.0f);
  }
  {
    const auto [l, s] = split(std::numeric_limits<float>::quiet_NaN());
    CHECK(l == 0.0f && s == 0.0f);
  }
  {
    const auto [l, s] = split(0.05f);
    CHECK(l == 0.0f);
    CHECK(std::fabs(s - 0.708333f) < 1e-4f);
  }
  {
    const auto [l, s] = split(0.5f);
    CHECK(std::fabs(l - 0.5375f) < 1e-6f);
    CHECK(s == 0.0f);
  }
  {
    const auto [l, s] = split(2.0f);
    CHECK(std::fabs(l - 1.0f) < 1e-6f);
    CHECK(s == 1.0f);
  }
}

TEST(loader_ps5_rumble_set_active_toggles) {
  set_active(false);
  CHECK(!active());
  set_active(true);
  CHECK(active());
  set_active(false);
  CHECK(!active());
}

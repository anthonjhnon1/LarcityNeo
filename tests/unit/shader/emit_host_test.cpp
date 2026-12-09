#include "larp/shader/emit/host.h"

#ifdef _WIN32

#include <mutex>

#include "check.h"

using namespace larp::shader::emit::host;

TEST(shader_emit_host_warp_builds_stub_graphics_pipeline) {
  std::lock_guard<std::mutex> guard(gpu_test_lock());
  auto host = Host::create(/*force_warp=*/true);
  CHECK(host.has_value());

  const auto ps = stub_ps();
  const auto vs = stub_vs(ps);
  CHECK(vs.has_value());

  auto built = host->pipeline(*vs, ps);
  CHECK(built.has_value());
  CHECK(static_cast<bool>(built->first));
  CHECK(static_cast<bool>(built->second));
}

#endif

// rootsize.rs: a size a setter stored, carried to the next bind of its kind
// on its thread at that address, in its frame or the next, and used up.
#include <optional>
#include <thread>

#include "check.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/list.h"
#include "larp/gpu/rootsize.h"

using namespace larp;
namespace rs = larp::gpu::rootsize;
namespace fr = larp::gpu::frame;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

void begin_frame() {
  u64 token = 0;
  CHECK(fr::wait(nullptr, fr::kOrigin, 1000, nullptr, 0, &token) == fr::kOk);
}

}  // namespace

TEST(gpu_rootsize_sizes_carried_to_the_bind) {
  rs::detail::reset();
  fr::detail::reset();
  CHECK(fr::set_interval(nullptr, nullptr, 1000, 1, 0) == fr::kOk);
  const u64 a = 0x2'0000'1000, b = 0x2'0000'8000;
  // Without the hooks: nothing.
  rs::learned(false, a, 256);
  CK(!rs::bound(false, false, 0, a));
  rs::hooked();
  // Taken once, by the bind of its kind at its address.
  rs::learned(false, a, 256);
  CK(!rs::bound(true, false, 0, a) && !rs::bound(false, false, 0, b));
  CK(rs::bound(false, false, 3, a) == std::optional<u64>(256));
  CK(!rs::bound(false, false, 3, a));
  // The kinds apart; a later store over an earlier one.
  rs::learned(true, a, 64);
  rs::learned(false, a, 32);
  rs::learned(false, b, 48);
  CK(rs::bound(true, false, 0, a) == std::optional<u64>(64));
  CK(!rs::bound(false, false, 0, a) && rs::bound(false, false, 0, b) == std::optional<u64>(48));
  // Never for an unordered access view or address 0 (not used up then);
  // address 0 is not stored; a size of 0 is used up and none.
  rs::learned(false, a, 16);
  CK(!rs::bound(false, true, 0, a) && rs::bound(false, false, 0, a) == std::optional<u64>(16));
  rs::learned(false, 0, 16);
  CK(!rs::bound(false, false, 0, 0));
  rs::learned(false, a, 0);
  CK(!rs::bound(false, false, 0, a));
  rs::learned(false, a, 8);
  CK(!rs::bound(false, false, 0, 0) && rs::bound(false, false, 0, a) == std::optional<u64>(8));
  // The same frame or the next, not later (and not used up when too old).
  rs::learned(false, a, 99);
  begin_frame();
  CK(rs::bound(false, false, 0, a) == std::optional<u64>(99));
  rs::learned(false, a, 77);
  begin_frame();
  begin_frame();
  CK(!rs::bound(false, false, 0, a));
  // Another thread's store is not this thread's.
  std::thread([&] { rs::learned(false, b, 5); }).join();
  CK(!rs::bound(false, false, 0, b));
  // install(): list's hook answers as bound does.
  const auto before = gpu::list::list_hooks();
  rs::install();
  const auto h = gpu::list::list_hooks();
  REQUIRE(h.rootsize_bound != nullptr);
  rs::learned(true, b, 12);
  CK(h.rootsize_bound(true, false, 1, b) == std::optional<u64>(12) && !h.rootsize_bound(true, false, 1, b));
  gpu::list::set_list_hooks(before);
  rs::detail::reset();
  fr::detail::reset();
}

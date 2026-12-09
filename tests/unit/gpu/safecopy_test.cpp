// safecopy.rs: reads of title memory in place: a committed heap with
// nothing asked, views the runtime mapped, the guards' rule, each way to the
// kernel counted; the vectored backstop on a page that is not there; and
// a step's first read.
#include <windows.h>

#include <cstring>
#include <vector>

#include "check.h"
#include "larp/gpu/heapfeed.h"
#include "larp/gpu/regions.h"
#include "larp/gpu/safecopy.h"
#include "larp/gpu/titleviews.h"

using namespace larp;
namespace sc = larp::gpu::safecopy;
namespace tv = larp::gpu::titleviews;
namespace rg = larp::gpu::regions;
namespace how = larp::gpu::safecopy::how;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

int g_held = 0, g_let_go = 0;
bool g_changing = false;
u8 g_why = 0;
int g_token = 0;

void* reading_now(usize, usize) {
  if (g_changing) return nullptr;
  ++g_held;
  return &g_token;
}
void reading_done(void* held) {
  if (held == &g_token) ++g_let_go;
}
u8 read_only_why(usize, usize) { return g_why; }

}  // namespace

TEST(gpu_safecopy_reads_in_place_and_through_the_kernel) {
  constexpr usize kBlock = tv::kAliasBlock;
  // Three blocks of ours: the first two committed, the third reserved only.
  auto* const mem = static_cast<u8*>(VirtualAlloc(nullptr, 3 * kBlock, MEM_RESERVE, PAGE_NOACCESS));
  REQUIRE(mem != nullptr);
  REQUIRE(VirtualAlloc(mem, 2 * kBlock, MEM_COMMIT, PAGE_READWRITE) == mem);
  for (usize i = 0; i < 2 * kBlock; ++i) mem[i] = static_cast<u8>(i * 7 + 3);
  const usize at = reinterpret_cast<usize>(mem);
  std::vector<u8> dst(kBlock);
  (void)sc::take_not_in_place();
  tv::detail::reset();
  rg::detail::reset();
  g_held = g_let_go = 0;
  g_changing = false;
  g_why = 0;

  // No hooks: no hold can be had, the kernel reads.
  sc::set_safecopy_hooks({});
  CK(!sc::read(mem, dst.data(), 64));
  sc::set_safecopy_hooks(sc::SafecopyHooks{reading_now, reading_done, read_only_why});

  // Views show it: in place, held and let go.
  tv::detail::map(at, 2 * kBlock, 1, 0);
  {
    const sc::Step step;
    CK(step.how() == how::kNone);
    std::memset(dst.data(), 0, dst.size());
    CK(sc::read(mem + 100, dst.data(), 4000));
    CK(std::memcmp(dst.data(), mem + 100, 4000) == 0 && step.how() == how::kViews);
    // Only a step's first read is noted.
    g_changing = true;
    CK(!sc::read(mem, dst.data(), 8));
    CK(step.how() == how::kViews);
  }
  CK(g_held == 1 && g_let_go == 1);

  // The runtime changing the mapping: the kernel reads.
  {
    const sc::Step step;
    CK(!sc::read(mem, dst.data(), 16));
    CK(step.how() == how::kChanging);
  }
  g_changing = false;

  // Not shown whole: the guards' rule. Read-only by their hand: in place;
  // else each why counted.
  tv::detail::reset();
  {
    const sc::Step step;
    g_why = 0;
    CK(sc::read(mem + kBlock, dst.data(), 512) && std::memcmp(dst.data(), mem + kBlock, 512) == 0);
    CK(step.how() == how::kGuards);
  }
  for (const u8 why : {u8{1}, u8{2}, u8{3}}) {
    const sc::Step step;
    g_why = why;
    CK(!sc::read(mem, dst.data(), 32));
    CK(step.how() == how::kNotShown);
  }
  const auto counts = sc::take_not_in_place();
  // 2 changing (no hold to be had once, the runtime changing twice), 3, 4,
  // 5 once each, by bytes read.
  CK(counts[2][0] == 3 && counts[2][1] == 64 + 8 + 16 && counts[3][0] == 1 && counts[4][0] == 1 && counts[5][0] == 1 &&
     counts[5][1] == 32 && counts[0][0] == 0);
  CK(sc::take_not_in_place()[2][0] == 0);

  // A heap committed at its reservation: in place with nothing asked.
  g_held = g_let_go = 0;
  g_why = 3;
  g_changing = true;
  rg::reserved(at, 3 * kBlock, 0x2000'3000, 0x283, 0x2404, false);
  {
    const sc::Step step;
    CK(sc::read(mem + 8, dst.data(), 1000) && std::memcmp(dst.data(), mem + 8, 1000) == 0);
    CK(step.how() == how::kHeaps && g_held == 0);
    // The backstop: a page of it not there faults, and the copy says so.
    const sc::Step again;
    CK(!sc::read(mem + 2 * kBlock - 16, dst.data(), 64));
    CK(again.how() == how::kFaulted);
  }
  rg::detail::reset();

  // copy_known: nothing asked; a fault is the answer.
  CK(sc::copy_known(mem + 5, dst.data(), 200) && std::memcmp(dst.data(), mem + 5, 200) == 0);
  CK(!sc::copy_known(mem + 2 * kBlock, dst.data(), 1));

  // install(): heapfeed's hook copies as copy_known does.
  const auto before = gpu::heapfeed::heapfeed_hooks();
  sc::install();
  const auto h = gpu::heapfeed::heapfeed_hooks();
  REQUIRE(h.safecopy_copy_known != nullptr);
  CK(h.safecopy_copy_known(mem + 9, dst.data(), 9) && std::memcmp(dst.data(), mem + 9, 9) == 0);
  CK(!h.safecopy_copy_known(mem + 2 * kBlock + 1, dst.data(), 1));
  gpu::heapfeed::set_heapfeed_hooks(before);

  sc::set_safecopy_hooks({});
  tv::detail::reset();
  VirtualFree(mem, 0, MEM_RELEASE);
}

// fillclose.rs: table constant fills from the transient pool held for the
// list's close and done then; every other fill left to the submission.
#include <cstring>
#include <vector>

#include "check.h"
#include "larp/gpu/fillclose.h"
#include "larp/gpu/regions.h"

using namespace larp;
namespace fc = larp::gpu::fillclose;
namespace rg = larp::gpu::regions;
using From = larp::gpu::list::StepFrom;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

// The transient pool: the one reservation labelled GPU execute-read.
constexpr usize kPool = 0x1100'0000, kPoolLen = 0x100'0000;
constexpr u64 kGraphicsHeap = 0x27;
constexpr u32 kGpuExecuteRead = 0x8000;

struct Copy {
  usize dst, src, len;
};
std::vector<Copy> g_copies;

}  // namespace

TEST(gpu_fillclose_fills_held_for_the_close) {
  rg::detail::reset();
  rg::reserved(kPool, kPoolLen, 0x2000, kGraphicsHeap, kGpuExecuteRead | 0x404, false);
  g_copies.clear();
  fc::set_fillclose_hooks(fc::FillcloseHooks{.host_copy_mapped = [](u8* dst, const u8* src, usize len) {
    g_copies.push_back({reinterpret_cast<usize>(dst), reinterpret_cast<usize>(src), len});
  }});
  fc::AtClose at;
  CK(at.is_empty());
  at.run(true);
  CK(g_copies.empty());
  // Only a table's fill, only from the pool, only whole in it.
  CK(at.hold(0x10, kPool + 0x100, 0x40, From::FillTable));
  CK(!at.hold(0x20, kPool + 0x100, 0x40, From::FillRoot) && !at.hold(0x20, kPool, 0x40, From::CopyRegion) &&
     !at.hold(0x20, kPool, 0x40, From::FillUpload));
  CK(!at.hold(0x20, kPool - 0x10, 0x40, From::FillTable) && !at.hold(0x20, kPool + kPoolLen - 0x10, 0x20, From::FillTable));
  CK(!at.hold(0x20, 0x5000'0000, 0x40, From::FillTable));
  CK(at.hold(0x30, kPool + kPoolLen - 0x20, 0x20, From::FillTable) && !at.is_empty() && at.fills().size() == 2);
  // Done at the close, in order, then emptied.
  at.run(true);
  CK(g_copies.size() == 2 && g_copies[0].dst == 0x10 && g_copies[0].src == kPool + 0x100 && g_copies[0].len == 0x40 &&
     g_copies[1].dst == 0x30 && g_copies[1].len == 0x20);
  CK(at.is_empty());
  // By the submission, for a list with no close: the same.
  CK(at.hold(0x50, kPool, 8, From::FillTable));
  at.run(false);
  CK(g_copies.size() == 3 && at.is_empty());
  // Reused: emptied; a large one lets its memory go.
  for (usize i = 0; i < 20'000; ++i) (void)at.hold(i, kPool + i, 1, From::FillTable);
  at.reuse();
  CK(at.is_empty());
  (void)at.hold(1, kPool, 1, From::FillTable);
  at.reuse();
  CK(at.is_empty());
  // No hook: nothing copied, the fills let go.
  fc::set_fillclose_hooks({});
  (void)at.hold(1, kPool, 1, From::FillTable);
  at.run(true);
  CK(at.is_empty() && g_copies.size() == 3);
  rg::detail::reset();
}

TEST(gpu_fillclose_a_fill_copies_the_pages_that_are_there) {
  // The hook as host.rs's copy_mapped does it on readable memory: the fill
  // lands in the list's scratch memory.
  rg::detail::reset();
  std::vector<u8> pool(256), scratch(64, 0);
  for (usize i = 0; i < pool.size(); ++i) pool[i] = static_cast<u8>(i);
  const usize base = reinterpret_cast<usize>(pool.data());
  rg::reserved(base, pool.size(), 0x2000, kGraphicsHeap, kGpuExecuteRead | 0x404, false);
  fc::set_fillclose_hooks(fc::FillcloseHooks{.host_copy_mapped = [](u8* dst, const u8* src, usize len) { std::memcpy(dst, src, len); }});
  fc::AtClose at;
  CK(at.hold(reinterpret_cast<usize>(scratch.data()), base + 100, 64, From::FillTable));
  at.run(true);
  CK(std::memcmp(scratch.data(), pool.data() + 100, 64) == 0);
  fc::set_fillclose_hooks({});
  rg::detail::reset();
}

// wcdemand.rs: the write-combined heap committed as it is used, on a real
// reservation of ours.
#include <windows.h>

#include "check.h"
#include "larp/gpu/wcdemand.h"

using namespace larp;
namespace wc = larp::gpu::wcdemand;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

constexpr usize kP = wc::kPage;

bool committed(usize at) {
  MEMORY_BASIC_INFORMATION info{};
  return VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof info) != 0 && info.State == MEM_COMMIT;
}

}  // namespace

TEST(gpu_wcdemand_spans) {
  CK(wc::detail::commit_span(0x10'0010, 0) == std::pair<usize, usize>{0x10'0000, 0x10'1000});
  CK(wc::detail::commit_span(0x10'0ff0, 0x20) == std::pair<usize, usize>{0x10'0000, 0x10'2000});
  CK(wc::detail::commit_span(0x10'1000, 0x1000) == std::pair<usize, usize>{0x10'1000, 0x10'2000});
  // Alone: every page it touched.
  CK(wc::detail::free_span(0x10'0800, 0x2000, 0, ~usize{0}) == std::pair<usize, usize>{0x10'0000, 0x10'3000});
  // A neighbour below ending in its first page, one above starting in its
  // last: those pages stay.
  CK(wc::detail::free_span(0x10'0800, 0x2000, 0x10'0400, 0x10'2c00) == std::pair<usize, usize>{0x10'1000, 0x10'2000});
  // Inside one page shared both ways: nothing given back.
  const auto shared = wc::detail::free_span(0x10'0400, 0x100, 0x10'0100, 0x10'0800);
  CK(shared.first >= shared.second);
  // A neighbour ending exactly on a page boundary takes nothing of it.
  CK(wc::detail::free_span(0x10'1000, 0x1000, 0x10'1000, ~usize{0}) == std::pair<usize, usize>{0x10'1000, 0x10'2000});
}

TEST(gpu_wcdemand_commits_on_allocation_and_gives_back_on_free) {
  wc::detail::reset();
  // Not armed: no reservation is the heap's.
  CK(!wc::on_demand(0x2000'3000, 0x283, 0x2404));
  constexpr usize kAllocator = 0xa110c;
  wc::arm(kAllocator);
  CK(wc::on_demand(0x2000'3000, 0x283, 0x2404));
  CK(!wc::on_demand(0x2000'3000, 0x283, 0x04));
  gpu::hostmem::WcDemand f{};
  CK(!wc::figures(&f));

  constexpr usize kLen = 64 * kP;
  auto* const reservation = static_cast<u8*>(VirtualAlloc(nullptr, kLen, MEM_RESERVE, PAGE_READWRITE));
  REQUIRE(reservation != nullptr);
  const usize base = reinterpret_cast<usize>(reservation);
  wc::reserved(base, kLen, PAGE_READWRITE);
  CK(!committed(base));
  // A first reading: the per-frame figures from here count one frame (other
  // tests may have presented some before).
  REQUIRE(wc::figures(&f));

  // Two allocations sharing page 1.
  wc::allocated(kAllocator, base + 0x800, 0x1000);  // pages 0-1
  wc::allocated(kAllocator, base + 0x1c00, 0x1800);  // pages 1-3
  CK(committed(base) && committed(base + kP) && committed(base + 3 * kP) && !committed(base + 4 * kP));
  reservation[0x800] = 1;
  reservation[0x3000] = 2;
  // Another allocator's, an address outside the heap, and 0: nothing.
  wc::allocated(kAllocator + 1, base + 10 * kP, 16);
  wc::allocated(kAllocator, base + kLen + 16, 16);
  wc::allocated(kAllocator, 0, 16);
  CK(!committed(base + 10 * kP));
  REQUIRE(wc::figures(&f));
  CK(f.counts[0] == 2 * kP + 3 * kP && f.counts[1] == 5 * kP && f.counts[2] == 0 && f.counts[3] == 0);
  CK(f.a_frame[0] == 2.0);

  // The first goes: page 0 given back, page 1 kept for the second.
  wc::freeing(kAllocator, base + 0x800);
  CK(!committed(base) && committed(base + kP) && reservation[0x3000] == 2);
  // Freeing it again, or what was never allocated: nothing.
  wc::freeing(kAllocator, base + 0x800);
  wc::freeing(kAllocator, base + 9 * kP);
  // The second goes: all of it.
  wc::freeing(kAllocator, base + 0x1c00);
  CK(!committed(base + kP) && !committed(base + 3 * kP));
  REQUIRE(wc::figures(&f));
  CK(f.counts[0] == 0 && f.counts[1] == 5 * kP && f.a_frame[2] == 2.0 && f.a_frame[0] == 0.0);

  // An access outside a live allocation: the handler commits the page.
  reservation[20 * kP + 8] = 7;
  CK(committed(base + 20 * kP) && reservation[20 * kP + 8] == 7);
  const volatile u8* const read = reservation;
  (void)read[30 * kP];
  CK(committed(base + 30 * kP));
  REQUIRE(wc::figures(&f));
  CK(f.counts[2] == 2);

  wc::detail::reset();
  VirtualFree(reservation, 0, MEM_RELEASE);
}

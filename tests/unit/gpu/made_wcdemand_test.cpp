// made.rs (the line of host objects made, and the hooks it fills) and
// wcdemand.rs (the write-combined heap committed as it is used: its page
// arithmetic, and the commits, decommits and the handler on a reservation of
// the test's own). Neither Rust module has tests of its own.
#include <windows.h>

#include <array>
#include <format>
#include <source_location>
#include <string>

#include "check.h"
#include "larp/gpu/allocators.h"
#include "larp/gpu/heaps.h"
#include "larp/gpu/hostmem.h"
#include "larp/gpu/made.h"
#include "larp/gpu/texheap.h"
#include "larp/gpu/wcdemand.h"

using namespace larp;
namespace made = larp::gpu::made;
namespace wc = larp::gpu::wcdemand;
namespace wd = larp::gpu::wcdemand::detail;

namespace {

constexpr std::array<u64, 5> kHeaps{1, 2, 3, 4, 5};
constexpr std::string_view kHeapsText =
    "buffers placed in heaps of ours since the start: 1 (2 given back, 3 whose piece is lost), in 4 heaps (5 "
    "released since the start)";

std::string file_of(const std::source_location& at) {
  const std::string_view file = at.file_name();
  const usize cut = file.find_last_of("/\\");
  return std::string(cut == std::string_view::npos ? file : file.substr(cut + 1));
}

}  // namespace

TEST(made_line_nothing_made) {
  made::detail::reset();
  CHECK(made::detail::take_line(1.0, kHeaps) ==
        std::format("host objects made a frame: 0.0 (0.00 MB) at 0 places: ; {}", kHeapsText));
}

TEST(made_line_by_site_most_first) {
  made::detail::reset();
  const auto lists = std::source_location::current();
  for (int i = 0; i < 4; ++i) made::at("list", 0, lists);
  const auto buffers = std::source_location::current();
  made::at("card buffer", 3 * 1024, buffers);
  made::at("card buffer", 1024, buffers);
  // The same place with another kind is another site.
  made::at("upload buffer", 1'000'000, buffers);
  const std::string line = made::detail::take_line(2.0, kHeaps);
  const std::string expected = std::format(
      "host objects made a frame: 3.5 (0.50 MB) at 3 places: list at {0}:{1} 2.00 (0 KiB each), card buffer at "
      "{0}:{2} 1.00 (2 KiB each), upload buffer at {0}:{2} 0.50 (977 KiB each); {3}",
      file_of(lists), lists.line(), buffers.line(), kHeapsText);
  CHECK(line == expected);
  if (line != expected) std::printf("  got:      %s\n  expected: %s\n", line.c_str(), expected.c_str());
  // Taken: the next line starts again.
  CHECK(made::detail::take_line(1.0, kHeaps).starts_with("host objects made a frame: 0.0 (0.00 MB) at 0 places: ;"));
}

TEST(made_line_names_sixteen) {
  made::detail::reset();
  // 20 sites, the n-th made n times: the 16 made most are named.
  static const char* const kKinds[20] = {"k01", "k02", "k03", "k04", "k05", "k06", "k07", "k08", "k09", "k10",
                                         "k11", "k12", "k13", "k14", "k15", "k16", "k17", "k18", "k19", "k20"};
  const auto here = std::source_location::current();
  for (int k = 0; k < 20; ++k)
    for (int n = 0; n <= k; ++n) made::at(kKinds[k], 0, here);
  const std::string line = made::detail::take_line(1.0, kHeaps);
  CHECK(line.find("at 20 places") != std::string::npos);
  CHECK(line.find("k20 at") < line.find("k19 at"));
  CHECK(line.find("k05 at") != std::string::npos);
  CHECK(line.find("k04 at") == std::string::npos);
}

TEST(made_install_fills_the_three_hooks) {
  const auto heaps_before = gpu::heaps::heaps_hooks();
  const auto allocators_before = gpu::allocators::allocators_hooks();
  const auto texheap_before = gpu::texheap::texheap_hooks();
  made::install();
  CHECK(gpu::heaps::heaps_hooks().made_at == &made::at);
  CHECK(gpu::allocators::allocators_hooks().made_at == &made::at);
  CHECK(gpu::texheap::texheap_hooks().made_at == &made::at);
  // The other entries are kept.
  CHECK(gpu::heaps::heaps_hooks().piece == heaps_before.piece);
  CHECK(gpu::allocators::allocators_hooks().host_device == allocators_before.host_device);
  CHECK(gpu::texheap::texheap_hooks().host_device == texheap_before.host_device);
  gpu::heaps::set_heaps_hooks(heaps_before);
  gpu::allocators::set_allocators_hooks(allocators_before);
  gpu::texheap::set_texheap_hooks(texheap_before);
  made::detail::reset();
}

TEST(wcdemand_page_arithmetic) {
  constexpr usize kBase = 0x7c00'0000'0000;
  constexpr usize P = wc::kPage;
  // An allocation's pages: from the page it starts in to the page its end
  // reaches; a length of 0 is 1.
  static_assert(wd::commit_pages(kBase + 0x100, 0x1f00) == wd::Pages{kBase, kBase + 2 * P});
  static_assert(wd::commit_pages(kBase + 0x100, 0x1f01) == wd::Pages{kBase, kBase + 3 * P});
  static_assert(wd::commit_pages(kBase, 0) == wd::Pages{kBase, kBase + P});
  static_assert(wd::counted(kBase + 0x100, 0x1f00) == 2 * P);
  // Freed with no neighbours: every page it reaches.
  static_assert(wd::free_pages(kBase + 0x100, 0x1f00, 0, ~usize{0}) == wd::Pages{kBase, kBase + 2 * P});
  // A neighbour below ending in its first page, one above starting in its
  // last: those pages stay.
  static_assert(wd::free_pages(kBase + P + 0x100, 2 * P, kBase + P + 0x80, kBase + 3 * P + 0x200) ==
                wd::Pages{kBase + 2 * P, kBase + 3 * P});
  // A neighbour ending on a page boundary leaves that page free.
  static_assert(wd::free_pages(kBase + P, P, kBase + P, ~usize{0}) == wd::Pages{kBase + P, kBase + 2 * P});
  // Both neighbours in its only page: nothing given back.
  constexpr wd::Pages none = wd::free_pages(kBase + 0x400, 0x100, kBase + 0x200, kBase + 0x800);
  static_assert(none.from >= none.to);
  CHECK(true);
}

namespace {

constexpr usize kAllocator = 0x1234'5678;

DWORD state_of(usize at) {
  MEMORY_BASIC_INFORMATION m{};
  if (VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof m) != sizeof m) return 0;
  return m.State;
}

}  // namespace

TEST(wcdemand_commits_and_gives_back) {
  constexpr usize P = wc::kPage;
  constexpr usize kLen = 16 * P;
  void* const reservation = VirtualAlloc(nullptr, kLen, MEM_RESERVE, PAGE_READWRITE);
  REQUIRE(reservation != nullptr);
  const usize base = reinterpret_cast<usize>(reservation);
  wd::reset();
  CHECK(!wc::figures().has_value());

  wc::arm(kAllocator);
  wc::reserved(base, kLen, PAGE_READWRITE);
  (void)wc::figures();  // from here, the per-frame counts are this test's

  // Another allocator's, or outside the heap: left alone.
  wc::allocated(kAllocator + 1, base + 0x100, 0x100);
  wc::allocated(kAllocator, base + kLen, 0x100);
  CHECK(state_of(base) == MEM_RESERVE);

  // A in pages 0 and 1, B in page 1, C in page 3.
  const usize a = base + 0x100, b = base + 0x1800, c = base + 3 * P + 0x10;
  wc::allocated(kAllocator, a, 0x1700);
  wc::allocated(kAllocator, b, 0x100);
  wc::allocated(kAllocator, c, 0x20);
  CHECK(state_of(base) == MEM_COMMIT);
  CHECK(state_of(base + P) == MEM_COMMIT);
  CHECK(state_of(base + 2 * P) == MEM_RESERVE);
  CHECK(state_of(base + 3 * P) == MEM_COMMIT);
  *reinterpret_cast<volatile u32*>(a) = 7;

  // A freed: page 0 goes, page 1 stays with B.
  wc::freeing(kAllocator, a);
  CHECK(state_of(base) == MEM_RESERVE);
  CHECK(state_of(base + P) == MEM_COMMIT);
  // Not live (freed already, or never handed out): nothing.
  wc::freeing(kAllocator, a);
  wc::freeing(kAllocator, base + 5 * P);
  CHECK(state_of(base + P) == MEM_COMMIT);

  // The title reads where A was: the handler commits the page again.
  const u32 seen = *reinterpret_cast<volatile u32*>(a);
  CHECK(seen == 0);
  CHECK(state_of(base) == MEM_COMMIT);

  auto f = wc::figures();
  REQUIRE(f.has_value());
  // Now: B's page and C's (A's two pages taken off); at most A's, B's and
  // C's; one page committed by the handler; no refusal.
  CHECK(f->counts[0] == 2 * P);
  CHECK(f->counts[1] == 4 * P);
  CHECK(f->counts[2] == 1);
  CHECK(f->counts[3] == 0);
  CHECK(f->a_frame[0] == 3.0);  // commits (one frame: no present in between)
  CHECK(f->a_frame[2] == 1.0);  // decommits
  CHECK(f->a_frame[1] >= 0.0 && f->a_frame[3] >= 0.0);
  // The per-frame counts were taken.
  f = wc::figures();
  REQUIRE(f.has_value());
  CHECK(f->a_frame[0] == 0.0 && f->a_frame[2] == 0.0);
  CHECK(f->counts[0] == 2 * P);

  // B and C freed with no live neighbour: their pages go.
  wc::freeing(kAllocator, b);
  wc::freeing(kAllocator, c);
  CHECK(state_of(base + P) == MEM_RESERVE);
  CHECK(state_of(base + 3 * P) == MEM_RESERVE);
  f = wc::figures();
  REQUIRE(f.has_value());
  CHECK(f->counts[0] == 0);

  wd::reset();
  CHECK(!wc::figures().has_value());
  VirtualFree(reservation, 0, MEM_RELEASE);
}

TEST(wcdemand_install_fills_hostmem) {
  const gpu::hostmem::HostmemHooks before = gpu::hostmem::hostmem_hooks();
  wd::reset();
  wc::install();
  const auto figures = gpu::hostmem::hostmem_hooks().wcdemand_figures;
  REQUIRE(figures != nullptr);
  gpu::hostmem::WcDemand d;
  CHECK(!figures(&d));  // no reservation yet
  CHECK(gpu::hostmem::hostmem_hooks().host_device == before.host_device);
  gpu::hostmem::set_hostmem_hooks(before);
}

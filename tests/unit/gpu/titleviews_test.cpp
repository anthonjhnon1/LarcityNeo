// titleviews.rs: its own tests (a range gives what its blocks give, a range
// no view holds has none), what views show, views gone, and the write
// guards told of a view mapped.
#include <vector>

#include "check.h"
#include "larp/gpu/titleviews.h"

using namespace larp;
namespace tv = larp::gpu::titleviews;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

constexpr usize b = tv::kAliasBlock;

// What aliases_of_range gives, as the blocks' own answers would.
std::vector<usize> by_block(usize at, usize len, usize fewer_than) {
  std::vector<usize> out;
  for (usize i = at / b; i < (at + len + b - 1) / b; ++i) {
    const auto aliases = tv::aliases_of_block(i * b);
    if (aliases.size() < fewer_than) out.insert(out.end(), aliases.begin(), aliases.end());
  }
  return out;
}

std::vector<usize> by_range(usize at, usize len, usize fewer_than) {
  std::vector<usize> out;
  tv::aliases_of_range(at, len, fewer_than, [&](usize a) { out.push_back(a); });
  return out;
}

std::vector<std::pair<usize, usize>> g_told;

}  // namespace

TEST(gpu_titleviews_a_range_gives_what_its_blocks_give) {
  tv::detail::reset();
  const usize section = 0x5ec7'1001, base = 0x7400'0000'0000;
  // Two views of 8 blocks, the second an alias of the first's last 4 and 4
  // blocks of their own; a third view at an unaligned address; and a hole
  // between the views.
  tv::detail::map(base, 8 * b, section, 0);
  tv::detail::map(base + 16 * b, 8 * b, section, 4 * b);
  tv::detail::map(base + 30 * b + 0x1000, 2 * b, section, 0);
  // A block shown at 5 other addresses: listed under 6, not under 5.
  for (usize i = 0; i < 5; ++i) tv::detail::map(base + (40 + i) * b, b, section, 2 * b);
  bool ok = true;
  for (const auto [at, len] : {std::pair{base, 8 * b}, std::pair{base + 16 * b, 8 * b},
                               std::pair{base + 4 * b + 0x10, 20 * b}, std::pair{base, 46 * b},
                               std::pair{base + 29 * b, 3 * b}}) {
    for (const usize fewer_than : {usize{5}, usize{6}, usize{64}}) ok = ok && by_range(at, len, fewer_than) == by_block(at, len, fewer_than);
  }
  CK(ok);
  // The second view's first 4 blocks show the first view's last 4.
  std::vector<usize> want;
  for (usize i = 4; i < 8; ++i) want.push_back(base + i * b);
  CK(by_range(base + 16 * b, 4 * b, 64) == want);
  // Block 2 is shown at 40..44 as well as at base + 2b: 5 others from each.
  CK(tv::aliases_of_block(base + 2 * b).size() == 5 && by_range(base + 2 * b, b, 5).empty() &&
     by_range(base + 2 * b, b, 6).size() == 5);
  tv::detail::reset();
}

TEST(gpu_titleviews_a_range_no_view_holds_has_no_aliases) {
  tv::detail::reset();
  CK(by_range(0x7500'0000'0000, 8 * b, 64).empty() && tv::aliases_of_block(0x7500'0000'0000).empty());
}

TEST(gpu_titleviews_shown_gone_and_the_guards_told) {
  tv::detail::reset();
  g_told.clear();
  tv::set_titleviews_hooks(tv::TitleviewsHooks{.watch_views_mapped = [](usize at, usize len) { g_told.emplace_back(at, len); }});
  const usize base = 0x7600'0000'0000;
  tv::title_memory_view(base, 2 * b, 7, 0);
  tv::title_memory_view(base + 2 * b, b, 8, 0);
  CK((g_told == std::vector<std::pair<usize, usize>>{{base, 2 * b}, {base + 2 * b, b}}));
  // Shown: within one view, across views that follow one another, not past
  // the last or before the first; a range of nothing is its first byte.
  CK(tv::shown(base, 3 * b) && tv::shown(base + b + 5, b) && tv::shown(base + 3 * b - 1, 0));
  CK(!tv::shown(base, 3 * b + 1) && !tv::shown(base - 1, 2) && !tv::shown(base + 3 * b, 0));
  // Mapped again at the same address: the old view's blocks are forgotten.
  tv::title_memory_view(base + 4 * b, b, 7, b);
  CK((tv::aliases_of_block(base + b) == std::vector<usize>{base + 4 * b}));
  tv::title_memory_view(base + 4 * b, b, 9, 0);
  CK(tv::aliases_of_block(base + b).empty());
  // Gone: every view that touches the range, the one it starts in too.
  tv::views_gone(base + b, b + 1);
  CK(!tv::shown(base, 1) && !tv::shown(base + 2 * b, 1) && tv::shown(base + 4 * b, b));
  tv::views_gone(base + 5 * b, b);
  CK(tv::shown(base + 4 * b, b));
  tv::views_gone(base + 4 * b + 5, 1);
  CK(!tv::shown(base + 4 * b, 1));
  tv::set_titleviews_hooks({});
  tv::detail::reset();
}

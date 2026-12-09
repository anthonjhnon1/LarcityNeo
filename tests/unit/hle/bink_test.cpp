#include <atomic>
#include <memory>

#include "check.h"
#include "larp/hle/modules/bink.h"

using namespace larp;
namespace bink = larp::hle::bink;

namespace {

std::atomic<usize> g_calls{0};
std::atomic<usize> g_closed{0};

uptr dll_wait(bink::Movie*, uptr, uptr, uptr) {
  g_calls.fetch_add(1, std::memory_order_relaxed);
  return 7;
}

uptr dll_next(bink::Movie* movie, uptr, uptr, uptr) {
  g_calls.fetch_add(1, std::memory_order_relaxed);
  movie->frame_num += 1;
  return 0;
}

uptr dll_close(bink::Movie*, uptr, uptr, uptr) {
  g_closed.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

std::unique_ptr<bink::Movie> make_movie(u32 frames, u32 open_flags) {
  auto m = std::make_unique<bink::Movie>();
  m->width = 1920;
  m->height = 1080;
  m->frames = frames;
  m->frame_num = 1;
  m->last_frame_num = 0;
  m->frame_rate = 30;
  m->frame_rate_div = 1;
  m->read_error = 0;
  m->open_flags = open_flags;
  return m;
}

struct StubResolver final : resolve::ImportResolver {
  resolve::Resolution answer = resolve::Resolution::Missing();
  resolve::Resolution resolve(std::string_view, const pe::ImportSymbol&) const override { return answer; }
};

}  // namespace

TEST(bink_mode_values) {
  using bink::Mode;
  CHECK(bink::detail::parse_mode(std::nullopt) == Mode::Off);
  CHECK(bink::detail::parse_mode("") == Mode::Off);
  CHECK(bink::detail::parse_mode("0") == Mode::Off);
  CHECK(bink::detail::parse_mode("1") == Mode::NotLooping);
  CHECK(bink::detail::parse_mode("all") == Mode::All);
  CHECK(bink::detail::parse_mode(" ALL ") == Mode::All);
  CHECK(bink::detail::parse_mode("yes") == Mode::Off);

  // LARP_SKIP_INTRO=1 only takes effect when LARP_SKIP_BINK is off.
  CHECK(bink::detail::parse_env(std::nullopt, "1") == Mode::Intro);
  CHECK(bink::detail::parse_env("0", " 1 ") == Mode::Intro);
  CHECK(bink::detail::parse_env("1", "1") == Mode::NotLooping);
  CHECK(bink::detail::parse_env("all", "1") == Mode::All);
  CHECK(bink::detail::parse_env(std::nullopt, "0") == Mode::Off);
}

TEST(bink_skips_movies_and_passes_the_rest_through) {
  using bink::Mode;
  struct ResetGuard {
    ~ResetGuard() { bink::detail::reset_for_test(); }
  } guard;

  bink::detail::reset_for_test();
  g_calls.store(0, std::memory_order_relaxed);
  g_closed.store(0, std::memory_order_relaxed);

  const auto bind = [](Mode mode, std::string_view dll, std::string_view name, bink::detail::Export f) {
    const uptr address = bink::detail::wrap_with(mode, dll, name, reinterpret_cast<uptr>(f));
    return reinterpret_cast<bink::detail::Export>(address);
  };

  constexpr std::string_view kDll = "Bink2Scarlett.dll";
  // Off, other DLLs and exports that are not wrapped stay as they are.
  CHECK(bink::detail::wrap_with(Mode::Off, kDll, "BinkWait", 0x1000) == 0x1000);
  CHECK(bink::detail::wrap_with(Mode::All, "game.dll", "BinkWait", 0x1000) == 0x1000);
  CHECK(bink::detail::wrap_with(Mode::All, kDll, "BinkGetRects", 0x1000) == 0x1000);
  CHECK(bink::detail::wrap_with(Mode::All, kDll, "BinkWait", 0) == 0);

  const auto wait = bind(Mode::NotLooping, kDll, "BinkWait", &dll_wait);
  const auto next = bind(Mode::NotLooping, kDll, "BinkNextFrame", &dll_next);
  const auto close = bind(Mode::NotLooping, kDll, "BinkClose", &dll_close);
  const auto do_async = bind(Mode::NotLooping, kDll, "BinkDoFrameAsyncMulti", &dll_wait);
  CHECK(wait != &dll_wait);
  // A second Bink DLL keeps its own exports.
  CHECK(bink::detail::wrap_with(Mode::NotLooping, "bink2other.dll", "BinkWait", 0x2000) == 0x2000);

  // A movie that plays once is on its last frame at its first wait,
  // and stays there; the DLL is not called until it is closed.
  auto intro = make_movie(300, 0);
  CHECK(wait(intro.get(), 0, 0, 0) == 0);
  CHECK(intro->frame_num == 300 && intro->last_frame_num == 300);
  CHECK(do_async(intro.get(), 0, 0, 0) == 1);
  CHECK(next(intro.get(), 0, 0, 0) == 0);
  CHECK(intro->frame_num == 300);
  CHECK(g_calls.load(std::memory_order_relaxed) == 0);

  // A looping one plays.
  auto menu = make_movie(120, bink::kWillLoop);
  CHECK(wait(menu.get(), 0, 0, 0) == 7);
  CHECK(next(menu.get(), 0, 0, 0) == 0);
  CHECK(menu->frame_num == 2);
  CHECK(g_calls.load(std::memory_order_relaxed) == 2);

  CHECK(close(intro.get(), 0, 0, 0) == 0);
  CHECK(close(menu.get(), 0, 0, 0) == 0);
  CHECK(g_closed.load(std::memory_order_relaxed) == 2);
  CHECK(bink::detail::active_movie_count() == 0);

  // With `all`, looping movies are skipped too (decided per movie,
  // when it is first seen).
  (void)bind(Mode::All, kDll, "BinkWait", &dll_wait);
  auto menu2 = make_movie(120, bink::kWillLoop);
  CHECK(wait(menu2.get(), 0, 0, 0) == 0);
  CHECK(menu2->frame_num == 120);
  CHECK(close(menu2.get(), 0, 0, 0) == 0);

  // A null handle (a failed open) goes to the DLL.
  CHECK(wait(nullptr, 0, 0, 0) == 7);

  // The intro only: the first movie, when it is the 4K one of 450
  // frames; not another movie, nor a later one like the intro.
  (void)bind(Mode::Intro, kDll, "BinkWait", &dll_wait);
  const auto make_intro = [] {
    auto m = make_movie(450, 0);
    m->width = 3840;
    m->height = 2160;
    return m;
  };
  auto first = make_intro();
  auto again = make_intro();
  auto logo = make_movie(450, 0);
  CHECK(wait(first.get(), 0, 0, 0) == 0);
  CHECK(first->frame_num == 450);
  CHECK(wait(again.get(), 0, 0, 0) == 7);
  CHECK(wait(logo.get(), 0, 0, 0) == 7);
  CHECK(close(first.get(), 0, 0, 0) == 0);
  CHECK(close(again.get(), 0, 0, 0) == 0);
  CHECK(close(logo.get(), 0, 0, 0) == 0);

  // A first movie that is not the intro: nothing is skipped.
  bink::detail::reset_first_seen();
  auto logo2 = make_movie(450, 0);
  auto late = make_intro();
  CHECK(wait(logo2.get(), 0, 0, 0) == 7);
  CHECK(wait(late.get(), 0, 0, 0) == 7);
  CHECK(close(logo2.get(), 0, 0, 0) == 0);
  CHECK(close(late.get(), 0, 0, 0) == 0);
}

TEST(bink_skip_movies_resolver_passes_non_title_and_ordinals) {
  StubResolver inner;
  bink::SkipMovies skip(inner);

  // Missing stays missing.
  const pe::ImportSymbol by_name{false, 0, "BinkWait"};
  CHECK(!skip.resolve("Bink2Scarlett.dll", by_name).found);

  // HLE and Host provenances pass through unchanged.
  inner.answer = resolve::Resolution::Found(0x1234, resolve::Provenance::Hle);
  CHECK(skip.resolve("Bink2Scarlett.dll", by_name) == inner.answer);

  inner.answer = resolve::Resolution::Found(0x5678, resolve::Provenance::Host);
  CHECK(skip.resolve("Bink2Scarlett.dll", by_name) == inner.answer);

  // Ordinal imports pass through unchanged.
  const pe::ImportSymbol by_ord{true, 7, {}};
  inner.answer = resolve::Resolution::Found(0x9abc, resolve::Provenance::Title);
  CHECK(skip.resolve("Bink2Scarlett.dll", by_ord) == inner.answer);
}

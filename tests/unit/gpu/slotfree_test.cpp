// slotfree.rs: the queue of freed view slots (its own test, the stamped
// cursor against a full scan), and the hold of a freed slot until its
// frames have begun and its submissions finished.
#include <cstring>
#include <deque>
#include <vector>

#include "check.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/slotfree.h"

using namespace larp;
namespace sf = larp::gpu::slotfree;
namespace fr = larp::gpu::frame;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

// The Rust test's reference: every unstamped entry looked at again each time.
sf::detail::Ready ref_take_ready(std::deque<sf::detail::Waiting>& q, u64 frame, u64 started, u64 finished) {
  sf::detail::Ready out;
  if (q.empty()) return out;
  for (auto& w : q) {
    if (w.stamp != 0) continue;
    if (frame < w.frame + sf::kFrames) break;
    w.stamp = started > 1 ? started : 1;
  }
  while (!q.empty()) {
    const auto& w = q.front();
    const bool over = q.size() > sf::kLimit;
    if (!over && (w.stamp == 0 || finished < w.stamp)) break;
    out.early += (over && (w.stamp == 0 || finished < w.stamp)) ? 1 : 0;
    out.waited_frames += frame > w.frame ? frame - w.frame : 0;
    out.slots.push_back(w.slot);
    q.pop_front();
  }
  return out;
}

bool same(const sf::detail::Queue& q, const std::deque<sf::detail::Waiting>& r) {
  if (q.entries().size() != r.size() || q.stamped() > q.entries().size()) return false;
  for (usize i = 0; i < r.size(); ++i) {
    const auto& a = q.entries()[i];
    const auto& b = r[i];
    if (a.slot != b.slot || a.frame != b.frame || a.stamp != b.stamp) return false;
    if ((i < q.stamped()) != (a.stamp != 0)) return false;
  }
  return true;
}

std::vector<u64> g_pushed;
u64 push(u64 slot) {
  g_pushed.push_back(slot);
  return 0;
}
u64 g_started = 0, g_finished = 0;

void begin_frames(int n) {
  for (int i = 0; i < n; ++i) {
    u64 token = 0;
    CHECK(fr::wait(nullptr, fr::kOrigin, 1000, nullptr, 0, &token) == fr::kOk);
  }
}

}  // namespace

TEST(gpu_slotfree_queue_stamp_cursor_matches_full_scan_and_limit_eviction) {
  sf::detail::Queue fast;
  std::deque<sf::detail::Waiting> reference;
  u64 slot = 0x1000, frame = 1, started = 1, finished = 0;
  bool ok = true;
  const auto step = [&] {
    const auto got = fast.take_ready(frame, started, finished);
    const auto want = ref_take_ready(reference, frame, started, finished);
    ok = ok && got == want && same(fast, reference);
    return got;
  };
  const auto add = [&] {
    slot += 0x20;
    fast.push(slot, frame);
    reference.push_back(sf::detail::Waiting{slot, frame, 0});
  };
  // Steady-state frames with staggered submissions and finishes.
  for (u64 s = 0; s < 400; ++s) {
    if (s % 20 == 0) ++frame;
    if (s % 7 == 0) ++started;
    if (s % 11 == 0 && finished < started) ++finished;
    for (int i = 0; i < 5; ++i) {
      add();
      (void)step();
    }
  }
  CK(ok);
  // Drain everything.
  frame += sf::kFrames + 1;
  ++started;
  finished = started;
  (void)step();
  CK(ok && fast.entries().empty() && fast.stamped() == 0);
  // Past the limit with nothing stamped: the oldest go early.
  for (usize i = 0; i <= sf::kLimit + 10; ++i) add();
  auto got = step();
  CK(ok && got.early == 11 && fast.stamped() == 0);
  // Past the limit with stamped (unfinished) and unstamped entries.
  frame += sf::kFrames;
  started += 10;
  (void)step();
  CK(ok && fast.stamped() == sf::kLimit);
  for (int i = 0; i < 5; ++i) add();
  got = step();
  CK(ok && got.early == 5 && fast.stamped() == sf::kLimit - 5);
}

TEST(gpu_slotfree_a_freed_slot_goes_back_after_its_frames_and_submissions) {
  sf::detail::reset();
  fr::detail::reset();
  CHECK(fr::set_interval(nullptr, nullptr, 1000, 1, 0) == fr::kOk);
  g_pushed.clear();
  g_started = 4;
  g_finished = 2;
  sf::set_slotfree_hooks(sf::SlotfreeHooks{.host_started = [] { return g_started; },
                                           .host_finished = [] { return g_finished; }});
  // Records of the view heap: 32 bytes each, the first word the tag.
  std::vector<u8> records(32 * 8, 0xab);
  const auto record = [&](usize i) { return static_cast<u64>(reinterpret_cast<uptr>(records.data() + 32 * i)); };
  const auto word = [&](usize i) {
    u32 w;
    std::memcpy(&w, records.data() + 32 * i, 4);
    return w;
  };

  // Before the detour is placed: held, the word cleared, nothing pushed.
  sf::defer(record(0));
  CK(word(0) == 0 && records[4] == 0xab && g_pushed.empty());
  sf::placed(reinterpret_cast<usize>(&push));
  sf::defer(record(1));
  sf::send();
  CK(g_pushed.empty());

  // Three frames begin: stamped with the submissions started (4), still
  // waiting for them to finish.
  begin_frames(3);
  sf::send();
  CK(g_pushed.empty());
  g_finished = 4;
  sf::send();
  CK((g_pushed == std::vector<u64>{record(0), record(1)}));

  // A slot freed now waits for frames of its own, whatever finished.
  g_pushed.clear();
  sf::defer(record(2));
  g_finished = 100;
  sf::send();
  CK(g_pushed.empty());
  begin_frames(3);
  // Pushed at the next free, the newer one held.
  sf::defer(record(3));
  CK((g_pushed == std::vector<u64>{record(2)}));

  const auto c = sf::counts();
  CK(c[0] == 4 && c[1] == 3 && c[2] == 0 && c[3] == 3 + 3 + 3 && c[4] == 2);
  CK(sf::counts()[0] == 0);

  sf::detail::reset();
  fr::detail::reset();
}

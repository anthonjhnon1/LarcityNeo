// shadow.rs's search for shader writes on the CPU (gpu/shadow_back.h): the
// kept threads, the snapshots, the differing pieces, the merge of a piece
// and the store of its runs.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "larp/gpu/shadow_back.h"

using namespace larp;
namespace sh = larp::gpu::shadow;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

// splitmix64, for the bytes and the shapes of the cases.
struct Mix {
  u64 s;
  u64 next() {
    u64 z = (s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  usize below(usize n) { return static_cast<usize>(next() % n); }
};

usize addr(const void* p) { return reinterpret_cast<usize>(p); }

// The differing pieces of `[from, to)`, piece by piece as the Rust's loop
// takes them, on one thread.
std::vector<sh::Range> pieces_by_hand(const u8* data, const u8* before, usize start, usize from, usize to) {
  std::vector<sh::Range> out;
  usize at = from;
  while (at < to) {
    const usize n = std::min(sh::kPiece - (start + at) % sh::kPiece, to - at);
    if (std::memcmp(data + at, before + at, n) != 0) out.emplace_back(at, n);
    at += n;
  }
  return out;
}

}  // namespace

TEST(gpu_shadow_back_copy_groups_cut_long_copies_and_pack_short_ones) {
  // Short ones together, a long one cut at kWideJob bytes of a group.
  const std::vector<sh::Copy> copies = {
      {0x1000, 0x9000, 100}, {0x2000, 0xa000, 200}, {0x10'0000, 0x90'0000, sh::kWideJob * 2 + 7}, {0x3000, 0xb000, 5}};
  const auto groups = sh::copy_groups(copies);
  REQUIRE(groups.size() == 3);
  CK(groups[0].size() == 3);
  CK(groups[0][0] == sh::Copy{0x1000, 0x9000, 100} && groups[0][1] == sh::Copy{0x2000, 0xa000, 200});
  CK(groups[0][2] == sh::Copy{0x10'0000, 0x90'0000, sh::kWideJob - 300});
  CK(groups[1].size() == 1 && groups[1][0] == sh::Copy{0x10'0000 + sh::kWideJob - 300, 0x90'0000 + sh::kWideJob - 300,
                                                        sh::kWideJob});
  CK(groups[2].size() == 2 && groups[2][0].len == 307 && groups[2][1] == sh::Copy{0x3000, 0xb000, 5});
  usize total = 0;
  for (const auto& g : groups) {
    usize bytes = 0;
    for (const auto& c : g) bytes += c.len;
    CK(bytes <= sh::kWideJob);
    total += bytes;
  }
  CK(total == 100 + 200 + sh::kWideJob * 2 + 7 + 5);
  CK(sh::copy_groups({}).empty());
  // An empty copy makes no group.
  const sh::Copy none{1, 2, 0};
  CK(sh::copy_groups({&none, 1}).empty());
}

TEST(gpu_shadow_back_wide_runs_every_job_once) {
  sh::detail::back_reset();
  sh::set_back_hooks(sh::BackHooks{.frame_thread = [] {}});
  for (const usize count : {0u, 1u, 2u, 7u, 300u}) {
    std::vector<std::atomic<u32>> ran(count);
    std::vector<sh::Job> jobs;
    for (usize i = 0; i < count; ++i) jobs.emplace_back([&ran, i] { ran[i].fetch_add(1); });
    sh::wide(std::move(jobs));
    bool once = true;
    for (const auto& r : ran) once = once && r.load() == 1;
    CK(once);
  }
  // Calls of two jobs or more are counted on the submitting side.
  const auto stats = sh::wide_stats();
  CK(stats[0] == 3 && stats[3] == 0);
  CK(sh::wide_stats()[0] == 0);
  // From several threads at once, some counted from behind.
  std::atomic<u32> total{0};
  std::vector<std::thread> threads;
  for (u32 t = 0; t < 4; ++t) {
    threads.emplace_back([&total, t] {
      if (t % 2) sh::wide_behind();
      for (int round = 0; round < 20; ++round) {
        std::vector<sh::Job> jobs;
        for (int i = 0; i < 9; ++i) jobs.emplace_back([&total] { total.fetch_add(1); });
        sh::wide_run(std::move(jobs));
      }
    });
  }
  for (auto& t : threads) t.join();
  CK(total.load() == 4 * 20 * 9);
  const auto after = sh::wide_stats();
  CK(after[0] == 40 && after[3] == 40);
  sh::detail::back_reset();
}

TEST(gpu_shadow_back_snapshots_are_taken_together_when_refreshes_are_done) {
  sh::detail::back_reset();
  Mix m{7};
  // A copy of 3 MiB and its snapshot; three declared parts noted.
  std::vector<u8> copy(3 << 20), snapshot(3 << 20, 0xee);
  for (auto& b : copy) b = static_cast<u8>(m.next());
  const std::vector<sh::Range> parts = {{100, 70'000}, {1 << 20, (1 << 20) + 1'500'000}, {3'000'000, 3 << 20}};
  std::vector<sh::Copy> noted;
  for (const auto& [from, to] : parts)
    noted.push_back(sh::Copy{addr(copy.data()) + from, addr(snapshot.data()) + from, to - from});
  sh::note_snapshots(noted);
  const usize lo = addr(snapshot.data()), hi = lo + snapshot.capacity();
  CK(sh::snapshots_noted_in(lo, hi) == 3);
  CK(sh::snapshots_noted_in(0, lo) == 0);
  // Nothing taken until take_snapshots.
  CK(snapshot[100] == 0xee);
  sh::take_snapshots();
  CK(sh::snapshots_noted_in(lo, hi) == 0);
  bool same = true, outside = true;
  usize at = 0;
  for (const auto& [from, to] : parts) {
    for (usize i = at; i < from; ++i) outside = outside && snapshot[i] == 0xee;
    same = same && std::memcmp(copy.data() + from, snapshot.data() + from, to - from) == 0;
    at = to;
  }
  CK(same && outside);
  // Counted for scale, never said.
  CK(sh::race_stats()[static_cast<usize>(sh::RaceKind::SnapshotParts)] == 3);
  // Nothing noted: nothing done.
  sh::take_snapshots();
  CK(sh::race_stats()[static_cast<usize>(sh::RaceKind::SnapshotParts)] == 0);
  sh::detail::back_reset();
}

TEST(gpu_shadow_back_find_cuts_hold_whole_pieces) {
  Mix m{11};
  for (int c = 0; c < 400; ++c) {
    std::vector<sh::Scan> scans;
    const usize count = 1 + m.below(6);
    for (usize i = 0; i < count; ++i) {
      const usize start = m.below(1 << 24);
      const usize len = 1 + m.below(5 << 20);
      const usize from = m.below(len);
      const usize to = from + 1 + m.below(len - from);
      scans.push_back(m.below(8) == 0 ? sh::Scan{} : sh::Scan{0, 0, start, from, to});
    }
    const auto cuts = sh::find_cuts(scans);
    // Every scan's range is cut in order, without gaps, at piece ends.
    std::vector<usize> reached(scans.size());
    for (usize i = 0; i < scans.size(); ++i) reached[i] = scans[i].from;
    bool ok = true;
    for (const auto& job : cuts) {
      ok = ok && !job.empty();
      usize bytes = 0;
      for (const auto& [which, from, to] : job) {
        const sh::Scan& s = scans[which];
        ok = ok && from == reached[which] && from < to && to <= s.to;
        ok = ok && (to == s.to || (s.start + to) % sh::kPiece == 0);
        reached[which] = to;
        bytes += to - from;
      }
      // A job is about kWideJob bytes: never a piece more than that.
      ok = ok && bytes < sh::kWideJob + sh::kPiece;
    }
    for (usize i = 0; i < scans.size(); ++i) ok = ok && reached[i] == scans[i].to;
    CK(ok);
    if (!ok) break;
  }
}

TEST(gpu_shadow_back_find_pieces_matches_the_piece_by_piece_compare) {
  Mix m{23};
  for (int c = 0; c < 40; ++c) {
    const usize count = 1 + m.below(4);
    std::vector<std::vector<u8>> datas, befores;
    std::vector<sh::Scan> scans;
    for (usize i = 0; i < count; ++i) {
      const usize len = 1 + m.below(3 << 20);
      std::vector<u8> data(len), before(len);
      for (usize k = 0; k < len; k += 8) {
        const u64 v = m.next();
        std::memcpy(data.data() + k, &v, std::min<usize>(8, len - k));
      }
      before = data;
      // A few writes of the card's, some at piece edges.
      for (usize w = m.below(12); w > 0; --w) before[m.below(len)] ^= static_cast<u8>(1 + m.below(255));
      const usize start = m.below(1 << 22);
      const usize from = m.below(len);
      const usize to = from + 1 + m.below(len - from);
      if (m.below(6) == 0)
        scans.push_back(sh::Scan{});
      else
        scans.push_back(sh::Scan{addr(data.data()), addr(before.data()), start, from, to});
      datas.push_back(std::move(data));
      befores.push_back(std::move(before));
    }
    const auto found = sh::find_pieces(scans);
    REQUIRE(found.size() == scans.size());
    bool ok = true;
    for (usize i = 0; i < scans.size(); ++i) {
      const sh::Scan& s = scans[i];
      const auto want = s.data == 0 ? std::vector<sh::Range>{}
                                    : pieces_by_hand(datas[i].data(), befores[i].data(), s.start, s.from, s.to);
      ok = ok && found[i] == want;
    }
    CK(ok);
    if (!ok) break;
  }
  CK(sh::find_pieces({}).empty());
}

TEST(gpu_shadow_back_back_piece_merges_what_the_card_changed) {
  // The copy after the card ran, the snapshot from before, title memory now.
  const std::vector<u8> old = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  std::vector<u8> host = {1, 2, 30, 40, 5, 6, 70, 8, 9, 10};
  std::vector<u8> mem = {1, 2, 3, 99, 5, 6, 7, 88, 9, 10};
  std::vector<u8> title;
  std::vector<sh::Range> runs;
  usize read_at = ~usize{0};
  const auto read = [&](usize at, std::span<u8> into) {
    read_at = at;
    std::memcpy(into.data(), mem.data() + at, into.size());
    return true;
  };
  const auto first = sh::back_piece(host, old, title, runs, read);
  REQUIRE(first.has_value());
  // Read from the first differing byte to the last.
  CK(*first == 2 && read_at == 2 && title.size() == 5);
  // The card's bytes in, the title's byte between kept.
  CK(title == std::vector<u8>{30, 40, 5, 6, 70});
  CK(runs == std::vector<sh::Range>{{0, 2}, {4, 1}});
  CK(host == std::vector<u8>{1, 2, 30, 40, 5, 6, 70, 8, 9, 10});

  // A title byte beside a card run keeps the title's value, in title and copy.
  host = {1, 2, 30, 4, 5, 6, 7, 8, 9, 10};
  mem = {1, 2, 3, 4, 55, 6, 7, 8, 9, 10};
  CK(sh::back_piece(host, old, title, runs, read) == 2u);
  CK(title == std::vector<u8>{30} && runs == std::vector<sh::Range>{{0, 1}});

  // Nothing differs from the snapshot: title memory is not read.
  host = old;
  read_at = ~usize{0};
  CK(!sh::back_piece(host, old, title, runs, read).has_value() && read_at == ~usize{0});

  // Title memory already holds the card's bytes: nothing to store, and the
  // copy takes title memory.
  host = {1, 2, 3, 4, 50, 6, 7, 8, 9, 10};
  mem = {1, 2, 3, 4, 50, 6, 7, 8, 9, 10};
  CK(!sh::back_piece(host, old, title, runs, read).has_value() && runs.empty());

  // Title memory not there: nothing, and the copy as it was.
  host = {1, 2, 3, 4, 50, 6, 7, 8, 9, 10};
  const auto gone = [](usize, std::span<u8>) { return false; };
  CK(!sh::back_piece(host, old, title, runs, gone).has_value());
  CK(host[4] == 50);
}

namespace {
struct Seen {
  std::vector<std::pair<usize, usize>> covers;
  std::vector<std::pair<usize, usize>> writes;
};
Seen g_seen;
}  // namespace

TEST(gpu_shadow_back_store_runs_writes_the_runs_inside_one_cover) {
  sh::detail::back_reset();
  g_seen = {};
  sh::set_back_hooks(sh::BackHooks{
      .our_write =
          [](usize at, usize len, void (*write)(void*), void* context) {
            g_seen.covers.emplace_back(at, len);
            write(context);
          },
      .write_mapped =
          [](u8* dst, const u8* src, usize len) {
            g_seen.writes.emplace_back(reinterpret_cast<usize>(dst), len);
            std::memcpy(dst, src, len);
          },
  });
  std::vector<u8> mem(64, 0);
  const std::vector<u8> bytes = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  const std::vector<sh::Range> runs = {{1, 2}, {6, 1}, {9, 3}};
  const usize start = addr(mem.data()) + 16;
  CK(sh::store_runs(start, bytes, runs) == 6);
  CK(g_seen.covers == std::vector<std::pair<usize, usize>>{{start + 1, 11}});
  CK(g_seen.writes == std::vector<std::pair<usize, usize>>{{start + 1, 2}, {start + 6, 1}, {start + 9, 3}});
  // The runs only: the bytes between them are not written.
  const std::vector<u8> want = {0, 2, 3, 0, 0, 0, 7, 0, 0, 10, 11, 12};
  CK(std::memcmp(mem.data() + 16, want.data(), want.size()) == 0 && mem[15] == 0 && mem[28] == 0);
  // No runs: nothing.
  g_seen = {};
  CK(sh::store_runs(start, bytes, {}) == 0 && g_seen.covers.empty());
  // No hooks: plain copies.
  sh::detail::back_reset();
  std::vector<u8> plain(12, 0);
  CK(sh::store_runs(addr(plain.data()), bytes, runs) == 6 && plain[2] == 3 && plain[3] == 0 && plain[11] == 12);
}

TEST(gpu_shadow_back_races_are_counted_and_said_the_first_eight_times) {
  sh::detail::back_reset();
  int said = 0;
  for (int i = 0; i < 12; ++i)
    sh::race(sh::RaceKind::NoSnapshot, [&said] {
      ++said;
      return std::string("copy 1: compare found no snapshot");
    });
  CK(said == 8);
  CK(sh::race_count(sh::RaceKind::TitleGone) == 1 && sh::race_count(sh::RaceKind::TitleGone) == 2);
  CK(sh::race_count(sh::RaceKind::SnapshotParts, 5) == 0);
  const auto stats = sh::race_stats();
  CK(stats[4] == 12 && stats[5] == 2 && stats[6] == 5 && stats[0] == 0);
  CK(sh::race_stats()[4] == 0);
  sh::detail::back_reset();
}

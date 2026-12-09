// shadow.rs's wide work (the kept threads, the snapshots, the compares cut
// into jobs), back_piece, race and the back and merge counts. The Rust has no
// tests of these: the cuts are checked against the rules its comments state,
// the threaded results against one thread's.
#include "larp/gpu/shadow_wide.h"

#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "check.h"

using namespace larp;
namespace sh = larp::gpu::shadow;
namespace sd = larp::gpu::shadow::detail;

namespace {

constexpr usize kPiece = sh::kPiece;
constexpr usize kJob = sh::kWideJob;

usize at_of(const std::vector<u8>& v) { return reinterpret_cast<usize>(v.data()); }

}  // namespace

TEST(shadow_wide_copy_groups_cut_and_join) {
  // 2.5 MiB, then three of 100 KiB, then nothing (dropped before), then
  // 600 KiB: groups of 1 MiB but the last, every byte once, in order.
  const std::vector<sh::SnapPart> parts{{0x10'0000'0000, 0x20'0000'0000, 5 * kJob / 2},
                                        {0x11'0000'0000, 0x21'0000'0000, 100 << 10},
                                        {0x12'0000'0000, 0x22'0000'0000, 100 << 10},
                                        {0x13'0000'0000, 0x23'0000'0000, 100 << 10},
                                        {0x14'0000'0000, 0x24'0000'0000, 600 << 10}};
  const auto groups = sd::copy_groups(parts);
  usize all = 0;
  for (usize g = 0; g < groups.size(); ++g) {
    usize bytes = 0;
    for (const sh::SnapPart& p : groups[g]) bytes += p.len;
    if (g + 1 < groups.size())
      CHECK(bytes == kJob);
    else
      CHECK(bytes > 0 && bytes <= kJob);
    all += bytes;
  }
  usize total = 0;
  for (const sh::SnapPart& p : parts) total += p.len;
  CHECK(all == total);
  CHECK(groups.size() == (total + kJob - 1) / kJob);
  // Joined again, the cuts give the parts back.
  std::vector<sh::SnapPart> joined;
  for (const auto& g : groups)
    for (const sh::SnapPart& p : g) {
      if (!joined.empty() && joined.back().from + joined.back().len == p.from &&
          joined.back().to + joined.back().len == p.to)
        joined.back().len += p.len;
      else
        joined.push_back(p);
    }
  CHECK(joined == parts);
  CHECK(sd::copy_groups({}).empty());
}

TEST(shadow_wide_scan_groups_cut_on_pieces) {
  std::mt19937_64 rng(17);
  for (int round = 0; round < 200; ++round) {
    std::vector<sh::Scan> scans;
    const int n = 1 + static_cast<int>(rng() % 6);
    for (int i = 0; i < n; ++i) {
      const usize start = 0x7000'0000 + (rng() % 64) * kPiece + (rng() % 2 ? rng() % kPiece : 0);
      const usize len = 1 + rng() % (3 * kJob);
      const usize from = rng() % len, to = from + 1 + rng() % (len - from);
      scans.push_back(sh::Scan{0x1000, 0x2000, start, from, to});
    }
    scans.push_back(sh::Scan{});  // no snapshot: nothing
    const auto groups = sd::scan_groups(scans);
    std::vector<usize> next_at(scans.size()), next_place(scans.size());
    for (usize i = 0; i < scans.size(); ++i) next_at[i] = scans[i].from;
    for (usize g = 0; g < groups.size(); ++g) {
      usize bytes = 0;
      for (const sd::ScanPart& p : groups[g]) {
        const sh::Scan& s = scans[p.which];
        // In order, each stretch where the last ended, numbered in turn.
        CHECK(p.scan.from == next_at[p.which]);
        CHECK(p.place == next_place[p.which]);
        CHECK(p.scan.from < p.scan.to && p.scan.to <= s.to);
        // A cut inside a scan is where a 64 KiB piece of title memory ends.
        if (p.scan.to < s.to) CHECK((s.start + p.scan.to) % kPiece == 0);
        next_at[p.which] = p.scan.to;
        ++next_place[p.which];
        bytes += p.scan.to - p.scan.from;
      }
      // A job holds less than its share plus one piece.
      CHECK(bytes < kJob + kPiece);
    }
    for (usize i = 0; i < scans.size(); ++i) CHECK(next_at[i] == scans[i].to);
  }
}

TEST(shadow_wide_differing_pieces_on_title_pieces) {
  // A copy of 300 KiB of title memory starting 0x3000 into a 64 KiB piece.
  std::vector<u8> now(300 << 10, 0x5a), before = now;
  const usize start = 0x7c00'0000 + 5 * kPiece + 0x3000;
  now[10] ^= 1;                   // in piece 0: offsets [0, 0xd000)
  now[0xd000] ^= 1;               // first byte of piece 1
  now[0xd000 + kPiece - 1] ^= 1;  // last byte of piece 1
  now[(300 << 10) - 1] ^= 1;      // the copy's last byte
  const sh::Scan whole{at_of(now), at_of(before), start, 0, now.size()};
  const auto pieces = sd::differing_pieces(whole);
  const usize tail_at = 0xd000 + 3 * kPiece;
  REQUIRE(pieces.size() == 3);
  CHECK(pieces[0] == sh::Range(0, 0xd000));
  CHECK(pieces[1] == sh::Range(0xd000, kPiece));
  CHECK(pieces[2] == sh::Range(tail_at, now.size() - tail_at));
  // From the middle of a piece: the stretch is cut where asked.
  const auto part = sd::differing_pieces(sh::Scan{at_of(now), at_of(before), start, 8, 0x20});
  REQUIRE(part.size() == 1);
  CHECK(part[0] == sh::Range(8, 0x18));
}

TEST(shadow_wide_find_pieces_matches_one_thread) {
  std::mt19937_64 rng(5);
  std::vector<std::vector<u8>> nows, befores;
  std::vector<sh::Scan> scans;
  for (int i = 0; i < 12; ++i) {
    const usize len = 1 + rng() % (3 * kJob);
    nows.emplace_back(len);
    for (u8& b : nows.back()) b = static_cast<u8>(rng());
    befores.push_back(nows.back());
    for (int k = static_cast<int>(rng() % 40); k > 0; --k) befores.back()[rng() % len] ^= 0x80;
    const usize start = 0x7000'0000 + (rng() % 16) * kPiece + rng() % kPiece;
    const usize from = rng() % len;
    scans.push_back(sh::Scan{at_of(nows.back()), at_of(befores.back()), start, from, from + rng() % (len - from + 1)});
  }
  scans.insert(scans.begin() + 3, sh::Scan{});
  const auto found = sh::find_pieces(scans);
  REQUIRE(found.size() == scans.size());
  for (usize i = 0; i < scans.size(); ++i) CHECK(found[i] == sd::differing_pieces(scans[i]));
  CHECK(found[3].empty());
}

TEST(shadow_wide_runs_every_job_from_many_callers) {
  const auto before = sd::wide_counts();
  std::atomic<u64> sum{0};
  std::vector<std::thread> callers;
  for (int t = 0; t < 4; ++t)
    callers.emplace_back([&sum, t] {
      if (t == 3) sh::wide_behind();
      for (int round = 0; round < 25; ++round) {
        std::vector<sh::Job> jobs;
        std::atomic<int> mine{0};
        for (int j = 0; j < 40; ++j)
          jobs.emplace_back([&sum, &mine, j] {
            sum.fetch_add(static_cast<u64>(j) + 1);
            mine.fetch_add(1);
          });
        sh::wide_run(std::move(jobs));
        // Returned: every job of this call has run.
        CHECK(mine.load() == 40);
      }
    });
  for (std::thread& c : callers) c.join();
  CHECK(sum.load() == u64{4} * 25 * (40 * 41 / 2));
  const auto after = sd::wide_counts();
  CHECK(after[0] - before[0] == 75);
  CHECK(after[1] - before[1] == 25);
  // One job, or none: run here, not counted.
  int here = 0;
  std::vector<sh::Job> one;
  one.emplace_back([&here] { ++here; });
  sh::wide_run(std::move(one));
  sh::wide_run({});
  CHECK(here == 1);
  CHECK(sd::wide_counts()[0] == after[0]);
}

namespace {
std::atomic<int> g_doing_wide{0}, g_done_wide{0};
u64 doing(sh::StallDoing what, u64) {
  if (what == sh::StallDoing::WideWait) g_doing_wide.fetch_add(1);
  return static_cast<u64>(what);
}
void done(u64 token) {
  if (token == static_cast<u64>(sh::StallDoing::WideWait)) g_done_wide.fetch_add(1);
}
}  // namespace

TEST(shadow_wide_notes_its_wait) {
  sh::set_wide_hooks(sh::WideHooks{nullptr, &doing, &done});
  std::vector<sh::Job> jobs;
  for (int j = 0; j < 8; ++j) jobs.emplace_back([] {});
  sh::wide_run(std::move(jobs));
  CHECK(g_doing_wide.load() == 1);
  CHECK(g_done_wide.load() == 1);
  sh::set_wide_hooks({});
}

TEST(shadow_wide_takes_noted_snapshots) {
  (void)sh::take_races();
  std::vector<u8> copy(3 * kJob + 12345);
  for (usize i = 0; i < copy.size(); ++i) copy[i] = static_cast<u8>(i * 7 + 3);
  std::vector<u8> snapshot(copy.size(), 0);
  const usize data = at_of(copy), at = at_of(snapshot);
  const std::vector<sh::SnapPart> parts{{data + 100, at + 100, 2 * kJob},
                                        {data + 2 * kJob + 500, at + 2 * kJob + 500, 0},  // empty: dropped
                                        {data + 2 * kJob + 1000, at + 2 * kJob + 1000, kJob + 11345}};
  sh::note_snapshots(parts);
  CHECK(sh::snapshots_noted_in(at, at + snapshot.size()) == 2);
  CHECK(sh::snapshots_noted_in(at + 200, at + snapshot.size()) == 1);
  sh::take_snapshots();
  CHECK(sh::snapshots_noted_in(at, at + snapshot.size()) == 0);
  CHECK(std::memcmp(copy.data() + 100, snapshot.data() + 100, 2 * kJob) == 0);
  CHECK(std::memcmp(copy.data() + 2 * kJob + 1000, snapshot.data() + 2 * kJob + 1000, kJob + 11345) == 0);
  CHECK(snapshot[99] == 0 && snapshot[2 * kJob + 100] == 0);
  CHECK(sh::take_races()[6] == 2);
  sh::take_snapshots();  // nothing noted: nothing
  CHECK(sh::take_races()[6] == 0);
}

TEST(shadow_wide_back_piece) {
  std::vector<u8> title_memory(64, 0), old(64, 0), host(64, 0), title;
  std::vector<sh::Range> runs;
  int reads = 0;
  const auto read = [&](usize offset, std::span<u8> into) {
    ++reads;
    std::memcpy(into.data(), title_memory.data() + offset, into.size());
    return true;
  };
  // Nothing differs: no read.
  CHECK(!sh::back_piece(host, old, title, runs, read));
  CHECK(reads == 0);
  // The card set bytes 10 to 12; the title wrote byte 11 the same and byte 40
  // (outside the stretch) on its own.
  host[10] = host[11] = host[12] = 1;
  title_memory[11] = 1;
  title_memory[40] = 9;
  const auto first = sh::back_piece(host, old, title, runs, read);
  REQUIRE(first.has_value());
  CHECK(*first == 10);
  CHECK(reads == 1);
  CHECK(title == std::vector<u8>({1, 1, 1}));
  CHECK(host[10] == 1 && host[11] == 1 && host[12] == 1 && host[40] == 0);
  CHECK(!runs.empty());
  for (const sh::Range& r : runs) CHECK(r.first + r.second <= 3);
  // Title memory already holds every byte the card changed: nothing to store.
  std::vector<u8> host2(64, 0);
  host2[11] = 1;
  CHECK(!sh::back_piece(host2, old, title, runs, read));
  CHECK(runs.empty());
  // Title memory not there.
  CHECK(!sh::back_piece(host, old, title, runs, [](usize, std::span<u8>) { return false; }));
}

TEST(shadow_wide_races_warn_eight_times) {
  (void)sh::take_races();
  int asked = 0;
  for (int i = 0; i < 12; ++i)
    sh::race(5, [&] {
      ++asked;
      return std::string("a merge left");
    });
  for (int i = 0; i < 3; ++i)
    sh::race(6, [&] {
      ++asked;
      return std::string("never said");
    });
  CHECK(asked == 8);
  const auto r = sh::take_races();
  CHECK(r[5] == 12 && r[6] == 3 && r[0] == 0);
  CHECK(sh::take_races()[5] == 0);
}

TEST(shadow_wide_back_line_and_merged) {
  CHECK(!sd::take_back_text(1.0));
  const u64 mib = u64{1} << 20;
  sh::back_class_add(0, 2 * mib);
  sh::back_class_add(1, 4 * mib);
  sh::back_class_add(2, 6 * mib);
  sh::back_class_add(3, 8 * mib);
  sh::back_class_add(4, 3 * mib);
  sh::back_class_add(5, 10);
  sh::back_class_add(6, 20);
  sh::back_class_add(99, 1);  // no such slot
  const auto text = sd::take_back_text(2.0);
  REQUIRE(text.has_value());
  CHECK(*text ==
        "shader writes looked for on the CPU per frame: 3.0 MB compared in 5 ranges of windows outside buffers (1.0 MB "
        "snapshotted), 4.0 MB in 10 ranges of title buffers' copies (2.0 MB snapshotted), of them 1.5 MB in copies of "
        "1 MiB or more (the card would look there)");
  CHECK(!sd::take_back_text(1.0));
  sh::merged_add(0, 3);
  sh::merged_add(1, 2);
  sh::merged_add(2, 40);
  CHECK(sh::merged_stats() == (std::array<u64, 3>{3, 2, 40}));
  CHECK(sh::merged_stats() == (std::array<u64, 3>{0, 0, 0}));
}

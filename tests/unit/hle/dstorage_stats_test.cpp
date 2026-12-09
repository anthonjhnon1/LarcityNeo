#include <vector>

#include "check.h"
#include "larp/hle/modules/dstorage/stats.h"

using namespace larp;
namespace ds = larp::hle::dstorage::stats;

TEST(dstorage_stats_kind_and_size_buckets) {
  CHECK(ds::kind_index(0) == 0);                                    // plain
  CHECK(ds::kind_index(ds::kOptionZlib) == 1);                      // zlib
  CHECK(ds::kind_index(7u << 1) == 2 + 7);                          // BC7
  CHECK(ds::kind_index(ds::kOptionZlib | (7u << 1)) == 18 + 7);     // zlib+BC7

  CHECK(ds::size_bucket(0) == 0);
  CHECK(ds::size_bucket(4096) == 0);
  CHECK(ds::size_bucket(4097) == 1);
  CHECK(ds::size_bucket(16384) == 1);
  CHECK(ds::size_bucket(65536) == 2);
  CHECK(ds::size_bucket(262144) == 3);
  CHECK(ds::size_bucket(1u << 20) == 4);
  CHECK(ds::size_bucket(4u << 20) == 5);
  CHECK(ds::size_bucket(16u << 20) == 6);
  CHECK(ds::size_bucket(32u << 20) == 7);
}

TEST(dstorage_stats_spread_formatting) {
  CHECK(ds::format_spread({}) == "none");
  const std::string s = ds::format_spread({500, 100, 1000, 200, 5000});
  CHECK(s.find("median 0.50 ms") != std::string::npos);
  CHECK(s.find("worst 5.0 (5)") != std::string::npos);
}

TEST(dstorage_stats_records_and_resets_snapshot) {
  // Drain any previous state.
  ds::Snapshot drain;
  (void)ds::take_snapshot(drain);

  const ds::Stamp st = ds::Stamp::now();
  ds::started(st);
  ds::depth(5);
  ds::depth(2);
  ds::refused();
  ds::timed(ds::Phase::Read, [] {
    ds::timed(ds::Phase::Inflate, [] {});
  });
  ds::finished(ds::kOptionZlib | ds::kOptionMemorySource, 65536, ds::Served::Decoded);
  ds::finished(0, 1024, ds::Served::Failed);
  ds::status_written(st);

  ds::Snapshot snap;
  CHECK(ds::take_snapshot(snap));
  CHECK(snap.requests[1] == 1 && snap.bytes[1] == 65536);
  CHECK(snap.requests[0] == 1 && snap.bytes[0] == 1024);
  CHECK(snap.sources[0] == 1 && snap.sources[1] == 1);
  CHECK(snap.failed == 1);
  CHECK(snap.served_n[static_cast<usize>(ds::Served::Decoded)] == 1);
  CHECK(snap.max_depth == 5);
  CHECK(snap.refused == 1);
  CHECK(snap.queue_wait != "none" && snap.status_wait != "none");

  // Second take resets counters; third take after idle returns false.
  ds::Snapshot idle1, idle2;
  CHECK(ds::take_snapshot(idle1));
  CHECK(idle1.requests[0] == 0 && idle1.requests[1] == 0 && idle1.failed == 0);
  CHECK(!ds::take_snapshot(idle2));
}

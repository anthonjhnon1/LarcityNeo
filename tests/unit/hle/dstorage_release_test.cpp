// DirectStorage at the released source (06c7b857): the destinations index,
// the staging gate and the bypass of a blocked head of the line, submit
// order across batches, reads dropped unrun landing their mip buffers
// failed, the workers' count, and the result store (exact keys, merged
// writes, the reader's scratch buffer, the index read in chunks). The tests
// of dstorage.rs's, destinations.rs's and store.rs's own test modules.
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <optional>
#include <vector>

#include "check.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/modules/dstorage.h"
#include "larp/hle/modules/dstorage/destinations.h"
#include "larp/hle/modules/dstorage/store.h"

using namespace larp;
namespace ds = larp::hle::dstorage;
namespace dd = larp::hle::dstorage::detail;
namespace st = larp::hle::dstorage::store;
using ds::Hresult;

namespace {

constexpr Hresult kInvalidArg = static_cast<Hresult>(0x80070057u);
constexpr Hresult kPending = static_cast<Hresult>(0x8000000Au);
constexpr u64 kMiB = u64{1} << 20;

void** vt(void* obj) { return *static_cast<void***>(obj); }
template <class F>
F slot(void* obj, usize i) {
  return reinterpret_cast<F>(vt(obj)[i]);
}
void* factory() {
  void* f = nullptr;
  CHECK(ds::DStorageGetFactory(&ds::kFactory, &f) == 0);
  return f;
}
void* status_array(u32 capacity) {
  void* f = factory();
  void* a = nullptr;
  using Fn = Hresult (*)(void*, u32, const char*, const ds::Guid*, void**);
  CHECK(slot<Fn>(f, 5)(f, capacity, "test", nullptr, &a) == 0);
  return a;
}
void* make_queue() {
  void* f = factory();
  ds::QueueDesc d{};
  d.capacity = 8;
  d.unknown = 1;
  void* q = nullptr;
  using Fn = Hresult (*)(void*, const ds::QueueDesc*, const ds::Guid*, void**);
  CHECK(slot<Fn>(f, 10)(f, &d, nullptr, &q) == 0);
  return q;
}
void enqueue(void* q, const ds::Request& r) { slot<void (*)(void*, const ds::Request*)>(q, 3)(q, &r); }
void enqueue_status(void* q, void* a, u32 i) { slot<void (*)(void*, void*, u32)>(q, 4)(q, a, i); }
void submit(void* q) { slot<void (*)(void*)>(q, 6)(q); }
void close_queue(void* q) { slot<void (*)(void*)>(q, 8)(q); }
u32 add_ref(void* o) { return slot<u32 (*)(void*)>(o, 1)(o); }
u32 release(void* o) { return slot<u32 (*)(void*)>(o, 2)(o); }
Hresult result(void* a, u32 i) { return slot<Hresult (*)(void*, u32)>(a, 4)(a, i); }
// The references held on an object.
u32 refs(void* o) {
  add_ref(o);
  return release(o);
}

bool scan(const std::vector<std::pair<uptr, usize>>& live, uptr at, usize len) {
  const auto sat = [](uptr a, usize n) { return a + n < a ? ~uptr{0} : a + n; };
  for (const auto& [a, n] : live)
    if (a < sat(at, std::max<usize>(len, 1)) && at < sat(a, std::max<usize>(n, 1))) return true;
  return false;
}

}  // namespace

// destinations.rs

TEST(dstorage_a_block_is_reusable_only_after_its_last_overlapping_read_lands_or_is_cancelled) {
  ds::Destinations idx;
  std::vector<std::pair<uptr, usize>> live{{0x18000, 0x24000}, {0x20000, 0x200}, {0x20000, 0x200}, {0x40000, 0}};
  for (const auto& r : live) idx.add(r);
  const usize rounds = live.size();
  for (usize round = 0; round <= rounds; ++round) {
    for (const uptr at : {0x17fff, 0x18000, 0x20000, 0x201ff, 0x20200, 0x3bfff, 0x3c000, 0x40000, 0x40001})
      for (const usize len : {0, 1, 0x10000}) CHECK(idx.meets(at, len) == scan(live, at, len));
    if (!live.empty()) {
      idx.remove(live.front());
      live.erase(live.begin());
    }
  }
  CHECK(idx.empty());
  idx.add(std::pair{~uptr{0} - 5, usize{0xFFFF'FFFF}});
  CHECK(idx.meets(~uptr{0} - 1, 0));
  CHECK(!idx.meets(0, 1));
  idx.add(std::nullopt);  // a page destination names no address
  idx.remove(std::nullopt);
}

TEST(dstorage_indexed_pager_queries_match_scanning_a_mixed_storage_batch) {
  u32 rng = 0x1254'ed99u;
  const auto next = [&] {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return static_cast<usize>(rng);
  };
  ds::Destinations index;
  std::vector<std::pair<uptr, usize>> live;
  for (int i = 0; i < 500; ++i) {
    const uptr at = next() % (usize{192} << 20);
    const usize len = usize{4096} << (next() % 7);
    live.emplace_back(at, len);
  }
  for (const auto& d : live) index.add(d);
  usize met = 0;
  for (int i = 0; i < 2048; ++i) {
    const uptr at = (next() % 8192) << 16;
    const usize len = usize{65536} << (next() % 3);
    const bool indexed = index.meets(at, len);
    CHECK(indexed == scan(live, at, len));
    met += indexed;
  }
  CHECK(met > 0 && met < 2048);
}

// dstorage.rs

// The queue's table has spare slots past the 2020 ones, each its own logging
// stub, so a newer method never jumps past the table.
TEST(dstorage_the_queue_table_has_room_after_its_last_method) {
  const auto table = dd::queue_table_for_tests();
  REQUIRE(table.size() >= 16);
  for (usize i = 12; i < table.size(); ++i) {
    CHECK(table[i] != nullptr);
    for (usize k = 12; k < i; ++k) CHECK(table[k] != table[i]);
  }
}

TEST(dstorage_the_staging_gate_charges_plain_files_and_the_overlapping_decode_buffers) {
  ds::Request base{};
  base.destination_size = 64 << 20;
  base.source_size = 8 << 20;
  base.intermediate_size = 24 << 20;
  const auto size = [&](u64 options) {
    ds::Request r = base;
    r.options = options;
    return dd::staging_bytes(r);
  };
  CHECK(size(0) * 4 == 32 * kMiB);
  CHECK(size(ds::kMemorySource) == 0);
  CHECK(size(ds::kZlib) == 8 * kMiB);
  CHECK(size(ds::kZlib | 2) == 32 * kMiB);
  CHECK(size(ds::kMemorySource | ds::kZlib | 2) == 24 * kMiB);
}

TEST(dstorage_cancelling_a_queue_leaves_an_overlapping_running_read_protected) {
  void* a = make_queue();
  void* b = make_queue();
  u8 bytes[96] = {};
  u8 source[32];
  std::memset(source, 1, sizeof source);
  const uptr at = reinterpret_cast<uptr>(&bytes[0]);
  ds::Request r{};
  r.options = ds::kMemorySource;
  r.destination = bytes;
  r.destination_size = 32;
  r.source = source;
  r.source_size = 32;
  enqueue(a, r);
  enqueue(b, r);
  ds::Request other = r;
  other.destination = bytes + 64;
  enqueue(b, other);
  CHECK(ds::destination_in_flight(at + 64, 32));
  CHECK(ds::destination_in_flight(at, 32));
  // The first queue's read runs (held: no worker has it); the second queue
  // is cancelled with the same destination unsubmitted.
  REQUIRE(dd::submit_and_start_for_tests(a));
  close_queue(b);
  CHECK(!ds::destination_in_flight(at + 64, 32));
  CHECK(ds::destination_in_flight(at + 31, 1));
  dd::finish_for_tests(kInvalidArg);
  CHECK(!ds::destination_in_flight(at, 32));
  release(a);
  release(b);
}

TEST(dstorage_workers_are_capped_by_installed_memory) {
  CHECK(dd::workers_for(15, 16) == 4);
  CHECK(dd::workers_for(16, 16) == 4);
  CHECK(dd::workers_for(17, 16) == 6);
  CHECK(dd::workers_for(23, 16) == 6);
  CHECK(dd::workers_for(24, 16) == 6);
  CHECK(dd::workers_for(25, 16) == 12);
  CHECK(dd::workers_for(31, 24) == 12);
  CHECK(dd::workers_for(32, 16) == 12);
  CHECK(dd::workers_for(33, 32) == 16);
  CHECK(dd::workers_for(63, 32) == 16);
  CHECK(dd::workers_for(64, 32) == 16);
  CHECK(dd::workers_for(65, 32) == 24);
  CHECK(dd::workers_for(128, 32) == 24);
  CHECK(dd::workers_for(std::nullopt, 12) == 8);
  CHECK(dd::workers_for(32, 4) == 4);
  CHECK(dd::workers_for(16, 0) == 1);
}

TEST(dstorage_submit_keeps_command_capacity_and_global_read_order_across_batches) {
  dd::TestLanes lanes(32 * kMiB);
  lanes.add_lane(1, 0, 8);
  lanes.add_lane(2, 0, 8);
  std::optional<usize> capacity;
  usize batch = 0;
  for (const u64 id : {1, 2, 1}) {
    for (usize item = 0; item < 4; ++item) lanes.push(id, 16, 0, batch * 4 + item);
    if (id == 1) {
      if (!capacity) capacity = lanes.unsubmitted_capacity(1);
      CHECK(lanes.unsubmitted_capacity(1) == *capacity);
    }
    lanes.submit(id);
    CHECK(lanes.unsubmitted_count(id) == 0);
    if (id == 1) CHECK(lanes.unsubmitted_capacity(1) == *capacity);
    ++batch;
  }
  CHECK(lanes.next_seq() == 12);
  const auto reads = lanes.reads();
  REQUIRE(reads.size() == 12);
  for (u64 n = 0; n < 12; ++n) CHECK(reads[n] == std::pair(n, n));
  lanes.submit(1);
  CHECK(lanes.next_seq() == 12);
  CHECK(lanes.unsubmitted_capacity(1) == *capacity);
}

TEST(dstorage_repeated_submit_preserves_status_boundaries_and_releases_status_ownership) {
  void* array = status_array(2);
  dd::TestLanes lanes(32 * kMiB);
  lanes.add_lane(1, 0, 8);
  for (int round = 0; round < 3; ++round) {
    lanes.push(1, 16);
    lanes.push_status(1, array, 0);
    lanes.push(1, 16);
    lanes.push_status(1, array, 1);
    lanes.submit(1);
    CHECK(refs(array) == 3);
    const auto first = lanes.start();
    const auto second = lanes.start();
    REQUIRE(first.has_value() && second.has_value());
    lanes.finish(second->handle, kInvalidArg);
    CHECK(result(array, 0) == kPending);
    CHECK(result(array, 1) == kPending);
    lanes.finish(first->handle);
    CHECK(result(array, 0) == 0);
    CHECK(result(array, 1) == kInvalidArg);
    CHECK(refs(array) == 1);
    CHECK(lanes.statuses(1) == 0);
    CHECK(lanes.running(1) == 0);
  }
  release(array);
}

TEST(dstorage_closing_unsubmitted_status_releases_ownership_without_completing_it) {
  void* queue = make_queue();
  void* array = status_array(1);
  enqueue_status(queue, array, 0);
  CHECK(refs(array) == 2);
  close_queue(queue);
  CHECK(result(array, 0) == kPending);
  CHECK(refs(array) == 1);
  release(queue);
  release(array);
}

TEST(dstorage_start_bypasses_head_of_line_blocking_across_lanes_and_allows_first_large_request) {
  dd::TestLanes lanes(16 * kMiB);
  lanes.add_lane(1, 1, 8);
  lanes.add_lane(2, 0, 8);

  // The first large request (larger than the staging) is still allowed when nothing is staged.
  lanes.push_read(1, 20 << 20);
  const auto large = lanes.start();
  REQUIRE(large.has_value());
  CHECK(large->lane == 1);
  CHECK(lanes.staged() == 20 * kMiB);
  lanes.release_staging(large->handle);
  CHECK(lanes.staged() == 0);
  CHECK(lanes.staging_of(large->handle) == 0);
  lanes.finish(large->handle);
  CHECK(lanes.staged() == 0);

  // 10 MiB in flight; the high-priority lane 1 wants 12 MiB (does not fit),
  // the normal-priority lane 2 wants 4 MiB (fits): lane 2 starts.
  lanes.push_read(2, 10 << 20);
  const auto hold = lanes.start();
  REQUIRE(hold.has_value());
  CHECK(lanes.staged() == 10 * kMiB);
  lanes.push_read(1, 12 << 20);
  lanes.push_read(2, 4 << 20);
  const auto small = lanes.start();
  REQUIRE(small.has_value());
  CHECK(small->lane == 2);
  CHECK(lanes.staged() == 14 * kMiB);
  CHECK(!lanes.starved());

  // Now only lane 1's 12 MiB remains and does not fit: starved.
  CHECK(!lanes.start().has_value());
  CHECK(lanes.starved());

  lanes.finish(hold->handle);
  lanes.finish(small->handle);
  CHECK(lanes.staged() == 0);
  const auto now_fits = lanes.start();
  REQUIRE(now_fits.has_value());
  CHECK(now_fits->lane == 1);
  lanes.finish(now_fits->handle);
}

TEST(dstorage_start_prevents_hol_starvation_under_sustained_small_requests) {
  // 1. A sustained stream of small requests while a held job keeps staging above 0.
  {
    dd::TestLanes lanes(16 * kMiB);
    lanes.add_lane(1, 1, 32);
    lanes.add_lane(2, 0, 64);
    lanes.push_read(2, 10 << 20);
    const auto hold = lanes.start();
    REQUIRE(hold.has_value());
    CHECK(lanes.staged() == 10 * kMiB);
    lanes.push_read(1, 12 << 20);
    for (int i = 0; i < 8; ++i) lanes.push_read(2, 2 << 20);
    usize bypasses = 0;
    for (usize i = 0; i < dd::kMaxHolBypass + 4; ++i) {
      const auto job = lanes.start();
      if (!job) {
        CHECK(lanes.starved());
        break;
      }
      CHECK(job->lane == 2);
      ++bypasses;
      lanes.finish(job->handle);
      lanes.push_read(2, 2 << 20);
    }
    CHECK(bypasses == dd::kMaxHolBypass);
    lanes.finish(hold->handle);
    CHECK(lanes.staged() == 0);
    const auto large = lanes.start();
    REQUIRE(large.has_value());
    CHECK(large->lane == 1);
    CHECK(large->staging == 12 * kMiB);
    lanes.finish(large->handle);
  }
  // 2. A partial drain: the hold finishes while a 6 MiB bypass stays in
  //    flight; further 6 MiB requests cannot keep 6 MiB staged for ever.
  {
    dd::TestLanes lanes(16 * kMiB);
    lanes.add_lane(1, 1, 32);
    lanes.add_lane(2, 0, 64);
    lanes.push_read(2, 8 << 20);
    const auto hold = lanes.start();
    REQUIRE(hold.has_value());
    lanes.push_read(1, 12 << 20);
    lanes.push_read(2, 6 << 20);
    lanes.push_read(2, 6 << 20);
    auto in_flight = lanes.start();
    REQUIRE(in_flight.has_value());
    CHECK(in_flight->lane == 2);
    lanes.finish(hold->handle);
    CHECK(lanes.staged() == 6 * kMiB);
    usize total_bypasses = 1;
    for (usize i = 0; i < dd::kMaxHolBypass; ++i) {
      lanes.push_read(2, 6 << 20);
      const auto next = lanes.start();
      if (!next) {
        CHECK(lanes.starved());
        break;
      }
      CHECK(next->lane == 2);
      ++total_bypasses;
      lanes.finish(in_flight->handle);
      in_flight = next;
    }
    CHECK(total_bypasses == dd::kMaxHolBypass);
    CHECK(!lanes.start().has_value());
    CHECK(lanes.starved());
    lanes.finish(in_flight->handle);
    CHECK(lanes.staged() == 0);
    const auto large = lanes.start();
    REQUIRE(large.has_value());
    CHECK(large->lane == 1);
    lanes.finish(large->handle);
  }
  // 3. An oversized winner (larger than the staging) still starts once
  //    nothing is staged, even with the small stream.
  {
    dd::TestLanes lanes(16 * kMiB);
    lanes.add_lane(1, 1, 32);
    lanes.add_lane(2, 0, 64);
    lanes.push_read(2, 10 << 20);
    const auto hold = lanes.start();
    REQUIRE(hold.has_value());
    lanes.push_read(1, 20 << 20);
    for (int i = 0; i < 8; ++i) lanes.push_read(2, 2 << 20);
    for (usize i = 0; i < dd::kMaxHolBypass; ++i) {
      const auto job = lanes.start();
      REQUIRE(job.has_value());
      CHECK(job->lane == 2);
      lanes.finish(job->handle);
      lanes.push_read(2, 2 << 20);
    }
    CHECK(!lanes.start().has_value());
    CHECK(lanes.starved());
    lanes.finish(hold->handle);
    CHECK(lanes.staged() == 0);
    const auto oversized = lanes.start();
    REQUIRE(oversized.has_value());
    CHECK(oversized->lane == 1);
    CHECK(lanes.staged() == 20 * kMiB);
    lanes.finish(oversized->handle);
    const auto resumed = lanes.start();
    REQUIRE(resumed.has_value());
    CHECK(resumed->lane == 2);
    lanes.finish(resumed->handle);
  }
}

// Reads dropped unrun: a GPU layer that answers "a transient mip buffer" for
// one address is told the read failed, once, and never from a drop without
// a landing.
namespace {
struct MipTold {
  uptr buffer = 0;
  int landed_failed = 0, landed_ok = 0, dropped = 0;
};
MipTold g_mip;

struct MipHooks {
  hle::GpuHooks before = hle::gpu_hooks();
  explicit MipHooks(void* buffer) {
    g_mip = {};
    g_mip.buffer = reinterpret_cast<uptr>(buffer);
    hle::GpuHooks hooks = before;
    hooks.mips_destination = [](uptr at, usize) {
      hle::MipDestination d;
      if (at == g_mip.buffer) {
        d.kind = hle::MipDestination::Kind::Buffer;
        d.token = 7;
      }
      return d;
    };
    hooks.mips_landed = [](hle::MipDestination into, bool ok) {
      if (into.kind != hle::MipDestination::Kind::Buffer) return;
      ++(ok ? g_mip.landed_ok : g_mip.landed_failed);
    };
    hooks.mips_dropped = [](hle::MipDestination into) {
      if (into.kind == hle::MipDestination::Kind::Buffer) ++g_mip.dropped;
    };
    hle::set_gpu_hooks(hooks);
  }
  ~MipHooks() { hle::set_gpu_hooks(before); }
};

ds::Request mip_request(void* buffer, u64 options, u32 source_size) {
  ds::Request r{};
  r.options = options;
  r.destination = buffer;
  r.destination_size = 64;
  r.source_size = source_size;
  return r;
}
}  // namespace

TEST(dstorage_close_lane_releases_unsubmitted_mip_destinations) {
  u8 buffer[64] = {};
  const MipHooks hooks(buffer);
  void* q = make_queue();
  enqueue(q, mip_request(buffer, ds::kMemorySource, 64));
  CHECK(g_mip.landed_failed == 0);
  close_queue(q);
  CHECK(g_mip.landed_failed == 1 && g_mip.landed_ok == 0 && g_mip.dropped == 0);
  CHECK(!ds::destination_in_flight(reinterpret_cast<uptr>(&buffer[0]), 64));
  release(q);
}

TEST(dstorage_close_lane_releases_submitted_unstarted_mip_destinations) {
  u8 buffer[64] = {};
  const MipHooks hooks(buffer);
  void* q = make_queue();
  // One byte of staging is held while a read whose staging is the whole
  // buffer is submitted, so no worker starts it before the queue is closed.
  const u64 staging = dd::hold_staging_for_tests(true);
  enqueue(q, mip_request(buffer, 0, static_cast<u32>(std::min<u64>(std::max<u64>(staging, 1), 0xFFFF'FFFFu))));
  submit(q);
  CHECK(dd::submitted_reads_for_tests(q) == 1);
  close_queue(q);
  dd::hold_staging_for_tests(false);
  CHECK(g_mip.landed_failed == 1 && g_mip.landed_ok == 0 && g_mip.dropped == 0);
  release(q);
}

TEST(dstorage_enqueue_on_closed_queue_releases_mip_destination) {
  u8 buffer[64] = {};
  const MipHooks hooks(buffer);
  void* q = make_queue();
  close_queue(q);
  enqueue(q, mip_request(buffer, ds::kMemorySource, 64));
  CHECK(g_mip.landed_failed == 1 && g_mip.landed_ok == 0 && g_mip.dropped == 0);
  release(q);
}

// store.rs

namespace {

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* label) {
    static int next = 0;
    std::error_code ec;
    path = check::work_dir() / "larp-dstorage-test" /
           ("store-" + std::string(label) + "-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(next++));
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }
  ~TempDir() {
    st::detail::forget_reader_for_tests();
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

st::FileId fake_file(std::string_view path) {
  st::FileId id;
  for (const char c : path) id.path += (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
  id.path_hash = st::detail::fnv(std::span<const u8>(reinterpret_cast<const u8*>(id.path.data()), id.path.size()));
  id.size = 123'456;
  id.time = 789'012;
  return id;
}

ds::Request fake_request(u64 offset, usize len) {
  ds::Request r{};
  r.options = ds::kBcpack;
  r.destination_size = static_cast<u32>(len);
  r.offset = offset;
  r.source_size = static_cast<u32>(len / 2);
  return r;
}

bool same(std::span<const u8> a, const std::vector<u8>& b) { return std::ranges::equal(a, b); }
using Outcome = st::detail::Private::Outcome;

}  // namespace

TEST(dstorage_store_cap_parsing_saturates_without_overflow) {
  CHECK(st::detail::parse_cap_bytes(std::nullopt) == u64{256} << 30);
  CHECK(st::detail::parse_cap_bytes("0") == 0);
  CHECK(st::detail::parse_cap_bytes(" 64 ") == u64{64} << 30);
  CHECK(st::detail::parse_cap_bytes("not-a-number") == u64{256} << 30);
  CHECK(st::detail::parse_cap_bytes("18446744073709551615") == ~u64{0});
}

TEST(dstorage_store_roundtrip_write_reload_and_read_small_and_large_entries) {
  const TempDir dir("roundtrip");
  const st::FileId file = fake_file("G:\\data\\textures.rpf");
  std::vector<u8> small(4096), large((16 << 10) + 8192);
  for (usize i = 0; i < small.size(); ++i) small[i] = static_cast<u8>(i * 31);
  for (usize i = 0; i < large.size(); ++i) large[i] = static_cast<u8>(i * 17 + 3);
  const ds::Request r_small = fake_request(0x1000, small.size()), r_large = fake_request(0x2000, large.size());
  u64 index_end = 0, data_end = 0;
  {
    st::detail::Private store(dir.path, 64 * kMiB);
    REQUIRE(store.load());
    CHECK(store.append(file, r_small, small) == Outcome::Stored);
    CHECK(store.append(file, r_small, small) == Outcome::Duplicate);
    CHECK(store.append(file, r_large, large) == Outcome::Stored);
    const auto hit_small = store.get(file, r_small);
    const auto hit_large = store.get(file, r_large);
    REQUIRE(hit_small.has_value() && hit_large.has_value());
    CHECK(same(hit_small->bytes(), small));
    CHECK(same(hit_large->bytes(), large));
    // Torn trailing bytes on both files: a reload cuts them off.
    index_end = store.index_end();
    data_end = store.data_end();
    const std::vector<u8> torn(13, 0xAB), loose(77, 0xCD);
    CHECK(store.write_index(index_end, torn));
    CHECK(store.write_data(data_end, loose));
  }
  st::detail::Private reloaded(dir.path, 64 * kMiB);
  REQUIRE(reloaded.load());
  CHECK(reloaded.index_end() == index_end);
  CHECK(reloaded.data_end() == data_end);
  const auto hit_small = reloaded.get(file, r_small);
  const auto hit_large = reloaded.get(file, r_large);
  REQUIRE(hit_small.has_value() && hit_large.has_value());
  CHECK(same(hit_small->bytes(), small));
  CHECK(same(hit_large->bytes(), large));
  // An entry past the cap is not stored.
  reloaded.close_files();
  st::detail::Private tiny(dir.path, data_end + 16);
  REQUIRE(tiny.load());
  CHECK(tiny.append(file, fake_request(0x3000, small.size()), small) == Outcome::OverCap);
}

TEST(dstorage_store_reader_scratch_buffer_reused_and_outlier_not_retained) {
  const TempDir dir("scratch");
  st::detail::Private store(dir.path, 64 * kMiB);
  REQUIRE(store.load());
  const st::FileId file = fake_file("G:\\data\\mips.rpf");
  const std::vector<u8> normal(256 << 10, 0x5A), outlier((8 << 20) + 4096, 0xA5);
  const ds::Request r_normal = fake_request(0x100, normal.size()), r_outlier = fake_request(0x200, outlier.size());
  CHECK(store.append(file, r_normal, normal) == Outcome::Stored);
  CHECK(store.append(file, r_outlier, outlier) == Outcome::Stored);
  st::detail::drop_reader_scratch_for_tests();
  uptr first = 0, second = 0;
  {
    const auto s = store.get(file, r_normal);
    REQUIRE(s.has_value());
    CHECK(same(s->bytes(), normal));
    first = reinterpret_cast<uptr>(s->record.data());
  }
  {
    const auto s = store.get(file, r_normal);
    REQUIRE(s.has_value());
    CHECK(same(s->bytes(), normal));
    second = reinterpret_cast<uptr>(s->record.data());
  }
  CHECK(first == second);  // steady hits reuse the scratch buffer
  {
    const auto s = store.get(file, r_outlier);
    REQUIRE(s.has_value());
    CHECK(same(s->bytes(), outlier));
    CHECK(s->record.capacity() > (usize{8} << 20));
  }
  CHECK(st::detail::reader_scratch_capacity_for_tests() <= (usize{8} << 20));
}

TEST(dstorage_store_reader_recovers_after_transient_open_failure) {
  const TempDir dir("recover");
  st::detail::Private store(dir.path, 16 * kMiB);
  const st::FileId file = fake_file("G:\\data\\transient.rpf");
  const std::vector<u8> payload(4096, 0x33);
  const ds::Request r = fake_request(0x400, payload.size());
  // Before the data file exists a read finds no reader, and that is not for good.
  st::detail::forget_reader_for_tests();
  CHECK(store.no_reader(file, r));
  REQUIRE(store.load());
  CHECK(store.append(file, r, payload) == Outcome::Stored);
  const auto stored = store.get(file, r);
  REQUIRE(stored.has_value());
  CHECK(same(stored->bytes(), payload));
}

TEST(dstorage_store_corrupt_record_evicted_without_affecting_other_keys) {
  const TempDir dir("corrupt");
  st::detail::Private store(dir.path, 16 * kMiB);
  REQUIRE(store.load());
  const st::FileId file = fake_file("G:\\data\\crc.rpf");
  const std::vector<u8> a(1024, 0x11), b(1024, 0x22);
  const ds::Request r_a = fake_request(0x10, a.size()), r_b = fake_request(0x20, b.size());
  CHECK(store.append(file, r_a, a) == Outcome::Stored);
  CHECK(store.append(file, r_b, b) == Outcome::Stored);
  // One byte inside `a`'s payload flipped.
  const auto at = store.payload_offset(file, r_a);
  REQUIRE(at.has_value());
  const u8 flipped = 0xFF;
  CHECK(store.write_data(*at, std::span<const u8>(&flipped, 1)));
  CHECK(!store.get(file, r_a).has_value());
  CHECK(!store.holds(file, r_a));
  const auto hit = store.get(file, r_b);
  REQUIRE(hit.has_value());
  CHECK(same(hit->bytes(), b));
}

TEST(dstorage_store_streaming_index_load_spans_multiple_chunks) {
  const TempDir dir("chunks");
  constexpr usize kChunk = 910, kCount = kChunk + 37;
  const st::FileId file = fake_file("G:\\data\\many.rpf");
  {
    st::detail::Private store(dir.path, 64 * kMiB);
    REQUIRE(store.load());
    for (usize i = 0; i < kCount; ++i) {
      const std::vector<u8> payload(64, static_cast<u8>(i));
      REQUIRE(store.append(file, fake_request(i * 64, 64), payload) == Outcome::Stored);
    }
  }
  st::detail::Private reloaded(dir.path, 64 * kMiB);
  REQUIRE(reloaded.load());
  CHECK(reloaded.entries() == kCount);
  for (const usize i : {usize{0}, kChunk - 1, kChunk, kCount - 1}) {
    const auto got = reloaded.get(file, fake_request(i * 64, 64));
    REQUIRE(got.has_value());
    CHECK(same(got->bytes(), std::vector<u8>(64, static_cast<u8>(i))));
  }
}

// The index's entries have a limit of their own (the table is in memory: a
// zlib-only route adds tens of thousands of small results, larp #3629's
// review). At the limit nothing more is added; what is there stays readable,
// also after a reload under a smaller limit.
TEST(dstorage_store_stops_adding_at_its_entry_limit) {
  const TempDir dir("entries");
  const st::FileId file = fake_file("G:\\data\\small.rpf");
  static_assert(st::detail::kMaxEntries == 917'504);
  const std::vector<u8> payload(256, 0x5A);
  {
    st::detail::Private store(dir.path, 64 * kMiB, 8);
    REQUIRE(store.load());
    for (u64 i = 0; i < 8; ++i) CHECK(store.append(file, fake_request(i * 0x1000, payload.size()), payload) == Outcome::Stored);
    CHECK(store.entries() == 8);
    const u64 end = store.data_end();
    CHECK(store.append(file, fake_request(0x100000, payload.size()), payload) == Outcome::OverCap);
    CHECK(store.append(file, fake_request(0, payload.size()), payload) == Outcome::Duplicate);
    CHECK(store.entries() == 8);
    CHECK(store.data_end() == end);
    CHECK(!store.holds(file, fake_request(0x100000, payload.size())));
    const auto got = store.get(file, fake_request(0x3000, payload.size()));
    REQUIRE(got.has_value());
    CHECK(same(got->bytes(), payload));
  }
  {
    // Reloaded under a smaller limit: the first entries, no more.
    st::detail::Private fewer(dir.path, 64 * kMiB, 5);
    REQUIRE(fewer.load());
    CHECK(fewer.entries() == 5);
    CHECK(fewer.append(file, fake_request(0x200000, payload.size()), payload) == Outcome::OverCap);
    fewer.close_files();
  }
  // And under the usual one: all eight, and room for more.
  st::detail::Private usual(dir.path, 64 * kMiB);
  REQUIRE(usual.load());
  CHECK(usual.entries() == 8);
  CHECK(usual.append(file, fake_request(0x300000, payload.size()), payload) == Outcome::Stored);
}

// Upstream #5461: a queued read holds a reference on its file object from the
// enqueue until it has run or is dropped unrun, so the title may let go of its
// own reference as soon as it has enqueued.
TEST(dstorage_queued_reads_hold_their_file) {
  const auto path = check::work_dir() / "larp-dstorage-file-refs.bin";
  {
    std::vector<u8> data(64, 7);
    FILE* f = nullptr;
    REQUIRE(_wfopen_s(&f, path.c_str(), L"wb") == 0);
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
  }
  void* file = dd::open_file_for_tests(path, false);
  REQUIRE(file != nullptr);
  CHECK(dd::file_refs_for_tests(file) == 1);
  void* a = make_queue();
  void* b = make_queue();
  u8 out[2][16] = {};
  ds::Request r{};
  r.source = file;
  r.source_size = 16;
  r.destination = out[0];
  r.destination_size = 16;
  enqueue(a, r);
  r.destination = out[1];
  enqueue(b, r);
  CHECK(dd::file_refs_for_tests(file) == 3);
  // A memory source is no file: nothing is counted for it.
  u8 memory[16] = {};
  ds::Request m{};
  m.options = ds::kMemorySource;
  m.source = memory;
  m.source_size = 16;
  m.destination = out[1];
  m.destination_size = 16;
  enqueue(b, m);
  CHECK(dd::file_refs_for_tests(file) == 3);
  // The first queue's read starts (held: no worker has it); the second
  // queue is closed with its read unsubmitted, which lets go of it.
  REQUIRE(dd::submit_and_start_for_tests(a));
  CHECK(dd::file_refs_for_tests(file) == 3);
  close_queue(b);
  CHECK(dd::file_refs_for_tests(file) == 2);
  dd::finish_for_tests(std::nullopt);
  CHECK(dd::file_refs_for_tests(file) == 1);
  dd::release_file_for_tests(file);
  release(a);
  release(b);
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

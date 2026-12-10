// The console's DirectStorage (`XCRDAPI.dll`), port of larp-hle
// modules/dstorage.rs: a factory that opens files and creates request queues
// and status arrays the title polls. The interfaces grew since 2020 (new
// ids, new slots); the slots here are the ones the title calls, read from
// its call sites. Slots nobody has needed yet log their offset.
//
// Submitted requests of every queue run on one pool of workers, as the
// console's hardware runs them: in parallel, started in queue order, queues
// served by weighted round robin over their priorities (about 10x per level,
// counted in bytes), with at most the staging buffer's worth of compressed
// source in flight. Each request reads its source (a file or memory),
// inflates zlib data and/or unpacks BCPack data, and writes the destination,
// an address (a request whose destination is physical pages fails).
// Completion is what stays in order: a status entry is written once every
// request enqueued before it on its queue has finished, with the first
// failure (in queue order) since the previous status entry, or success.
//
// A BCPack request from a file is served from the decoded-result store when
// it holds the same request's bytes, and kept there when not (store.h).
#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/xgameruntime.h"
#include "larp/hle/registry.h"

namespace larp::hle::dstorage {

using xgameruntime::Guid;
using xgameruntime::Hresult;

// The factory interface the title asks for.
inline constexpr Guid kFactory{0x6295'9d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
inline constexpr Hresult kNoInterface = static_cast<Hresult>(0x80004002u);
inline constexpr Hresult kOutOfMemory = static_cast<Hresult>(0x8007000Eu);
// HRESULT_FROM_WIN32(ERROR_HANDLE_EOF): the source ends early.
inline constexpr Hresult kEndOfFile = static_cast<Hresult>(0x80070026u);
// HRESULT_FROM_WIN32(ERROR_INVALID_DATA): a bad compressed stream.
inline constexpr Hresult kInvalidData = static_cast<Hresult>(0x8007000Du);

// Request options.
// Inflate zlib (RFC 1950) data.
inline constexpr u64 kZlib = 1;
// Bits 1-4: decode BCPack data of this BC format number (0: none).
inline constexpr u64 kBcpack = u64{0xf} << 1;
// The destination is physical pages (the title's streaming pager's pool
// named its pages so; it does not run): such a request fails, said once.
inline constexpr u64 kPageDestination = u64{1} << 21;
inline constexpr u64 kMemorySource = u64{1} << 22;
// Bits 5-20 select a further transform, bit 23 a source in physical pages;
// the title's packages need neither, so requests with them fail.

// A read request as the title builds it, 0x48 bytes.
struct Request {
  u64 options;
  // An address, or with kPageDestination an array of 64 KiB page numbers.
  void* destination;
  // With kPageDestination, the low 16 bits: where in the first page it starts.
  u64 page_offset;
  u32 destination_size;
  // Our file object, or with kMemorySource an address.
  const void* source;
  u64 offset;
  u32 source_size;
  // Compressed size between two decompression stages.
  u32 intermediate_size;
  // Matched by cancellation; the title leaves it 0.
  u64 tag;
  const char* name;
};
static_assert(sizeof(Request) == 0x48);
static_assert(offsetof(Request, destination_size) == 0x18 && offsetof(Request, source) == 0x20 &&
              offsetof(Request, source_size) == 0x30 && offsetof(Request, name) == 0x40);

// The queue's description: as in 2020 (source type, capacity, priority,
// name), plus a field the title sets to 1.
struct QueueDesc {
  u64 source_type;
  u16 capacity;
  i8 priority;
  const char* name;
  u64 unknown;
};
static_assert(sizeof(QueueDesc) == 32 && offsetof(QueueDesc, name) == 16);

Hresult DStorageGetFactory(const Guid* iid, void** out);

// Keeps BCPack requests' decoded bytes in `dir` (a folder of the cache)
// across runs (store.h).
void use_cache(const Path& dir);

// Whether a read the layer serves, enqueued and not finished or dropped,
// writes title memory in [at, at + len) by address: the streaming
// allocator's question before it hands a released block out again.
[[nodiscard]] bool destination_in_flight(uptr at, usize len);

[[nodiscard]] HleModule module();

namespace detail {
// The range of title memory a read writes, if it names it by address.
[[nodiscard]] inline bool address_destination(const Request& r, uptr& at, usize& len) noexcept {
  if ((r.options & kPageDestination) != 0) return false;
  at = reinterpret_cast<uptr>(r.destination);
  len = r.destination_size;
  return true;
}
[[nodiscard]] inline std::optional<std::pair<uptr, usize>> destination_range(const Request& r) noexcept {
  uptr at;
  usize len;
  if (!address_destination(r, at, len)) return std::nullopt;
  return std::pair{at, len};
}
// Staging bytes a request holds while it runs: what it buffers between the
// file and the destination. Plain file reads have a bounce buffer too; zlib
// before BCPack also holds the inflated source alongside the input.
[[nodiscard]] inline u64 staging_bytes(const Request& r) noexcept {
  const bool file = (r.options & kMemorySource) == 0;
  const bool two_stages = (r.options & kZlib) != 0 && (r.options & kBcpack) != 0;
  return (file ? u64{r.source_size} : 0) + (two_stages ? u64{r.intermediate_size} : 0);
}
// The most smaller requests that go before a winner by virtual time whose
// request does not fit the staging left, before nothing starts until the
// staging in flight has drained.
inline constexpr usize kMaxHolBypass = 4;
// The default count of workers for a machine with `ram_gib` of memory (the
// tiers of the GPU layer's pipeline workers: 4 up to 16 GiB, 6 up to 24, 12
// up to 32, 16 up to 64, 24 above, 8 if unknown) and `parallelism` threads.
[[nodiscard]] usize memory_cap(std::optional<u64> ram_gib) noexcept;
[[nodiscard]] usize workers_for(std::optional<u64> ram_gib, usize parallelism) noexcept;
// The queue classes: low, normal, high and real-time, as the console's.
inline constexpr usize kPriorityClasses = 4;
// The queue class of a priority (-1 low ... 2 real-time and above). Real-time
// is a class of its own (upstream #4014), not one with high.
[[nodiscard]] inline usize class_of(i8 priority) noexcept {
  return static_cast<usize>((priority < -1 ? -1 : priority > 2 ? 2 : priority) + 1);
}

// For tests. The queue's method table; a scheduler's lanes of their own (no
// workers: the test starts and finishes the reads); and the process's
// scheduler held still around one read.
[[nodiscard]] std::span<const void* const> queue_table_for_tests() noexcept;
class TestLanes {
 public:
  struct Started {
    u64 lane = 0;
    u64 seq = 0;
    u64 staging = 0;
    usize handle = 0;
  };
  explicit TestLanes(u64 staging);
  ~TestLanes();
  TestLanes(const TestLanes&) = delete;
  TestLanes& operator=(const TestLanes&) = delete;
  void add_lane(u64 id, i8 priority, u16 capacity);
  // An unsubmitted read of `source_size` bytes from a file (no destination).
  void push(u64 id, u32 source_size, u64 options = 0, u64 tag = 0);
  // An unsubmitted status entry of a status array the factory made.
  void push_status(u64 id, void* array, u32 index);
  void submit(u64 id);
  void push_read(u64 id, u32 source_size) {
    push(id, source_size);
    submit(id);
  }
  [[nodiscard]] std::optional<Started> start();
  void release_staging(usize handle);
  [[nodiscard]] u64 staging_of(usize handle) const;
  void finish(usize handle, std::optional<Hresult> failed = std::nullopt);
  [[nodiscard]] u64 staged() const;
  [[nodiscard]] bool starved() const;
  [[nodiscard]] u64 next_seq() const;
  // Every submitted read not started: (sequence number, tag), sorted.
  [[nodiscard]] std::vector<std::pair<u64, u64>> reads() const;
  [[nodiscard]] usize unsubmitted_capacity(u64 id) const;
  [[nodiscard]] usize unsubmitted_count(u64 id) const;
  [[nodiscard]] usize statuses(u64 id) const;
  [[nodiscard]] usize running(u64 id) const;

 private:
  struct Impl;
  Impl* impl_;
};
// Submits the queue's commands and starts its first read under one hold of
// the scheduler, keeping the job: no worker runs it. False if another
// lane's read started instead. Then its end.
[[nodiscard]] bool submit_and_start_for_tests(void* queue_object);
void finish_for_tests(std::optional<Hresult> failed);
// Holds one byte of staging (or gives it back); the staging limit.
u64 hold_staging_for_tests(bool hold);
[[nodiscard]] usize submitted_reads_for_tests(void* queue_object);
// A file object over `path` as open_file makes one, with the drive's answer
// to "does it seek" given (none: the host cannot tell) and, with `share`
// false, opened so that the host refuses to open it again; null if it does
// not open. And the same through open_file itself (the drive is asked).
[[nodiscard]] void* open_file_for_tests(const Path& path, std::optional<bool> seeks, bool share = true);
[[nodiscard]] void* open_file_as_the_title_for_tests(const Path& path);
void release_file_for_tests(void* file);
// One read of a file object, as a worker reads a request's source.
[[nodiscard]] Hresult read_for_tests(void* file, u64 offset, std::span<u8> out);
// The handles of their own the file's reads have given back, and whether
// the file opens more of them.
[[nodiscard]] usize readers_for_tests(void* file);
[[nodiscard]] bool side_by_side_for_tests(void* file);
// Whether the drive under `path` pays for seeks (none: the host cannot tell).
[[nodiscard]] std::optional<bool> seek_penalty_for_tests(const Path& path);
}  // namespace detail

}  // namespace larp::hle::dstorage

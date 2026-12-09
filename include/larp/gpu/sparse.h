// Buffers whose card memory follows their use (port of larp-gpu sparse.rs at
// 06c7b857): ray tracing's structure memory and positions' pool (rt.rs) and
// the buffers of streamed geometry's pieces (pieces.rs), named by addresses
// that must not change but used in a part of their size.
//
// A Sparse is a D3D12 reserved buffer: its address range is its whole size,
// and card memory is mapped into it chunk by chunk, a chunk a whole number of
// 64 KiB tiles (UpdateTileMappings). The memory of a chunk is a piece of a
// heap of heaps.h (kind Card, heaps::Tiles), counted in the memory account
// while the chunk holds it. Reserved resources need tiled resources tier 1
// (tier 2 for the pieces' buffers, whose late copies may touch an unmapped
// chunk); below it, or where the creation fails, make() makes nothing and
// the caller makes the buffer whole. LARP_WINE_NO_SPARSE (on by default
// under Wine) and LARP_RT_WHOLE turn reserved buffers off.
//
// Nothing may touch a chunk that is not mapped, so what uses bytes of a
// buffer holds a Span of them: each chunk it touches counts one more user,
// and a chunk with no memory takes its piece then, at the call, so a want of
// heap memory is known where the work can still be refused. A chunk is
// unmapped (no memory), taken (its piece, the mapping not yet on a queue) or
// mapped. A taken chunk whose users go to none gives its piece back at once;
// a mapped chunk with no user for kIdleUs is unmapped.
//
// The queue operations (`send`, from the host's submission beside its other
// sends, under the submission lock): every taken chunk is mapped on the
// graphics queue; every chunk to be unmapped is mapped to NULL there, and its
// piece goes back once the submission has finished (retired). All of a
// buffer's mappings go to the one queue, so they run in the order decided. A
// send that maps a chunk of the pieces' buffers is followed by the host's
// geometry fence, which the copy queue waits for.
//
// Lock order: the registry's lock is taken under rt's and pieces' locks,
// never before one; under it only the heaps' lock is taken. The submission
// lock is held around send and never taken under the registry's.
//
// host.rs is still the Rust's: the device, its clock, Wine, the retiring and
// the tile sends go through SparseHooks. rt.rs and pieces.rs (every caller)
// are the Rust's. Not ported: the diagnostics-only counts' report.
#pragma once

#include <d3d12.h>

#include <memory>
#include <optional>
#include <tuple>
#include <vector>

#include "larp/core/base.h"
#include "larp/gpu/heaps.h"

namespace larp::gpu::sparse {

// D3D12's tile.
inline constexpr u64 kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
// How long a mapped chunk stands with no user before it is unmapped (us).
inline constexpr u64 kIdleUs = 2'000'000;

// What a buffer is for, for the counts.
enum class Class : usize { Positions = 0, Structures = 1, Geometry = 2 };
inline constexpr usize kClasses = 3;

class Span;

// A reserved buffer, mapped where it is used. Its memory is let go when the
// last holder drops it: the owner and every Span of it.
class Sparse : public std::enable_shared_from_this<Sparse> {
 public:
  // A reserved buffer of `size` bytes (on `chunk`, whole tiles) starting in
  // `state`, with unordered access, nothing mapped. None below the tier its
  // class needs or where it cannot be made (said once).
  [[nodiscard]] static std::shared_ptr<Sparse> make(u64 size, u64 chunk, u32 state, Class cls);
  Sparse(const Sparse&) = delete;
  Sparse& operator=(const Sparse&) = delete;
  ~Sparse();

  // The buffer (its width the size asked for, on its chunk). Borrowed.
  [[nodiscard]] ID3D12Resource* resource() const noexcept { return resource_; }
  [[nodiscard]] u64 width() const noexcept { return width_; }
  // A span of the `len` bytes at `at`: every chunk they touch counts a user
  // more, and one with no memory takes a piece of a heap now. None (counted,
  // said once) where a piece cannot be had: nothing is taken. None too for
  // bytes past its end.
  [[nodiscard]] std::optional<Span> span(u64 at, u64 len);

 private:
  Sparse(u64 id, ID3D12Resource* resource, u64 width, u64 chunk, Class cls) noexcept
      : id_(id), resource_(resource), width_(width), chunk_(chunk), class_(cls) {}
  u64 id_;
  ID3D12Resource* resource_;  // owned reference
  u64 width_;
  u64 chunk_;  // a chunk's bytes: whole tiles
  Class class_;
  friend class Span;
};

// Chunks `first` to `last` of a Sparse in use: mapped from the next
// submission on, and not unmapped while the span is held.
class Span {
 public:
  Span(Span&& other) noexcept;
  Span& operator=(Span&& other) noexcept;
  Span(const Span&) = delete;
  Span& operator=(const Span&) = delete;
  ~Span();
  // Its chunks: the buffer's id, the first and the last.
  [[nodiscard]] std::tuple<u64, u32, u32> chunks() const noexcept;

 private:
  friend class Sparse;
  Span(std::shared_ptr<Sparse> sparse, u32 first, u32 last) noexcept
      : sparse_(std::move(sparse)), first_(first), last_(last) {}
  void release() noexcept;
  std::shared_ptr<Sparse> sparse_;
  u32 first_ = 0, last_ = 0;
};

// A buffer of `cls` was made whole where a reserved one was asked for.
void whole(Class cls) noexcept;
// The buffers' queue operations, ahead of the lists of the submission being
// prepared: every taken chunk mapped; every chunk idle for kIdleUs, and every
// mapped chunk of a buffer that ended, mapped to NULL, its piece going back
// once this submission has finished (and an ended buffer with it).
void send();

// What sparse takes from host.rs.
struct SparseHooks {
  ID3D12Device* (*host_device)() = nullptr;  // host::host()'s device (null: no host)
  u64 (*host_now_us)() = nullptr;            // host::now_us (null: a steady clock)
  bool (*host_on_wine)() = nullptr;          // host::on_wine
  // host::retire of the buffers that ended, then of the pieces given back:
  // takes their references and pieces, let go once no running submission may
  // use them (null: now).
  void (*host_retire)(std::vector<ID3D12Resource*> ended, std::vector<heaps::Tiles> back) = nullptr;
  // Host::tiles_send(unmaps, record): `record(queue, context)` records the
  // tile mappings on the graphics queue, ahead of the submission's lists;
  // `unmaps`: behind every compute flight in the air (null: nothing sent).
  void (*host_tiles_send)(bool unmaps, void (*record)(ID3D12CommandQueue* queue, void* context), void* context) = nullptr;
  void (*host_geometry_tiles_sent)() = nullptr;  // Host::geometry_tiles_sent
};
void set_sparse_hooks(const SparseHooks& hooks) noexcept;

namespace detail {
// A non-empty byte width rounded up to whole chunks; none on overflow or for
// chunk 0.
[[nodiscard]] std::optional<u64> round_up_to_chunk(u64 size, u64 chunk) noexcept;
// The inclusive chunk range touched by a byte span, clamped to the buffer; a
// zero-length use still holds the byte at `at`.
[[nodiscard]] std::optional<std::pair<u32, u32>> span_chunks(u64 width, u64 chunk, u64 at, u64 len) noexcept;
// LARP_* switch words: 1, on, true, yes on; 0, off, false, no and empty off;
// anything else on (with a warning); case and surrounding blanks ignored.
[[nodiscard]] bool switch_on(std::string_view name, std::optional<std::string_view> value);
// Per class: reserved buffers alive, their bytes, bytes of chunks with
// memory, chunks mapped; since the start: buffers made whole, spans refused;
// since the last call: chunks mapped and unmapped.
struct Counts {
  i32 tier;
  u64 buffers, reserved, held, mapped, whole, refused, maps, unmaps;
};
[[nodiscard]] Counts counts(Class cls) noexcept;
// Tests: the tier asked again, every count zeroed (the registry must be
// empty).
void reset() noexcept;
}  // namespace detail

}  // namespace larp::gpu::sparse

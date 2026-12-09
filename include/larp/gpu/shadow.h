// Host copies of title buffer memory (port of larp-gpu shadow.rs, in parts).
//
// The title's buffers live in its own memory; the host reads copies of them
// (`Shadow`): a buffer's own copy, a window of title memory outside buffers,
// a copy in the card's memory. shadow.rs keeps the copies, refreshes them
// from title memory before a list reads them, and merges what the card wrote
// back into title memory.
//
// This header has, so far, the part with no host and no table of copies: the
// arithmetic the rest stands on.
//
// - the 64 KiB pieces a copy is compared and fetched in (`pieces_of`,
//   `piece_at`, `CardSpan`, `card_span_of`, `card_piece_of`);
// - ranges: `joined`, `outside`, the windows (`window_of`, `window_reach`,
//   `cover`, `windows_held`), the element grid below a fed heap's copy
//   (`grid_start`);
// - what the card changed: `first_difference`, `last_difference`,
//   `changed_runs` (AVX2 where the processor has it, the scalar otherwise;
//   both give the same runs), `merge_piece`;
// - the ranges shaders may be writing (`Pending`) and the submissions in the
//   air that declared them (`Flights`);
// - the pool of snapshot memory kept for reuse (`pooled`, `give_back`).
//
// The table of title buffers is in `gpu/shadow_table.h`, the wide workers,
// the snapshots and the search for shader writes in `gpu/shadow_back.h`. The
// copies themselves (`Shadow`, `find`, `found`, the windows, the copies in
// the card's memory, the owned uploads) wait for host.rs, watch.rs and
// staging.rs.
#pragma once

#include <array>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "larp/core/base.h"

namespace larp::gpu::shadow {

// Bytes of a fed heap's host heap below its copy's buffer: two 64 KiB lines,
// from which buffers start before the copy, for typed views in its first
// lines off the copy's element grid.
inline constexpr u64 kLead = u64{2} << 16;
// A copy is compared, fetched and snapshotted in pieces of this size, cut at
// multiples of it in title memory.
inline constexpr usize kPiece = usize{64} << 10;
// Windows of title memory outside buffers are cut on this grid.
inline constexpr u64 kWindow = u64{4} << 20;
// The most snapshot memory kept for reuse.
inline constexpr usize kSnapshotPoolKept = usize{64} << 20;

// A declared range of a copy in the card's memory, as the compare on the
// card takes it: its offsets in the copy, its first 64 KiB piece (piece 0
// holds offset 0), how many pieces hold it, and where the copy starts in
// piece 0.
struct CardSpan {
  u32 from = 0;
  u32 to = 0;
  u32 first = 0;
  u32 pieces = 0;
  u32 skew = 0;
  friend constexpr bool operator==(const CardSpan&, const CardSpan&) = default;
};

using Range = std::pair<usize, usize>;

// Ranges in order, those that overlap or touch as one.
[[nodiscard]] std::vector<Range> joined(std::vector<Range> ranges);
// [from, to) without the ranges of `skip`, in order.
[[nodiscard]] std::vector<Range> outside(usize from, usize to, std::vector<Range> skip);

namespace detail {

// For a view `offset` bytes into a copy placed `lead` bytes into its host
// heap, with elements of `element` bytes: the heap byte, on a 64 KiB line and
// not the copy's own first byte, from which a buffer has the view's first
// byte a whole number of elements in. Lines above the copy's start are tried
// before those below it, nearest first. None if no line up to the view's
// byte has it, or `element` is 0.
[[nodiscard]] std::optional<u64> grid_start(u64 offset, u64 element, u64 lead) noexcept;

// The 64 KiB pieces, [first, end), that hold offsets [from, to) of a copy of
// memory from `start` on (`from < to`); piece 0 holds offset 0.
[[nodiscard]] constexpr std::pair<usize, usize> pieces_of(usize start, usize from, usize to) noexcept {
  const usize first = start / kPiece;
  return {(start + from) / kPiece - first, (start + to - 1) / kPiece - first + 1};
}
// The offsets that piece `piece` holds of a copy of `len` bytes of memory
// from `start` on.
[[nodiscard]] constexpr Range piece_at(usize start, usize len, usize piece) noexcept {
  const usize first = start / kPiece;
  const usize top = (first + piece) * kPiece;
  const usize lo = top > start ? top - start : 0;
  const usize hi = (first + piece + 1) * kPiece - start;
  return {lo, hi < len ? hi : len};
}
// CardSpan for offsets [from, to) (`from < to`) of a copy of title memory
// from `start` on.
[[nodiscard]] constexpr CardSpan card_span_of(usize start, usize from, usize to) noexcept {
  const auto pieces = pieces_of(start, from, to);
  return CardSpan{static_cast<u32>(from), static_cast<u32>(to), static_cast<u32>(pieces.first),
                  static_cast<u32>(pieces.second - pieces.first), static_cast<u32>(start % kPiece)};
}
// The offsets of piece `i` of `span` that lie in the span, for a copy of
// `len` bytes of title memory from `start` on.
[[nodiscard]] constexpr Range card_piece_of(usize start, usize len, const CardSpan& span, u32 i) noexcept {
  const Range p = piece_at(start, len, usize{span.first} + i);
  return {p.first > span.from ? p.first : span.from, p.second < span.to ? p.second : span.to};
}

// The window (start, bytes) of title memory for an ask of [address, end) on
// a grid of `grid` bytes (a power of two).
[[nodiscard]] constexpr std::pair<u64, u64> window_of(u64 address, u64 end, u64 grid) noexcept {
  const u64 start = address & ~(grid - 1);
  return {start, (end + grid - 1) / grid * grid - start};
}
// The title memory an ask through a window reads, as (address, bytes): its
// own range [address, end), or, for an ask without a length (a root view,
// which reads on to its copy's end), from its address to the window's end.
[[nodiscard]] constexpr std::pair<u64, u64> window_reach(u64 address, u64 end, u64 window_end,
                                                         bool unsized_ask) noexcept {
  const u64 until = unsized_ask ? window_end : end;
  const u64 least = address == ~u64{0} ? address : address + 1;
  return {address, (until > least ? until : least) - address};
}
// The bytes `windows` (start, bytes; in order of start) lie over, each byte
// once.
[[nodiscard]] u64 cover(std::span<const std::pair<u64, u64>> windows) noexcept;
// Of windows outside buffers, each given as its copy, its bytes, the holders
// of the copy and the references on its host buffer, each copy once: how
// many there are and their bytes; those something holds beside their table
// and their bytes; those a view slot shows and their bytes.
struct WindowHeld {
  usize copy = 0;
  u64 bytes = 0;
  usize holders = 0;
  u32 references = 0;
};
[[nodiscard]] std::array<u64, 6> windows_held(std::span<const WindowHeld> windows);

// The first and the last offset at which `a` and `b` differ, over the
// shorter's length.
[[nodiscard]] std::optional<usize> first_difference(std::span<const u8> a, std::span<const u8> b) noexcept;
[[nodiscard]] std::optional<usize> last_difference(std::span<const u8> a, std::span<const u8> b) noexcept;

// The runs of bytes at which `now` differs from `was`, as (offset, bytes),
// over the shorter's length. changed_runs takes the AVX2 way for 32 bytes
// and more where the processor has it.
[[nodiscard]] std::vector<Range> changed_runs_scalar(std::span<const u8> now, std::span<const u8> was);
[[nodiscard]] std::vector<Range> changed_runs(std::span<const u8> now, std::span<const u8> was);

// The merge of what the card wrote in a stretch of a copy. `now` is what the
// card's memory holds there; `was` the copy's reference for the stretch;
// `title` title memory as just read. Every byte the card changed goes into
// `title`; every other byte of `title` keeps what was read. The runs of
// changed bytes that title memory did not already hold are added to `runs`,
// as (offset in the stretch plus `at`, bytes): those, and only those, are
// stored into title memory.
void merge_piece(std::span<const u8> now, std::span<const u8> was, std::span<u8> title, usize at,
                 std::vector<Range>& runs);

struct RangeHash {
  [[nodiscard]] usize operator()(const Range& r) const noexcept {
    u64 h = (u64{r.first} ^ (u64{r.second} << 32 | u64{r.second} >> 32)) * 0x9e3779b97f4a7c15ULL;
    return static_cast<usize>(h ^ (h >> 29));
  }
};

// A copy's ranges shaders may be writing, in the order declared, with a set
// of them. `closed` holds the ranges declared only as closed to refreshes,
// with no snapshot.
class Pending {
 public:
  [[nodiscard]] bool contains(const Range& range) const { return set_.contains(range); }
  void push(const Range& range) {
    if (set_.insert(range).second) list_.push_back(range);
  }
  // Keeps the ranges `keep` says, in order.
  template <typename Keep>
  void retain(Keep&& keep) {
    usize kept = 0;
    for (usize i = 0; i < list_.size(); ++i) {
      const Range r = list_[i];
      if (keep(r)) {
        list_[kept++] = r;
      } else {
        set_.erase(r);
        closed_.erase(r);
      }
    }
    list_.resize(kept);
  }
  // `range` is declared only as closed; whether it is.
  void close(const Range& range) { closed_.insert(range); }
  [[nodiscard]] bool closed(const Range& range) const { return !closed_.empty() && closed_.contains(range); }
  [[nodiscard]] const std::vector<Range>& list() const noexcept { return list_; }

 private:
  std::vector<Range> list_;
  std::unordered_set<Range, RangeHash> set_;
  std::unordered_set<Range, RangeHash> closed_;
};

// The submissions in the air that declared each range: how many, and the
// last one's number.
class Flights {
 public:
  // Submission `number` declares `range`: counted once for it, however often
  // it declares it.
  void declare(const Range& range, u64 number);
  // One submission that declared `ranges` (each once) is copied back: the
  // ranges no other submission still holds.
  [[nodiscard]] std::vector<Range> done(std::span<const Range> ranges);
  [[nodiscard]] usize size() const noexcept { return map_.size(); }

 private:
  std::unordered_map<Range, std::pair<u32, u64>, RangeHash> map_;
};

// Snapshot memory kept for reuse (already touched, so no page faults): an
// empty buffer with room for `n` bytes, the smallest kept one that has it
// and is not more than four times (and a mebibyte) too large, or a new one.
[[nodiscard]] std::vector<u8> pooled(usize n);
// Gives a buffer back to the pool: at most 8 are kept, the largest first,
// and kSnapshotPoolKept bytes of them together; one larger than that is let
// go.
void give_back(std::vector<u8> v);
// Tests: the capacities of the buffers kept; all of them let go.
[[nodiscard]] std::vector<usize> pool_capacities();
void pool_clear();

}  // namespace detail

}  // namespace larp::gpu::shadow

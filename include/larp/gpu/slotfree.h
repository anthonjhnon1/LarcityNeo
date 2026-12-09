// The title's view slots go back to its pool only when no list in flight can
// name them, and their host slots keep what they showed until then (port of
// larp-gpu slotfree.rs at 06c7b857).
//
// The title gives a view slot back with `desc_view_pool_free`, a lock-free
// push onto a list that is last in, first out, with no frame count and no
// fence: the slot freed last is the next one handed out. Two of its paths free
// a slot while frames in flight still pick it by the index in their data. On
// the console that shows nothing; here the slot's next view is of a host
// texture whose bytes are copied in at the next submission, and a list sent
// before reads the texture's piece of the heap as it was left.
//
// So the push waits: `defer` (from the detour of `desc_view_pool_free`, on the
// title's thread) queues the slot, and it is pushed (`send`, and at each later
// free) when kFrames frames have begun since (`frame::current`) and every
// submission started by then has finished. Until the push no view can be
// written in the slot: the pool does not have it. `defer` clears the record's
// first word, which the push overwrites with the list's link.
//
// Just before the push `send` ends the hold on the host slot
// (`texevents::slot_returning`) and makes the host slot from its record, null
// (`descriptor::view_slot_returning`): after the push the pool may give the
// slot to a view on any thread at once.
//
// More than kLimit slots waiting is taken as a fault of this module's: the
// oldest are pushed early, counted and said once.
//
// host.rs's submission numbers come through SlotfreeHooks until it is ported.
// The title hooks (`placed`, `defer`: apps/larp/layer.h) still reach the
// Rust's. Not ported: the diagnostics-only parts (`waits`, `nulled`,
// `frame_reset`'s line, `line`).
#pragma once

#include <array>
#include <deque>
#include <vector>

#include "larp/core/base.h"

namespace larp::gpu::slotfree {

// Frames the submit thread must have begun since a free before its stamp is
// taken.
inline constexpr u64 kFrames = 3;
// Slots waiting at most.
inline constexpr usize kLimit = 65'536;

// What slotfree takes from host.rs.
struct SlotfreeHooks {
  // host::started / host::finished: the submissions started and finished
  // (null: 0).
  u64 (*host_started)() = nullptr;
  u64 (*host_finished)() = nullptr;
};
void set_slotfree_hooks(const SlotfreeHooks& hooks) noexcept;

// The detour is placed: `push` is `desc_view_pool_free` as it was.
void placed(usize push) noexcept;
// The title freed the view slot at `slot` (its record's address), and the
// layer has been told: the record reads as no view from here on, and the slot
// goes back to the title's pool when no list in flight can name it. The slots
// that can go back now do.
void defer(u64 slot);
// Pushes the slots whose wait is over, each after the layer's hold on its host
// slot is ended; from `defer` and once a submission.
void send();

// Since the last call: slots held back, slots pushed, slots pushed early for
// the limit, the frames the pushed ones waited; then the most that waited at
// once since the start.
[[nodiscard]] std::array<u64, 5> counts() noexcept;

namespace detail {

struct Waiting {
  u64 slot = 0;
  // The frame of the free.
  u64 frame = 0;
  // The last submission started when kFrames frames had begun since the free;
  // 0 until then.
  u64 stamp = 0;
};

struct Ready {
  std::vector<u64> slots;
  u64 early = 0;
  u64 waited_frames = 0;
  friend bool operator==(const Ready&, const Ready&) = default;
};

// The slots waiting, oldest first, with the length of the stamped prefix.
class Queue {
 public:
  void push(u64 slot, u64 frame) { entries_.push_back(Waiting{slot, frame, 0}); }
  // Stamps the newly eligible entries and takes all whose wait is over (or
  // that exceed kLimit).
  [[nodiscard]] Ready take_ready(u64 frame, u64 started, u64 finished);
  [[nodiscard]] const std::deque<Waiting>& entries() const noexcept { return entries_; }
  [[nodiscard]] usize stamped() const noexcept { return stamped_; }

 private:
  std::deque<Waiting> entries_;
  // Every entry of `entries_[0..stamped_)` has a stamp, none after.
  usize stamped_ = 0;
};

// Tests: the queue, the counts, the push and the hooks gone.
void reset();

}  // namespace detail

}  // namespace larp::gpu::slotfree

#include "larp/gpu/slotfree.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#include "larp/core/log.h"
#include "larp/gpu/descriptor.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/texevents.h"

namespace larp::gpu::slotfree {

namespace detail {

Ready Queue::take_ready(u64 frame, u64 started, u64 finished) {
  Ready out;
  if (entries_.empty()) return out;
  // Oldest first, so the frames and the stamps rise along the queue.
  const u64 stamp_value = std::max<u64>(started, 1);
  while (stamped_ < entries_.size()) {
    Waiting& w = entries_[stamped_];
    const u64 due = w.frame > ~u64{0} - kFrames ? ~u64{0} : w.frame + kFrames;
    if (frame < due) break;
    w.stamp = stamp_value;
    ++stamped_;
  }
  while (!entries_.empty()) {
    const Waiting& w = entries_.front();
    const bool over = entries_.size() > kLimit;
    if (!over && (w.stamp == 0 || finished < w.stamp)) break;
    const bool was_stamped = w.stamp != 0;
    out.early += (over && (!was_stamped || finished < w.stamp)) ? 1 : 0;
    out.waited_frames += frame > w.frame ? frame - w.frame : 0;
    out.slots.push_back(w.slot);
    entries_.pop_front();
    if (was_stamped) --stamped_;
  }
  return out;
}

}  // namespace detail

namespace {

std::mutex g_hooks_mu;
SlotfreeHooks g_hooks;

SlotfreeHooks hooks() {
  const std::lock_guard lock(g_hooks_mu);
  return g_hooks;
}

std::mutex g_queue_mu;
detail::Queue g_queue;
// Lock-free mirror of a non-empty queue, so `send` skips the lock when idle.
std::atomic<bool> g_has_waiting{false};
// `desc_view_pool_free` as it was, as an address; 0 until the detour is placed.
std::atomic<usize> g_push{0};

constexpr usize kDeferred = 0;
constexpr usize kPushed = 1;
constexpr usize kEarly = 2;
constexpr usize kWaitedFrames = 3;
std::array<std::atomic<u64>, 4> g_frame{};
std::atomic<u64> g_most{0};
std::atomic<u64> g_early_said{0};

void fetch_max(std::atomic<u64>& a, u64 v) noexcept {
  u64 seen = a.load(std::memory_order_relaxed);
  while (seen < v && !a.compare_exchange_weak(seen, v, std::memory_order_relaxed)) {
  }
}

std::pair<u64, u64> submissions() {
  const SlotfreeHooks h = hooks();
  return {h.host_started ? h.host_started() : 0, h.host_finished ? h.host_finished() : 0};
}

void finish_send(usize push, detail::Ready ready) {
  if (ready.waited_frames > 0) g_frame[kWaitedFrames].fetch_add(ready.waited_frames, std::memory_order_relaxed);
  if (ready.early > 0) {
    g_frame[kEarly].fetch_add(ready.early, std::memory_order_relaxed);
    if (g_early_said.exchange(1, std::memory_order_relaxed) == 0) {
      const u64 limit = kLimit;
      LARP_LOG(Warn, "gpu",
               "freed view slots: more than the limit wait to go back to the title's pool; the oldest go back before "
               "their lists have finished (said once; counted in the periodic line)",
               LARP_KV(limit));
    }
  }
  if (ready.slots.empty()) return;
  g_frame[kPushed].fetch_add(ready.slots.size(), std::memory_order_relaxed);
  // `desc_view_pool_free(slot)` as it was, for a slot the title freed and
  // nothing has taken since; a compare-and-exchange loop on the pool's list,
  // on any thread.
  const auto fn = reinterpret_cast<u64 (*)(u64)>(push);
  for (const u64 slot : ready.slots) {
    // Before the push: once the pool has the slot, a view written there on
    // another thread is made at once and must find no hold.
    texevents::slot_returning(slot);
    descriptor::view_slot_returning(slot);
    (void)fn(slot);
  }
}

}  // namespace

void set_slotfree_hooks(const SlotfreeHooks& hooks_) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = hooks_;
}

void placed(usize push) noexcept { g_push.store(push, std::memory_order_relaxed); }

void defer(u64 slot) {
  // A write of the record, counted as the layer's writes are.
  {
    const descriptor::Writing writing(slot);
    // The slot's record, which the title gave up with this call and which no
    // thread writes until the pool hands the slot out again; the push writes
    // this word.
    const u32 zero = 0;
    std::memcpy(reinterpret_cast<void*>(static_cast<uptr>(slot)), &zero, sizeof zero);
  }
  g_frame[kDeferred].fetch_add(1, std::memory_order_relaxed);
  const usize push = g_push.load(std::memory_order_relaxed);
  detail::Ready ready;
  {
    const std::lock_guard lock(g_queue_mu);
    const u64 frame = frame::current();
    g_queue.push(slot, frame);
    fetch_max(g_most, g_queue.entries().size());
    if (push != 0) {
      const auto [started, finished] = submissions();
      ready = g_queue.take_ready(frame, started, finished);
    }
    g_has_waiting.store(!g_queue.entries().empty(), std::memory_order_release);
  }
  if (push != 0) finish_send(push, std::move(ready));
}

void send() {
  const usize push = g_push.load(std::memory_order_relaxed);
  if (push == 0 || !g_has_waiting.load(std::memory_order_acquire)) return;
  detail::Ready ready;
  {
    const std::lock_guard lock(g_queue_mu);
    if (g_queue.entries().empty()) {
      g_has_waiting.store(false, std::memory_order_release);
      return;
    }
    const u64 frame = frame::current();
    const auto [started, finished] = submissions();
    ready = g_queue.take_ready(frame, started, finished);
    if (g_queue.entries().empty()) g_has_waiting.store(false, std::memory_order_release);
  }
  finish_send(push, std::move(ready));
}

std::array<u64, 5> counts() noexcept {
  std::array<u64, 5> out{};
  for (usize i = 0; i < 4; ++i) out[i] = g_frame[i].exchange(0, std::memory_order_relaxed);
  out[4] = g_most.load(std::memory_order_relaxed);
  return out;
}

namespace detail {

void reset() {
  {
    const std::lock_guard lock(g_queue_mu);
    g_queue = Queue{};
  }
  g_has_waiting.store(false, std::memory_order_relaxed);
  g_push.store(0, std::memory_order_relaxed);
  for (auto& c : g_frame) c.store(0, std::memory_order_relaxed);
  g_most.store(0, std::memory_order_relaxed);
  g_early_said.store(0, std::memory_order_relaxed);
  set_slotfree_hooks(SlotfreeHooks{});
}

}  // namespace detail

}  // namespace larp::gpu::slotfree

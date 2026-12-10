// Second batch of the runtime: XAsync and task queues, QueryApiImpl, and the
// offline areas (user, package, game ui, networking, speech) through the
// method tables titles call.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "check.h"
#include "larp/hle/modules/speech.h"
#include "larp/hle/modules/xasync.h"
#include "larp/hle/modules/xgameruntime.h"
#include "larp/hle/modules/xgameui.h"
#include "larp/hle/modules/xnetworking.h"
#include "larp/hle/modules/xpackage.h"
#include "larp/hle/modules/xuser.h"
#include "larp/hle/registry.h"

namespace {

using namespace larp;
using namespace larp::hle;
using xasync::AsyncBlock;
using xasync::Queue;
using xgameruntime::Guid;
using xgameruntime::Hresult;
using xgameruntime::kOk;
using xgameruntime::Object;

// The method in `slot` of an object's table, as title code calls it.
template <class Fn>
Fn* method(const Object* object, usize slot) {
  return reinterpret_cast<Fn*>(const_cast<void*>(object->vtable[slot]));
}

const Object* query(const Guid& provider, const Guid& iid) {
  void* out = nullptr;
  if (xgameruntime::QueryApiImpl(&provider, &iid, &out) != kOk) return nullptr;
  return static_cast<const Object*>(out);
}

std::vector<int> g_events;

void on_complete(AsyncBlock*) { g_events.push_back(2); }
Hresult do_work(AsyncBlock*) {
  g_events.push_back(1);
  return kOk;
}
void on_monitor(void*, Queue*, u32 port) { g_events.push_back(10 + static_cast<int>(port)); }
Hresult recording_provider(u32 op, const xasync::ProviderData*) {
  g_events.push_back(100 + static_cast<int>(op));
  return kOk;
}
void on_task(void* context, bool canceled) { *static_cast<int*>(context) = canceled ? 2 : 1; }
void on_terminated(void* context) { *static_cast<bool*>(context) = true; }

char g_identity = 0;
char g_other_identity = 0;

}  // namespace

TEST(xasync_run_completes_in_order) {
  g_events.clear();
  Queue* queue = nullptr;
  REQUIRE(xasync::XTaskQueueCreate(0, 0, &queue) == kOk);  // manual, manual
  REQUIRE(queue != nullptr);
  u64 token = 0;
  CHECK(xasync::XTaskQueueRegisterMonitor(queue, nullptr, &on_monitor, &token) == kOk);
  CHECK(token != 0);

  AsyncBlock block{};
  block.queue = queue;
  block.callback = &on_complete;
  CHECK(xasync::XAsyncRun(&block, nullptr) == xasync::kInvalidArg);
  CHECK(xasync::XAsyncRun(&block, &do_work) == kOk);
  CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kPending);
  // A block in flight cannot begin a second call.
  CHECK(xasync::XAsyncRun(&block, &do_work) == xasync::kInvalidArg);
  // Queued on the work port: the monitor heard of it, nothing ran.
  CHECK(g_events == std::vector<int>({10}));

  CHECK(!xasync::XTaskQueueDispatch(queue, 1, 0));  // nothing on the completion port yet
  CHECK(xasync::XTaskQueueDispatch(queue, 0, 0));
  // The work ran, the call is over, and the completion routine is queued.
  CHECK(g_events == std::vector<int>({10, 1, 11}));
  CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);
  CHECK(!xasync::XTaskQueueDispatch(queue, 0, 0));

  CHECK(xasync::XTaskQueueDispatch(queue, 1, 0));
  CHECK(g_events == std::vector<int>({10, 1, 11, 2}));
  CHECK(!xasync::XTaskQueueDispatch(queue, 1, 0));

  usize size = 99;
  CHECK(xasync::XAsyncGetResultSize(&block, &size) == kOk);
  CHECK(size == 0);

  xasync::XTaskQueueUnregisterMonitor(queue, token);
  xasync::XTaskQueueCloseHandle(queue);
}

TEST(xasync_cancel) {
  g_events.clear();
  Queue* queue = nullptr;
  REQUIRE(xasync::XTaskQueueCreate(3, 3, &queue) == kOk);  // immediate, immediate

  AsyncBlock block{};
  block.queue = queue;
  block.callback = &on_complete;
  CHECK(xasync::XAsyncBegin(&block, nullptr, &g_identity, nullptr, nullptr) == xasync::kInvalidArg);
  CHECK(xasync::XAsyncBegin(nullptr, nullptr, &g_identity, nullptr, &recording_provider) == xasync::kInvalidArg);
  CHECK(xasync::XAsyncBegin(&block, nullptr, &g_identity, nullptr, &recording_provider) == kOk);
  CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kPending);
  CHECK(g_events == std::vector<int>({100}));

  xasync::XAsyncCancel(&block);
  // Cancel, then cleanup, then the completion routine (an immediate port).
  CHECK(g_events == std::vector<int>({100, 103, 104, 2}));
  CHECK(xasync::XAsyncGetStatus(&block, true) == xasync::kAbort);
  usize size = 99;
  CHECK(xasync::XAsyncGetResultSize(&block, &size) == xasync::kAbort);
  CHECK(size == 99);
  CHECK(xasync::XAsyncGetResult(&block, &g_identity, 0, nullptr, nullptr) == xasync::kAbort);

  // The call is gone: a second cancel and a late completion change nothing.
  xasync::XAsyncCancel(&block);
  xasync::XAsyncComplete(&block, kOk, 0);
  CHECK(g_events.size() == 4);
  CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kAbort);

  xasync::XTaskQueueCloseHandle(queue);
}

TEST(xasync_result_size_and_result) {
  AsyncBlock block{};
  const u32 value = 0xDEADBEEFu;
  CHECK(xasync::finished_with(&block, &g_identity, xasync::bytes(value)) == kOk);
  CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);
  usize size = 0;
  CHECK(xasync::XAsyncGetResultSize(&block, &size) == kOk);
  CHECK(size == sizeof(u32));
  CHECK(xasync::XAsyncGetResultSize(&block, nullptr) == xasync::kInvalidArg);
  CHECK(xasync::XAsyncGetResultSize(nullptr, &size) == xasync::kInvalidArg);

  u32 out = 0;
  usize used = 0;
  CHECK(xasync::XAsyncGetResult(&block, &g_other_identity, sizeof out, &out, &used) == xasync::kInvalidArg);
  CHECK(xasync::XAsyncGetResult(&block, &g_identity, 2, &out, &used) == xasync::kNotSufficientBuffer);
  CHECK(xasync::XAsyncGetResult(&block, &g_identity, sizeof out, nullptr, &used) == xasync::kNotSufficientBuffer);
  CHECK(xasync::XAsyncGetResult(&block, &g_identity, sizeof out, &out, &used) == kOk);
  CHECK(out == value);
  CHECK(used == sizeof(u32));
  // The call ended with its result; the block still tells status and size.
  CHECK(xasync::XAsyncGetResult(&block, &g_identity, sizeof out, &out, &used) == xasync::kIllegalMethodCall);
  CHECK(xasync::XAsyncGetStatus(&block, false) == kOk);

  // An error has no data; a success without data reports none used.
  AsyncBlock failed{};
  CHECK(xasync::finished(&failed, &g_identity, xasync::kAbort) == kOk);
  CHECK(xasync::XAsyncGetStatus(&failed, false) == xasync::kAbort);
  AsyncBlock empty{};
  CHECK(xasync::finished(&empty, &g_identity, kOk) == kOk);
  used = 7;
  CHECK(xasync::XAsyncGetResult(&empty, &g_identity, 0, nullptr, &used) == kOk);
  CHECK(used == 0);
}

TEST(xtaskqueue_terminate_and_handles) {
  Queue* queue = nullptr;
  CHECK(xasync::XTaskQueueCreate(4, 0, &queue) == xasync::kInvalidArg);
  CHECK(xasync::XTaskQueueCreate(0, 0, nullptr) == xasync::kInvalidArg);
  REQUIRE(xasync::XTaskQueueCreate(0, 3, &queue) == kOk);  // manual work, immediate completion

  Queue* twin = nullptr;
  CHECK(xasync::XTaskQueueDuplicateHandle(queue, &twin) == kOk);
  CHECK(twin == queue);
  xasync::XTaskQueueCloseHandle(twin);

  void* port = nullptr;
  CHECK(xasync::XTaskQueueGetPort(queue, 2, &port) == xasync::kInvalidArg);
  CHECK(xasync::XTaskQueueGetPort(queue, 0, &port) == kOk);
  CHECK(port != nullptr);

  int immediate = 0;
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(queue, 1, 0, &immediate, &on_task) == kOk);
  CHECK(immediate == 1);
  CHECK(!xasync::XTaskQueueDispatch(queue, 1, 0));  // not a manual port
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(queue, 2, 0, &immediate, &on_task) == xasync::kInvalidArg);
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(queue, 0, 0, &immediate, nullptr) == xasync::kInvalidArg);

  int queued = 0;
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(queue, 0, 0, &queued, &on_task) == kOk);
  CHECK(queued == 0);
  bool terminated = false;
  // Waiting: what was queued is cancelled and the callback has run on return.
  CHECK(xasync::XTaskQueueTerminate(queue, true, &terminated, &on_terminated) == kOk);
  CHECK(queued == 2);  // cancelled
  CHECK(terminated);
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(queue, 0, 0, &queued, &on_task) == xasync::kAbort);
  CHECK(!xasync::XTaskQueueDispatch(queue, 0, 0xFFFF'FFFFu));  // ends at once: nothing can come
  xasync::XTaskQueueCloseHandle(queue);
}

// --- XTaskQueue termination and XAsync races, as the release's tests (xasync.rs at 06c7b857) ---

namespace {

// A flag threads wait on.
struct Gate {
  std::mutex lock;
  std::condition_variable cv;
  bool open = false;

  void set() {
    {
      const std::lock_guard guard(lock);
      open = true;
    }
    cv.notify_all();
  }
  // True when set within `ms`.
  bool wait(int ms = 2000) {
    std::unique_lock guard(lock);
    return cv.wait_for(guard, std::chrono::milliseconds(ms), [&] { return open; });
  }
};

// Events of callbacks, in order.
struct Events {
  std::mutex lock;
  std::vector<std::string> list;

  void push(std::string_view e) {
    const std::lock_guard guard(lock);
    list.emplace_back(e);
  }
  std::vector<std::string> get() {
    const std::lock_guard guard(lock);
    return list;
  }
};

using Strings = std::vector<std::string>;

Queue* manual_queue() {
  Queue* queue = nullptr;
  CHECK(xasync::XTaskQueueCreate(0, 0, &queue) == kOk);
  return queue;
}

void store_canceled(void* context, bool canceled) {
  static_cast<std::atomic<int>*>(context)->store(canceled ? 2 : 1, std::memory_order_release);
}

struct OrderCtx {
  Events events;
};
void order_delayed(void* context, bool canceled) {
  static_cast<OrderCtx*>(context)->events.push(canceled ? "delayed_canceled" : "delayed_ran");
}
void open_gate(void* context) { static_cast<Gate*>(context)->set(); }
void order_terminated(void* context) { static_cast<OrderCtx*>(context)->events.push("terminated"); }

struct InFlightCtx {
  Gate entered;
  Gate release;
  Events events;
  std::atomic<bool> first{true};
};
// The first call blocks until released; later ones record whether cancelled.
void in_flight_cb(void* context, bool canceled) {
  InFlightCtx* ctx = static_cast<InFlightCtx*>(context);
  if (ctx->first.exchange(false)) {
    CHECK(!canceled);
    ctx->entered.set();
    ctx->release.wait(10000);
    ctx->events.push("in_flight_done");
  } else {
    ctx->events.push(canceled ? "queued_canceled" : "queued_ran");
  }
}
void in_flight_terminated(void* context) { static_cast<InFlightCtx*>(context)->events.push("terminated"); }

struct AsyncOnlyCtx {
  Gate allow;
  Gate done;
  std::thread::id ran_on;
};
void async_only_terminated(void* context) {
  AsyncOnlyCtx* ctx = static_cast<AsyncOnlyCtx*>(context);
  ctx->allow.wait(10000);
  ctx->ran_on = std::this_thread::get_id();
  ctx->done.set();
}

struct DeferredCtx {
  Gate entered;
  Gate release;
  Gate terminated;
  Events events;
};
void deferred_work(void* context, bool canceled) {
  DeferredCtx* ctx = static_cast<DeferredCtx*>(context);
  CHECK(!canceled);
  ctx->entered.set();
  ctx->release.wait(10000);
  ctx->events.push("in_flight_done");
}
void deferred_terminated(void* context) {
  DeferredCtx* ctx = static_cast<DeferredCtx*>(context);
  ctx->events.push("terminated");
  ctx->terminated.set();
}

void base_cb(void* context, bool canceled) {
  static_cast<Events*>(context)->push(canceled ? "base canceled" : "base ran");
}
void comp_cb(void* context, bool canceled) {
  static_cast<Events*>(context)->push(canceled ? "comp canceled" : "comp ran");
}

struct SerCtx {
  Gate entered;
  Gate release;
  Gate done;
  Events events;
};
void ser_blocker(void* context, bool canceled) {
  SerCtx* ctx = static_cast<SerCtx*>(context);
  ctx->entered.set();
  ctx->release.wait(10000);
  ctx->events.push(canceled ? "base_first canceled" : "base_first ran");
}
void ser_comp(void* context, bool canceled) {
  static_cast<SerCtx*>(context)->events.push(canceled ? "comp_queued canceled" : "comp_queued ran");
}
void ser_base_second(void* context, bool canceled) {
  SerCtx* ctx = static_cast<SerCtx*>(context);
  ctx->events.push(canceled ? "base_second canceled" : "base_second ran");
  ctx->done.set();
}

struct CleanupGate {
  Gate in_cleanup;
  Gate release;
  std::atomic<Hresult> saw_status{0};
};
Hresult gated_provider(u32 op, const xasync::ProviderData* data) {
  if (op == xasync::kOpCleanup) {
    CleanupGate* gate = static_cast<CleanupGate*>(data->context);
    // Asking for the status and completing again inside cleanup neither
    // deadlocks nor sees the final status early.
    gate->saw_status.store(xasync::XAsyncGetStatus(data->block, false), std::memory_order_release);
    xasync::XAsyncComplete(data->block, xasync::kInvalidArg, 0);
    gate->in_cleanup.set();
    gate->release.wait(10000);
  }
  return kOk;
}
Hresult noop_provider(u32, const xasync::ProviderData*) { return kOk; }

}  // namespace

TEST(xasync_pending_cancel_then_reuse_of_the_block) {
  Queue* q = manual_queue();
  AsyncBlock block{};
  block.queue = q;
  Gate go1, done1, go2;
  CHECK(xasync::pending_with(&block, &g_identity, [&]() -> xasync::AsyncData {
          go1.wait(10000);
          done1.set();
          return std::vector<u8>{1, 2, 3, 4};
        }) == kOk);
  CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kPending);

  // Cancelled while the worker is still blocked: cleanup runs at once.
  xasync::XAsyncCancel(&block);
  CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kAbort);

  // The same block at once for a new call.
  CHECK(xasync::pending_with(&block, &g_other_identity, [&]() -> xasync::AsyncData {
          go2.wait(10000);
          return std::vector<u8>{9, 8};
        }) == kOk);

  // The first (cancelled) worker ends: it must not complete the second call.
  go1.set();
  CHECK(done1.wait());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kPending);

  go2.set();
  CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);
  u8 out[2] = {};
  usize used = 0;
  CHECK(xasync::XAsyncGetResult(&block, &g_other_identity, sizeof out, out, &used) == kOk);
  CHECK(used == 2);
  CHECK(out[0] == 9 && out[1] == 8);
  xasync::XTaskQueueCloseHandle(q);
}

TEST(xasync_get_result_is_claimed_by_one_of_two_callers) {
  Queue* q = manual_queue();
  for (int round = 0; round < 32; ++round) {
    AsyncBlock block{};
    block.queue = q;
    CHECK(xasync::finished_with(&block, &g_identity, std::vector<u8>{0xDE, 0xAD, 0xBE, 0xEF}) == kOk);
    CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);

    // A buffer too small fails without using the call up.
    u8 tiny[2] = {};
    CHECK(xasync::XAsyncGetResult(&block, &g_identity, sizeof tiny, tiny, nullptr) == xasync::kNotSufficientBuffer);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    u8 buf1[4] = {};
    Hresult hr1 = 0;
    std::thread other([&] {
      ready.fetch_add(1);
      while (!go.load()) std::this_thread::yield();
      hr1 = xasync::XAsyncGetResult(&block, &g_identity, sizeof buf1, buf1, nullptr);
    });
    while (ready.load() == 0) std::this_thread::yield();
    u8 buf2[4] = {};
    go.store(true);
    const Hresult hr2 = xasync::XAsyncGetResult(&block, &g_identity, sizeof buf2, buf2, nullptr);
    other.join();
    const u8 want[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    const bool first = hr1 == kOk && std::memcmp(buf1, want, 4) == 0 && hr2 == xasync::kIllegalMethodCall;
    const bool second = hr2 == kOk && std::memcmp(buf2, want, 4) == 0 && hr1 == xasync::kIllegalMethodCall;
    CHECK(first || second);
  }
  xasync::XTaskQueueCloseHandle(q);
}

TEST(xtaskqueue_delayed_callback_on_terminated_queue_runs_canceled) {
  Queue* q = manual_queue();
  std::atomic<int> state{0};
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 25, &state, &store_canceled) == kOk);
  CHECK(xasync::XTaskQueueTerminate(q, true, nullptr, nullptr) == kOk);
  // Waiting: the delayed callback has already run, cancelled, on return.
  CHECK(state.load(std::memory_order_acquire) == 2);
  CHECK(!xasync::XTaskQueueDispatch(q, 0, 0));
  xasync::XTaskQueueCloseHandle(q);
}

TEST(xtaskqueue_terminate_wakes_a_long_delay_before_its_callback) {
  Queue* q = manual_queue();
  OrderCtx ctx;
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 5000, &ctx, &order_delayed) == kOk);
  const auto started = std::chrono::steady_clock::now();
  CHECK(xasync::XTaskQueueTerminate(q, true, &ctx, &order_terminated) == kOk);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
  CHECK(ctx.events.get() == (Strings{"delayed_canceled", "terminated"}));
  CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 0, &ctx, &order_delayed) == xasync::kAbort);
  xasync::XTaskQueueCloseHandle(q);
}

TEST(xtaskqueue_terminate_waits_for_callbacks_in_flight) {
  // Manual (0), thread pool (1), serialized (2) and immediate (3) work ports.
  for (const u32 mode : {0u, 1u, 2u, 3u}) {
    Queue* q = nullptr;
    REQUIRE(xasync::XTaskQueueCreate(mode, 0, &q) == kOk);
    InFlightCtx ctx;
    std::thread runner;
    if (mode == 0) {
      CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 0, &ctx, &in_flight_cb) == kOk);
      runner = std::thread([&] { CHECK(xasync::XTaskQueueDispatch(q, 0, 0xFFFF'FFFFu)); });
    } else {
      // (An immediate port runs the callback inside the submit.)
      runner = std::thread([&] { CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 0, &ctx, &in_flight_cb) == kOk); });
    }
    REQUIRE(ctx.entered.wait());
    // One more behind it, where the port queues: cancelled by the terminate.
    // (Not on the thread pool, where another worker would take it at once.)
    const bool queues = mode == 0 || mode == 2;
    if (queues) CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 0, &ctx, &in_flight_cb) == kOk);

    Gate term_done;
    Hresult term_hr = -1;
    std::thread terminator([&] {
      term_hr = xasync::XTaskQueueTerminate(q, true, &ctx, &in_flight_terminated);
      term_done.set();
    });
    CHECK(!term_done.wait(50));  // waits for the callback in flight
    ctx.release.set();
    CHECK(term_done.wait());
    terminator.join();
    runner.join();
    CHECK(term_hr == kOk);

    const Strings events = ctx.events.get();
    CHECK(events.size() == (queues ? 3u : 2u));
    if (queues) CHECK(std::find(events.begin(), events.end(), "queued_canceled") != events.end());
    CHECK(std::find(events.begin(), events.end(), "in_flight_done") != events.end());
    CHECK(!events.empty() && events.back() == "terminated");
    xasync::XTaskQueueCloseHandle(q);
  }
}

TEST(xtaskqueue_terminate_without_waiting_runs_its_callback_on_another_thread) {
  // An empty queue: the callback is not run inside the call.
  {
    Queue* q = manual_queue();
    AsyncOnlyCtx ctx;
    CHECK(xasync::XTaskQueueTerminate(q, false, &ctx, &async_only_terminated) == kOk);
    ctx.allow.set();  // (never reached, were the callback run inside the call)
    CHECK(ctx.done.wait());
    CHECK(ctx.ran_on != std::this_thread::get_id());
    xasync::XTaskQueueCloseHandle(q);
  }
  // With a callback in flight: returns at once, and the termination callback
  // comes after the callback in flight has ended.
  {
    Queue* q = manual_queue();
    DeferredCtx ctx;
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 0, &ctx, &deferred_work) == kOk);
    std::thread runner([&] { CHECK(xasync::XTaskQueueDispatch(q, 0, 0xFFFF'FFFFu)); });
    REQUIRE(ctx.entered.wait());
    CHECK(xasync::XTaskQueueTerminate(q, false, &ctx, &deferred_terminated) == kOk);
    CHECK(!ctx.terminated.wait(50));
    ctx.release.set();
    CHECK(ctx.terminated.wait());
    runner.join();
    CHECK(ctx.events.get() == (Strings{"in_flight_done", "terminated"}));
    // Closed after terminating without waiting: nothing is left behind.
    xasync::XTaskQueueCloseHandle(q);
  }
  // Queued work is cancelled on another thread.
  {
    Queue* q = manual_queue();
    std::atomic<int> state{0};
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(q, 0, 0, &state, &store_canceled) == kOk);
    Gate terminated;
    CHECK(xasync::XTaskQueueTerminate(q, false, &terminated, &open_gate) == kOk);
    xasync::XTaskQueueCloseHandle(q);
    // The termination callback follows the cancelled task.
    CHECK(terminated.wait());
    CHECK(state.load() == 2);
  }
}

TEST(xtaskqueue_terminate_of_a_composite_cancels_only_its_own_tasks) {
  // Manual ports shared with the base queue.
  {
    Queue* base = manual_queue();
    void* work_port = nullptr;
    void* comp_port = nullptr;
    CHECK(xasync::XTaskQueueGetPort(base, 0, &work_port) == kOk);
    CHECK(xasync::XTaskQueueGetPort(base, 1, &comp_port) == kOk);
    Queue* composite = nullptr;
    REQUIRE(xasync::XTaskQueueCreateComposite(work_port, comp_port, &composite) == kOk);

    Events rec;
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(base, 0, 0, &rec, &base_cb) == kOk);
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(composite, 0, 0, &rec, &comp_cb) == kOk);
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(base, 0, 0, &rec, &base_cb) == kOk);
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(composite, 1, 0, &rec, &comp_cb) == kOk);

    CHECK(xasync::XTaskQueueTerminate(composite, true, nullptr, nullptr) == kOk);
    CHECK(rec.get() == (Strings{"comp canceled", "comp canceled"}));
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(composite, 0, 0, &rec, &comp_cb) == xasync::kAbort);
    CHECK(!xasync::XTaskQueueDispatch(composite, 0, 0));

    // The base queue's two tasks are still there and run.
    CHECK(xasync::XTaskQueueDispatch(base, 0, 0));
    CHECK(xasync::XTaskQueueDispatch(base, 0, 0));
    CHECK(!xasync::XTaskQueueDispatch(base, 0, 0));
    CHECK(rec.get() == (Strings{"comp canceled", "comp canceled", "base ran", "base ran"}));
    xasync::XTaskQueueCloseHandle(composite);
    xasync::XTaskQueueCloseHandle(base);
  }
  // A serialized port shared with the base queue, a base task running.
  {
    Queue* base = nullptr;
    REQUIRE(xasync::XTaskQueueCreate(2, 2, &base) == kOk);
    void* work_port = nullptr;
    void* comp_port = nullptr;
    CHECK(xasync::XTaskQueueGetPort(base, 0, &work_port) == kOk);
    CHECK(xasync::XTaskQueueGetPort(base, 1, &comp_port) == kOk);
    Queue* composite = nullptr;
    REQUIRE(xasync::XTaskQueueCreateComposite(work_port, comp_port, &composite) == kOk);

    SerCtx ctx;
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(base, 0, 0, &ctx, &ser_blocker) == kOk);
    REQUIRE(ctx.entered.wait());
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(composite, 0, 0, &ctx, &ser_comp) == kOk);
    CHECK(xasync::XTaskQueueSubmitDelayedCallback(base, 0, 0, &ctx, &ser_base_second) == kOk);

    // Does not wait for the base queue's running task; cancels only its own.
    CHECK(xasync::XTaskQueueTerminate(composite, true, nullptr, nullptr) == kOk);
    CHECK(ctx.events.get() == (Strings{"comp_queued canceled"}));

    ctx.release.set();
    CHECK(ctx.done.wait());
    CHECK(ctx.events.get() == (Strings{"comp_queued canceled", "base_first ran", "base_second ran"}));
    xasync::XTaskQueueCloseHandle(composite);
    xasync::XTaskQueueCloseHandle(base);
  }
}

TEST(xasync_get_status_waits_through_cleanup_and_the_block_can_be_reused) {
  Queue* q = manual_queue();
  // A success without a result, and a failure.
  for (const Hresult terminal : {kOk, xasync::kAbort}) {
    AsyncBlock block{};
    block.queue = q;
    CleanupGate gate;
    CHECK(xasync::XAsyncBegin(&block, &gate, nullptr, nullptr, &gated_provider) == kOk);

    std::thread completer([&] { xasync::XAsyncComplete(&block, terminal, 0); });
    REQUIRE(gate.in_cleanup.wait());
    CHECK(gate.saw_status.load(std::memory_order_acquire) == xasync::kPending);
    CHECK(xasync::XAsyncGetStatus(&block, false) == xasync::kPending);

    Gate waited;
    Hresult got = 0;
    std::thread waiter([&] {
      got = xasync::XAsyncGetStatus(&block, true);
      waited.set();
    });
    CHECK(!waited.wait(50));  // blocked while cleanup runs
    gate.release.set();
    CHECK(waited.wait());
    waiter.join();
    completer.join();
    CHECK(got == terminal);

    // The same block again at once.
    CHECK(xasync::XAsyncBegin(&block, nullptr, nullptr, nullptr, &noop_provider) == kOk);
    xasync::XAsyncComplete(&block, kOk, 0);
    CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);
  }
  xasync::XTaskQueueCloseHandle(q);
}

TEST(xasync_get_status_waiting_never_answers_pending) {
  Queue* q = manual_queue();
  for (int round = 0; round < 128; ++round) {
    const Hresult terminal = round % 2 == 0 ? kOk : xasync::kAbort;
    AsyncBlock block{};
    block.queue = q;
    CHECK(xasync::XAsyncBegin(&block, nullptr, nullptr, nullptr, &noop_provider) == kOk);
    std::atomic<bool> go{false};
    std::thread completer([&] {
      while (!go.load()) std::this_thread::yield();
      xasync::XAsyncComplete(&block, terminal, 0);
    });
    go.store(true);
    const Hresult hr = xasync::XAsyncGetStatus(&block, true);
    completer.join();
    CHECK(hr == terminal);
  }
  xasync::XTaskQueueCloseHandle(q);
}

TEST(query_api_impl_finds_objects) {
  CHECK(query(xasync::kProvider, xasync::kProvider) == &xasync::object);
  CHECK(query(xuser::kProvider, xuser::kIid) == &xuser::object);
  CHECK(query(xuser::kProvider, xuser::kProvider) == &xuser::object);
  CHECK(query(xuser::kProvider, xuser::kGamertagIid) == &xuser::gamertag_object);
  CHECK(query(xuser::kDeviceProvider, xuser::kDeviceIid) == &xuser::device_object);
  CHECK(query(xnetworking::kProvider, xnetworking::kProvider) == &xnetworking::object);
  CHECK(query(xnetworking::kProvider, xnetworking::kIid2026) == &xnetworking::object);
  CHECK(query(xpackage::kProvider, xpackage::kIid2026) == &xpackage::object);
  CHECK(query(xgameui::kProvider, xgameui::kIid2026) == &xgameui::object);
  CHECK(query(speech::kProvider, speech::kIid) == &speech::object);

  // A known provider with an interface id we do not know, an unknown pair,
  // null arguments: not supported, and the out pointer is left alone.
  int marker = 0;
  void* out = &marker;
  CHECK(xgameruntime::QueryApiImpl(&xpackage::kProvider, &xpackage::kProvider, &out) == xgameruntime::kNotSupported);
  CHECK(out == &marker);
  const Guid unknown{0x12345678, 0x1234, 0x5678, {1, 2, 3, 4, 5, 6, 7, 8}};
  CHECK(xgameruntime::QueryApiImpl(&unknown, &unknown, &out) == xgameruntime::kNotSupported);
  CHECK(xgameruntime::QueryApiImpl(nullptr, &unknown, &out) == xgameruntime::kNotSupported);
  CHECK(xgameruntime::QueryApiImpl(&unknown, nullptr, &out) == xgameruntime::kNotSupported);
  CHECK(xgameruntime::QueryApiImpl(&xasync::kProvider, &xasync::kProvider, nullptr) == xgameruntime::kNotSupported);
  static_assert(xgameruntime::kNotSupported == static_cast<Hresult>(0x80070032u));

  CHECK(xgameruntime::to_string(xasync::kProvider) == "073b7dcb-1fcf-4030-94be-e3c9eb623428");

  // Objects are static: AddRef and Release answer 1; an unset slot E_NOTIMPL.
  const Object* object = &speech::object;
  CHECK(method<u32(const Object*)>(object, 1)(object) == 1);
  CHECK(method<u32(const Object*)>(object, 2)(object) == 1);
  CHECK(method<Hresult(const Object*)>(object, 0)(object) == xasync::kNotImpl);
  CHECK(object->area == "accessibility");
}

TEST(xgameruntime_module_and_helpers) {
  const HleModule module = xgameruntime::module();
  CHECK(module.name == "xgameruntime");
  CHECK(module.serves("xgameruntime.dll"));
  CHECK(module.exports.size() == 8);
  bool has_query = false;
  for (const HleExport& e : module.exports) {
    if (e.name == "QueryApiImpl") has_query = e.address == reinterpret_cast<uptr>(&xgameruntime::QueryApiImpl);
  }
  CHECK(has_query);
  CHECK(xgameruntime::XGameRuntimeInitialize() == kOk);
  CHECK(xgameruntime::InitializeApiImplEx2(1, 2, 3, nullptr) == kOk);

  u8 buffer[8] = {};
  usize used = 0;
  CHECK(xgameruntime::put_string("abc", 3, buffer, &used) == xasync::kNotSufficientBuffer);
  CHECK(xgameruntime::put_string("abc", 4, buffer, &used) == kOk);
  CHECK(used == 4);
  CHECK(std::memcmp(buffer, "abc", 4) == 0);
  CHECK(xgameruntime::put<u32>(nullptr, 1) == xasync::kInvalidArg);
  CHECK(!xgameruntime::text(nullptr).has_value());
  CHECK(xgameruntime::text("x") == std::string("x"));
  const u64 first = xgameruntime::token();
  CHECK(xgameruntime::token() == first + 1);
}

TEST(xuser_offline_user) {
  const Object* o = query(xuser::kProvider, xuser::kIid);
  REQUIRE(o != nullptr);
  using Handle = const xuser::User*;

  // Adding a user completes at once with the one handle.
  AsyncBlock block{};
  CHECK(method<Hresult(const Object*, u32, AsyncBlock*)>(o, 7)(o, 0, &block) == kOk);
  CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);
  Handle user = nullptr;
  CHECK(method<Hresult(const Object*, AsyncBlock*, Handle*)>(o, 8)(o, &block, &user) == kOk);
  REQUIRE(user != nullptr);

  u64 id = 0;
  CHECK(method<Hresult(const Object*, Handle, u64*)>(o, 11)(o, user, &id) == kOk);
  CHECK(id == xuser::kXuid);
  CHECK(method<Hresult(const Object*, Handle, u64*)>(o, 9)(o, user, &id) == kOk);
  CHECK(id == xuser::kLocalId);

  Handle found = nullptr;
  CHECK(method<Hresult(const Object*, u64, Handle*)>(o, 12)(o, xuser::kXuid, &found) == kOk);
  CHECK(found == user);
  CHECK(method<Hresult(const Object*, u64, Handle*)>(o, 12)(o, 5, &found) == xuser::kUserNotFound);
  CHECK(method<i32(const Object*, Handle, Handle)>(o, 5)(o, user, found) == 0);
  CHECK(method<i32(const Object*, Handle, Handle)>(o, 5)(o, user, nullptr) == 1);

  bool guest = true;
  CHECK(method<Hresult(const Object*, Handle, bool*)>(o, 13)(o, user, &guest) == kOk);
  CHECK(!guest);
  u32 state = 9;
  CHECK(method<Hresult(const Object*, Handle, u32*)>(o, 14)(o, user, &state) == kOk);
  CHECK(state == 0);
  u32 age = 0;
  CHECK(method<Hresult(const Object*, Handle, u32*)>(o, 19)(o, user, &age) == kOk);
  CHECK(age == 3);

  bool has = false;
  u32 reason = 9;
  CHECK(method<Hresult(const Object*, Handle, u32, u32, bool*, u32*)>(o, 20)(o, user, 0, 254, &has, &reason) == kOk);
  CHECK(has);
  CHECK(reason == 0);

  // The gamertag, through the main object and the gamertag interface.
  using Gamertag = Hresult(const Object*, Handle, u32, usize, u8*, usize*);
  u8 name[16] = {};
  usize used = 0;
  CHECK(method<Gamertag>(o, 15)(o, user, 0, sizeof name, name, &used) == kOk);
  CHECK(used == 7);
  CHECK(std::memcmp(name, "Player", 7) == 0);
  const Object* g = query(xuser::kProvider, xuser::kGamertagIid);
  REQUIRE(g != nullptr);
  CHECK(method<Gamertag>(g, 3)(g, user, 2, sizeof name, name, &used) == kOk);  // modern suffix: none
  CHECK(used == 1);
  CHECK(name[0] == 0);
  CHECK(method<Gamertag>(g, 3)(g, user, 1, 6, name, &used) == xasync::kNotSufficientBuffer);

  // Tokens come from the service.
  AsyncBlock token{};
  using TokenAsync = Hresult(const Object*, Handle, u32, const char*, const char*, usize, const void*, usize,
                             const void*, AsyncBlock*);
  CHECK(method<TokenAsync>(o, 23)(o, user, 0, "GET", "https://example.invalid/", 0, nullptr, 0, nullptr, &token) ==
        kOk);
  CHECK(xasync::XAsyncGetStatus(&token, true) == xuser::kFailedToGetToken);
  usize size = 0;
  CHECK(method<Hresult(const Object*, AsyncBlock*, usize*)>(o, 24)(o, &token, &size) == xuser::kFailedToGetToken);

  // No device belongs to the user; change events register and never fire.
  const Object* d = query(xuser::kDeviceProvider, xuser::kDeviceIid);
  REQUIRE(d != nullptr);
  CHECK(method<Hresult(const Object*, const void*, Handle*)>(d, 3)(d, nullptr, &found) == xuser::kUserNotFound);
  u64 registration = 0;
  CHECK(method<Hresult(const Object*, const void*, void*, const void*, u64*)>(o, 33)(o, nullptr, nullptr, nullptr,
                                                                                     &registration) == kOk);
  CHECK(registration != 0);
  CHECK(method<bool(const Object*, u64, bool)>(o, 34)(o, registration, true));
}

TEST(xpackage_own_installation) {
  const Object* o = query(xpackage::kProvider, xpackage::kIid2026);
  REQUIRE(o != nullptr);
  const std::string ours = xpackage::identifier();
  CHECK(ours.size() == 8);

  u8 buffer[33] = {};
  CHECK(method<Hresult(const Object*, usize, u8*)>(o, 3)(o, sizeof buffer, buffer) == kOk);
  CHECK(ours == reinterpret_cast<const char*>(buffer));
  CHECK(method<Hresult(const Object*, usize, u8*)>(o, 3)(o, 8, buffer) == xasync::kNotSufficientBuffer);
  CHECK(method<bool(const Object*)>(o, 4)(o));

  using Availability = Hresult(const Object*, const char*, u32, const void*, u32*);
  u32 availability = 9;
  CHECK(method<Availability>(o, 12)(o, ours.c_str(), 0, nullptr, &availability) == kOk);
  CHECK(availability == 0);
  CHECK(method<Availability>(o, 12)(o, "SOMETHINGELSE", 0, nullptr, &availability) == xpackage::kNoPackage);
  CHECK(method<Availability>(o, 12)(o, nullptr, 0, nullptr, &availability) == xpackage::kNoPackage);

  using Monitor = Hresult(const Object*, const char*, u32, const void*, u32, const void*, const void**);
  const void* monitor = nullptr;
  CHECK(method<Monitor>(o, 5)(o, ours.c_str(), 0, nullptr, 0, nullptr, &monitor) == kOk);
  CHECK(monitor != nullptr);
  xpackage::Progress progress{1, 2, 3, false, false};
  method<void(const Object*, const void*, xpackage::Progress*)>(o, 7)(o, monitor, &progress);
  CHECK(progress.launchable);
  CHECK(progress.completed);
  CHECK(progress.total_bytes == progress.installed_bytes);
  CHECK(progress.total_bytes == progress.launch_bytes);

  // Installing chunks is done at once; the result is the monitor.
  using Install = Hresult(const Object*, const char*, u32, const void*, u32, bool, AsyncBlock*);
  AsyncBlock install{};
  CHECK(method<Install>(o, 16)(o, ours.c_str(), 0, nullptr, 0, true, &install) == kOk);
  const void* installed = nullptr;
  CHECK(method<Hresult(const Object*, AsyncBlock*, const void**)>(o, 17)(o, &install, &installed) == kOk);
  CHECK(installed == monitor);

  u64 bytes = 9;
  bool confirm = true;
  using Estimate = Hresult(const Object*, const char*, u32, const void*, u64*, bool*);
  CHECK(method<Estimate>(o, 18)(o, ours.c_str(), 0, nullptr, &bytes, &confirm) == kOk);
  CHECK(bytes == 0);
  CHECK(!confirm);

  // No other package: mounting fails, uninstalling is refused, none listed.
  AsyncBlock mount{};
  CHECK(method<Hresult(const Object*, const char*, AsyncBlock*)>(o, 37)(o, "DLC", &mount) == kOk);
  CHECK(xasync::XAsyncGetStatus(&mount, true) == xpackage::kNoPackage);
  const void* mounted = nullptr;
  CHECK(method<Hresult(const Object*, AsyncBlock*, const void**)>(o, 38)(o, &mount, &mounted) == xpackage::kNoPackage);
  CHECK(!method<bool(const Object*, const char*)>(o, 34)(o, "DLC"));
  CHECK(method<Hresult(const Object*, u32, u32, void*, const void*)>(o, 39)(o, 1, 0, nullptr, nullptr) == kOk);
  CHECK(method<Hresult(const Object*, const void*, usize, u8*)>(o, 25)(o, nullptr, sizeof buffer, buffer) ==
        xasync::kInvalidArg);
}

TEST(xgameui_profile_card_and_limit) {
  const Object* o = query(xgameui::kProvider, xgameui::kIid2026);
  REQUIRE(o != nullptr);
  AsyncBlock block{};
  CHECK(method<Hresult(const Object*, AsyncBlock*, const void*, u64)>(o, 7)(o, &block, nullptr, xuser::kXuid) == kOk);
  CHECK(xasync::XAsyncGetStatus(&block, true) == kOk);
  CHECK(method<Hresult(const Object*, AsyncBlock*)>(o, 8)(o, &block) == kOk);

  CHECK(xgameui::detail::limit("hello", 0) == "hello");
  CHECK(xgameui::detail::limit("hello", 3) == "hel");
  CHECK(xgameui::detail::limit("hello", 9) == "hello");
  // Characters, not bytes: "h", e-acute (two bytes), "l".
  CHECK(xgameui::detail::limit("h\xc3\xa9l", 2) == "h\xc3\xa9");
}

TEST(xnetworking_offline) {
  const Object* o = query(xnetworking::kProvider, xnetworking::kIid2026);
  REQUIRE(o != nullptr);
  u16 port = 0;
  CHECK(method<Hresult(const Object*, u16*)>(o, 3)(o, &port) == kOk);
  CHECK(port == 3074);
  CHECK(method<Hresult(const Object*, u16*)>(o, 3)(o, nullptr) == xasync::kInvalidArg);

  AsyncBlock block{};
  CHECK(method<Hresult(const Object*, AsyncBlock*)>(o, 4)(o, &block) == kOk);
  port = 0;
  CHECK(method<Hresult(const Object*, AsyncBlock*, u16*)>(o, 5)(o, &block, &port) == kOk);
  CHECK(port == 3074);

  xnetworking::ConnectivityHint hint{};
  CHECK(method<Hresult(const Object*, xnetworking::ConnectivityHint*)>(o, 15)(o, &hint) == kOk);
  CHECK((hint == xnetworking::ConnectivityHint{1, 0, 0, true, false, false, false}));

  AsyncBlock security{};
  CHECK(method<Hresult(const Object*, const char*, AsyncBlock*)>(o, 8)(o, "https://example.invalid/", &security) ==
        kOk);
  CHECK(xasync::XAsyncGetStatus(&security, true) == xnetworking::kUnreachable);
  usize size = 0;
  CHECK(method<Hresult(const Object*, AsyncBlock*, usize*)>(o, 9)(o, &security, &size) == xnetworking::kUnreachable);
  CHECK(method<Hresult(const Object*, void*, const void*)>(o, 14)(o, nullptr, nullptr) == xnetworking::kUnreachable);

  u64 registration = 0;
  CHECK(method<Hresult(const Object*, const void*, void*, const void*, u64*)>(o, 16)(o, nullptr, nullptr, nullptr,
                                                                                     &registration) == kOk);
  CHECK(registration != 0);
  CHECK(method<bool(const Object*, u64, bool)>(o, 17)(o, registration, false));
}

TEST(speech_is_silent) {
  const Object* o = query(speech::kProvider, speech::kIid);
  REQUIRE(o != nullptr);
  CHECK(method<Hresult(const Object*, void*, const void*)>(o, 8)(o, nullptr, nullptr) == kOk);
  const u8* synthesizer = nullptr;
  CHECK(method<Hresult(const Object*, const u8**)>(o, 9)(o, &synthesizer) == kOk);
  REQUIRE(synthesizer != nullptr);
  CHECK(method<Hresult(const Object*, const u8*)>(o, 11)(o, synthesizer) == kOk);

  using CreateStream = Hresult(const Object*, const u8*, const char*, const u8**);
  const u8* stream = nullptr;
  CHECK(method<CreateStream>(o, 13)(o, synthesizer, "hello", &stream) == kOk);
  REQUIRE(stream != nullptr);
  CHECK(stream != synthesizer);
  const u8* ssml = nullptr;
  CHECK(method<CreateStream>(o, 21)(o, synthesizer, "<speak>hello</speak>", &ssml) == kOk);
  CHECK(ssml == stream);

  usize size = 0;
  CHECK(method<Hresult(const Object*, const u8*, usize*)>(o, 15)(o, stream, &size) == kOk);
  CHECK(size == 44);

  using StreamData = Hresult(const Object*, const u8*, usize, u8*, usize*);
  u8 wave[64] = {};
  usize used = 0;
  CHECK(method<StreamData>(o, 16)(o, stream, 43, wave, &used) == xasync::kNotSufficientBuffer);
  CHECK(method<StreamData>(o, 16)(o, stream, sizeof wave, nullptr, &used) == xasync::kNotSufficientBuffer);
  CHECK(method<StreamData>(o, 16)(o, stream, sizeof wave, wave, &used) == kOk);
  CHECK(used == 44);
  CHECK(std::memcmp(wave, "RIFF\x24\0\0\0WAVEfmt ", 16) == 0);
  CHECK(std::memcmp(wave + 36, "data\0\0\0\0", 8) == 0);
  CHECK(wave[24] == 0x80 && wave[25] == 0x3e);  // 16,000 Hz

  CHECK(method<Hresult(const Object*, const u8*)>(o, 14)(o, stream) == kOk);
  CHECK(method<Hresult(const Object*, const u8*)>(o, 10)(o, synthesizer) == kOk);
}

namespace {
void on_other_complete(AsyncBlock*) { g_events.push_back(3); }
}  // namespace

// Upstream #5490: the completion routine is read, and the completion queue
// taken, before the status is published. Once it is, the title may reuse the
// block (here: another routine written into it) and close the queue handle
// it named, before the queued completion runs; the routine the call was made
// with still runs, through the queue the call held.
TEST(xasync_completion_keeps_the_routine_and_queue_it_was_published_with) {
  g_events.clear();
  Queue* queue = nullptr;
  REQUIRE(xasync::XTaskQueueCreate(0, 0, &queue) == kOk);  // manual, manual
  Queue* ours = nullptr;
  REQUIRE(xasync::XTaskQueueDuplicateHandle(queue, &ours) == kOk);
  AsyncBlock block{};
  block.queue = queue;
  block.callback = &on_complete;
  REQUIRE(xasync::XAsyncRun(&block, &do_work) == kOk);
  CHECK(xasync::XTaskQueueDispatch(ours, 0, 0));  // the work: status published, completion queued
  CHECK(xasync::XAsyncGetStatus(&block, false) == kOk);
  // The title is free to reuse the block and let go of its handle now.
  block.callback = &on_other_complete;
  block.queue = nullptr;
  xasync::XTaskQueueCloseHandle(queue);
  CHECK(xasync::XTaskQueueDispatch(ours, 1, 0));
  CHECK(g_events == std::vector<int>({1, 2}));
  xasync::XTaskQueueCloseHandle(ours);
}

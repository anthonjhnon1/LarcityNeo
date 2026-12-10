// XTaskQueue and XAsync (port of larp-hle modules/xasync.rs).
#include "larp/hle/modules/xasync.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>

#include "larp/core/platform.h"
#include "larp/hle/modules/placement.h"

namespace larp::hle::xasync {

namespace {

using xgameruntime::Interface;
using xgameruntime::kOk;
using xgameruntime::Methods;
using xgameruntime::Object;

constexpr u32 kWork = 0;
constexpr u32 kCompletion = 1;
constexpr u32 kInfinite = 0xFFFF'FFFFu;

// A counted reference to a `T` that carries its own count (`refs`), so a
// reference can be taken from the raw pointer a title holds as a handle.
template <class T>
class Ref {
 public:
  Ref() noexcept = default;
  // Takes over one reference.
  static Ref adopt(T* p) noexcept {
    Ref r;
    r.p_ = p;
    return r;
  }
  // Takes a new reference.
  static Ref share(T* p) noexcept {
    if (p != nullptr) p->refs.fetch_add(1, std::memory_order_relaxed);
    return adopt(p);
  }
  static void drop(T* p) noexcept {
    if (p != nullptr && p->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete p;
  }
  Ref(const Ref& o) noexcept : p_(o.p_) {
    if (p_ != nullptr) p_->refs.fetch_add(1, std::memory_order_relaxed);
  }
  Ref(Ref&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
  Ref& operator=(Ref o) noexcept {
    std::swap(p_, o.p_);
    return *this;
  }
  ~Ref() { drop(p_); }

  [[nodiscard]] T* get() const noexcept { return p_; }
  T* operator->() const noexcept { return p_; }
  explicit operator bool() const noexcept { return p_ != nullptr; }
  // Gives the reference up to the caller (a handle).
  [[nodiscard]] T* into_raw() noexcept { return std::exchange(p_, nullptr); }
  [[nodiscard]] usize count() const noexcept { return p_->refs.load(std::memory_order_acquire); }

 private:
  T* p_ = nullptr;
};

enum class Mode : u8 { Manual, ThreadPool, Serialized, Immediate };

std::optional<Mode> mode_from_raw(u32 mode) noexcept {
  if (mode > 3) return std::nullopt;
  return static_cast<Mode>(mode);
}

// A title callback and its context: a task queue callback, or an async
// block's completion routine read before its status was published (the
// block is passed back to it, never read again here).
struct Task {
  void* context;
  Callback* callback;
  CompletionRoutine* completion = nullptr;

  void run(bool canceled) const {
    if (completion != nullptr) {
      completion(static_cast<AsyncBlock*>(context));
    } else {
      callback(context, canceled);
    }
  }
};

// A termination callback and its context.
struct TermCallback {
  void* context;
  TerminatedCallback* callback;

  void run() const { callback(context); }
};

struct QueueAccounting;

// Tracks one executing termination callback so `XTaskQueueTerminate(wait)`
// returns only after termination callbacks have finished.
class RunningCallbackGuard {
 public:
  RunningCallbackGuard() noexcept = default;
  explicit RunningCallbackGuard(std::shared_ptr<QueueAccounting> a) noexcept : accounting_(std::move(a)) {}
  RunningCallbackGuard(RunningCallbackGuard&&) noexcept = default;
  RunningCallbackGuard& operator=(RunningCallbackGuard&& o) noexcept {
    if (this != &o) {
      release();
      accounting_ = std::move(o.accounting_);
    }
    return *this;
  }
  ~RunningCallbackGuard() { release(); }
  void release();

 private:
  std::shared_ptr<QueueAccounting> accounting_;
};

// What becomes due when a queue's last outstanding work ends: its pending
// termination callbacks, counted as running.
struct ReadyCallbacks {
  std::vector<TermCallback> callbacks;
  RunningCallbackGuard guard;
};

// Per-queue termination and outstanding-work state, owned apart from `Queue`
// and `Port` so that queued tasks never hold a reference back to their queue.
struct QueueAccounting : std::enable_shared_from_this<QueueAccounting> {
  std::atomic<bool> terminated{false};
  // Under `lock`:
  std::mutex lock;
  bool term_terminated = false;
  usize outstanding = 0;
  std::vector<TermCallback> pending_callbacks;
  usize running_callbacks = 0;
  std::condition_variable term_cv;

  [[nodiscard]] bool is_terminated() const noexcept { return terminated.load(std::memory_order_acquire); }

  // Waits until `deadline`; true when the queue was terminated first.
  bool wait_delay(std::chrono::steady_clock::time_point deadline) {
    std::unique_lock guard(lock);
    while (!term_terminated) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      if (term_cv.wait_until(guard, deadline) == std::cv_status::timeout) return term_terminated;
    }
    return true;
  }

  // With `lock` held.
  std::optional<ReadyCallbacks> take_ready_termination_callbacks() {
    if (!term_terminated || outstanding != 0 || pending_callbacks.empty()) return std::nullopt;
    ReadyCallbacks ready{std::move(pending_callbacks), RunningCallbackGuard(shared_from_this())};
    pending_callbacks.clear();
    ++running_callbacks;
    return ready;
  }

  void dispatch_pending_termination_callbacks() {
    std::optional<ReadyCallbacks> ready;
    {
      const std::lock_guard guard(lock);
      ready = take_ready_termination_callbacks();
    }
    if (ready) spawn_termination_callbacks(std::move(*ready));
  }

  static void spawn_termination_callbacks(ReadyCallbacks ready) {
    std::thread([ready = std::move(ready)]() mutable {
      larp::thread::set_name("xasync: terminated callback");
      placement::title_thread();
      for (const TermCallback& callback : ready.callbacks) callback.run();
      ready.guard.release();
    }).detach();
  }
};

void RunningCallbackGuard::release() {
  const std::shared_ptr<QueueAccounting> accounting = std::move(accounting_);
  accounting_.reset();
  if (!accounting) return;
  const std::lock_guard guard(accounting->lock);
  if (--accounting->running_callbacks == 0) accounting->term_cv.notify_all();
}

// Tracks one outstanding piece of work belonging to a queue: taken while
// checking that the queue is not terminated, and released only after the
// callback has returned (or was refused before a port took it).
class WorkGuard {
 public:
  WorkGuard() noexcept = default;
  WorkGuard(WorkGuard&&) noexcept = default;
  WorkGuard& operator=(WorkGuard&& o) noexcept {
    if (this != &o) {
      release();
      accounting_ = std::move(o.accounting_);
    }
    return *this;
  }
  ~WorkGuard() { release(); }

  static std::optional<WorkGuard> try_acquire(const std::shared_ptr<QueueAccounting>& accounting) {
    const std::lock_guard guard(accounting->lock);
    if (accounting->term_terminated) return std::nullopt;
    ++accounting->outstanding;
    WorkGuard work;
    work.accounting_ = accounting;
    return work;
  }

  void release() {
    const std::shared_ptr<QueueAccounting> accounting = std::move(accounting_);
    accounting_.reset();
    if (!accounting) return;
    std::optional<ReadyCallbacks> ready;
    {
      const std::lock_guard guard(accounting->lock);
      if (--accounting->outstanding == 0) {
        accounting->term_cv.notify_all();
        ready = accounting->take_ready_termination_callbacks();
      }
    }
    if (ready) QueueAccounting::spawn_termination_callbacks(std::move(*ready));
  }

  [[nodiscard]] const QueueAccounting* accounting() const noexcept { return accounting_.get(); }

 private:
  std::shared_ptr<QueueAccounting> accounting_;
};

// A task bound, through its accounting token, to the queue it was submitted
// through.
struct ScheduledTask {
  Task task;
  WorkGuard work;

  [[nodiscard]] bool belongs_to(const QueueAccounting* accounting) const noexcept {
    return work.accounting() == accounting;
  }
  [[nodiscard]] bool is_canceled() const noexcept { return work.accounting()->is_terminated(); }

  // Runs the callback, then gives the work up.
  void run(bool canceled) {
    task.run(canceled);
    work.release();
  }
};

// Takes the tasks of one queue out of `deque`, keeping the others' order.
std::vector<ScheduledTask> drain_queue_tasks(std::deque<ScheduledTask>& deque, const QueueAccounting* accounting) {
  std::vector<ScheduledTask> removed;
  const usize len = deque.size();
  for (usize i = 0; i < len; ++i) {
    ScheduledTask task = std::move(deque.front());
    deque.pop_front();
    if (task.belongs_to(accounting)) {
      removed.push_back(std::move(task));
    } else {
      deque.push_back(std::move(task));
    }
  }
  return removed;
}

// The thread pool behind thread-pool ports: idle workers are reused, and a
// new one starts whenever more tasks wait than workers idle, so a callback
// that blocks on another never starves it. Workers stay for reuse.
struct Pool {
  std::mutex lock;
  std::deque<ScheduledTask> tasks;
  usize idle = 0;
  std::condition_variable ready;

  // False (and `task` left with the caller) when its queue was terminated.
  bool submit(ScheduledTask& task) {
    const std::lock_guard guard(lock);
    if (task.is_canceled()) return false;
    tasks.push_back(std::move(task));
    if (tasks.size() > idle) {
      std::thread([this] {
        larp::thread::set_name("xasync: worker");
        placement::title_thread();
        work();
      }).detach();
    } else {
      ready.notify_one();
    }
    return true;
  }

  std::vector<ScheduledTask> drain_for(const QueueAccounting* accounting) {
    const std::lock_guard guard(lock);
    return drain_queue_tasks(tasks, accounting);
  }

  void work() {
    std::unique_lock guard(lock);
    for (;;) {
      while (tasks.empty()) {
        ++idle;
        ready.wait(guard);
        --idle;
      }
      ScheduledTask task = std::move(tasks.front());
      tasks.pop_front();
      guard.unlock();
      task.run(task.is_canceled());
      guard.lock();
    }
  }
};

// Never destroyed: its workers live as long as the process.
Pool& pool() {
  static Pool& instance = *new Pool;
  return instance;
}

struct Port {
  std::atomic<usize> refs{1};
  const Mode mode;
  std::mutex lock;
  std::deque<ScheduledTask> tasks;
  std::condition_variable ready;

  explicit Port(Mode m) : mode(m) {}

  static Ref<Port> create(Mode mode) {
    Ref<Port> port = Ref<Port>::adopt(new Port(mode));
    if (mode == Mode::Serialized) {
      // The worker ends once it holds the last reference (every queue using
      // the port is closed) and nothing is left to run.
      std::thread([worker = port] {
        larp::thread::set_name("xasync: serialized port");
        placement::title_thread();
        for (;;) {
          if (std::optional<ScheduledTask> task = worker->take(1000, [] { return false; })) {
            task->run(task->is_canceled());
          } else if (worker.count() == 1) {
            break;
          }
        }
      }).detach();
    }
    return port;
  }

  // False (and `task` left with the caller) when its queue was terminated.
  bool submit(ScheduledTask& task) {
    switch (mode) {
      case Mode::Immediate:
        if (task.is_canceled()) return false;
        task.run(false);
        return true;
      case Mode::ThreadPool:
        return pool().submit(task);
      case Mode::Manual:
      case Mode::Serialized:
        break;
    }
    {
      const std::lock_guard guard(lock);
      if (task.is_canceled()) return false;
      tasks.push_back(std::move(task));
    }
    ready.notify_one();
    return true;
  }

  std::vector<ScheduledTask> drain_for(const QueueAccounting* accounting) {
    std::vector<ScheduledTask> removed;
    {
      const std::lock_guard guard(lock);
      removed = drain_queue_tasks(tasks, accounting);
    }
    // Dispatches waiting on this queue end: nothing more will come. (Those
    // of other queues on the port see theirs is open and wait on.) After
    // the lock above, so none misses both flag and wake.
    ready.notify_all();
    return removed;
  }

  // The next queued task, waiting up to `timeout_ms`, or until `ended`
  // (checked whenever the port is woken) says no task will come.
  template <class Ended>
  std::optional<ScheduledTask> take(u32 timeout_ms, Ended ended) {
    std::unique_lock guard(lock);
    const auto over = [&] { return !tasks.empty() || ended(); };
    if (timeout_ms == kInfinite) {
      ready.wait(guard, over);
    } else {
      ready.wait_for(guard, std::chrono::milliseconds(timeout_ms), over);
    }
    if (ended()) return std::nullopt;
    if (tasks.empty()) return std::nullopt;
    std::optional<ScheduledTask> task(std::move(tasks.front()));
    tasks.pop_front();
    return task;
  }
};

struct Monitor {
  u64 id;
  void* context;
  MonitorCallback* callback;
};

}  // namespace

struct Queue {
  std::atomic<usize> refs{1};
  Ref<Port> ports[2];
  std::mutex monitors_lock;
  std::vector<Monitor> monitors;
  std::shared_ptr<QueueAccounting> accounting = std::make_shared<QueueAccounting>();

  [[nodiscard]] bool is_terminated() const noexcept { return accounting->is_terminated(); }

  // What is still queued for this queue, taken off its ports.
  std::vector<ScheduledTask> drain_pending_tasks() {
    std::vector<ScheduledTask> pending;
    bool uses_pool = false;
    const auto append = [&pending](std::vector<ScheduledTask> more) {
      for (ScheduledTask& task : more) pending.push_back(std::move(task));
    };
    for (const Ref<Port>& port : ports) {
      if (port->mode == Mode::ThreadPool) uses_pool = true;
      append(port->drain_for(accounting.get()));
    }
    if (uses_pool) append(pool().drain_for(accounting.get()));
    return pending;
  }
};

namespace {

Ref<Queue> make_queue(Ref<Port> work, Ref<Port> completion) {
  Ref<Queue> queue = Ref<Queue>::adopt(new Queue);
  queue->ports[kWork] = std::move(work);
  queue->ports[kCompletion] = std::move(completion);
  return queue;
}

// Delivers `task` unless the queue was terminated: false then, and `task`
// is left with the caller.
bool deliver(const Ref<Queue>& queue, u32 port, ScheduledTask& task) {
  if (!queue->ports[port]->submit(task)) return false;
  // Copied out: a monitor may unregister itself.
  std::vector<Monitor> monitors;
  {
    const std::lock_guard guard(queue->monitors_lock);
    monitors = queue->monitors;
  }
  for (const Monitor& monitor : monitors) monitor.callback(monitor.context, queue.get(), port);
  return true;
}

Hresult submit(const Ref<Queue>& queue, u32 port, u32 delay_ms, Task task) {
  if (port > kCompletion) return kInvalidArg;
  std::optional<WorkGuard> work = WorkGuard::try_acquire(queue->accounting);
  if (!work) return kAbort;
  ScheduledTask scheduled{task, std::move(*work)};
  if (delay_ms == 0) {
    // (Refused: the work is given up as `scheduled` goes.)
    if (!deliver(queue, port, scheduled)) return kAbort;
  } else {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
    std::thread([queue, port, deadline, scheduled = std::move(scheduled)]() mutable {
      // (It delivers: the title's monitor callbacks, and an immediate port's task.)
      placement::title_thread();
      if (queue->accounting->wait_delay(deadline)) {
        scheduled.run(true);
      } else if (!deliver(queue, port, scheduled)) {
        scheduled.run(true);
      }
    }).detach();
  }
  return kOk;
}

// The process queue: not `set` until first used (then a thread-pool queue),
// `set` and null once the title clears it.
struct ProcessQueue {
  std::mutex lock;
  bool set = false;
  Ref<Queue> queue;
};

ProcessQueue& process_state() {
  static ProcessQueue& instance = *new ProcessQueue;
  return instance;
}

Ref<Queue> process_queue() {
  ProcessQueue& state = process_state();
  const std::lock_guard guard(state.lock);
  if (!state.set) {
    Ref<Port> work = Port::create(Mode::ThreadPool);
    Ref<Port> completion = Port::create(Mode::ThreadPool);
    state.queue = make_queue(std::move(work), std::move(completion));
    state.set = true;
  }
  return state.queue;
}

// A new reference to the queue behind `handle` (null: the process queue).
Ref<Queue> open_queue(Queue* handle) {
  if (handle == nullptr) return process_queue();
  // A handle we returned, which the title has not closed.
  return Ref<Queue>::share(handle);
}

// One call in flight, until its result is taken or it fails.
struct Call {
  Provider* provider = nullptr;
  void* context = nullptr;
  const void* identity = nullptr;
  // Under `lock`: `completing` once a result was accepted (the first one
  // wins), `done` once it is published.
  std::mutex lock;
  bool completing = false;
  bool done = false;
  std::condition_variable finished;

  Hresult invoke(u32 op, AsyncBlock* block, usize size, void* buffer) const {
    const ProviderData data{block, size, buffer, context};
    return provider(op, &data);
  }
};

// Calls by block address.
struct Calls {
  std::mutex lock;
  std::unordered_map<AsyncBlock*, std::shared_ptr<Call>> map;
};

Calls& calls() {
  static Calls& instance = *new Calls;
  return instance;
}

std::shared_ptr<Call> find_call(AsyncBlock* block) {
  Calls& all = calls();
  const std::lock_guard guard(all.lock);
  const auto it = all.map.find(block);
  return it == all.map.end() ? nullptr : it->second;
}

// The block's status and result-size words: the title's block outlives the
// call; its system area is ours.
std::atomic_ref<usize> status_word(AsyncBlock* block) noexcept { return std::atomic_ref<usize>(block->internal[1]); }
std::atomic_ref<usize> size_word(AsyncBlock* block) noexcept { return std::atomic_ref<usize>(block->internal[2]); }

usize status_bits(Hresult hr) noexcept { return static_cast<usize>(static_cast<u32>(hr)); }

Hresult status(AsyncBlock* block) noexcept {
  return static_cast<Hresult>(static_cast<u32>(status_word(block).load(std::memory_order_acquire)));
}

void complete_call(const std::shared_ptr<Call>& call, AsyncBlock* block, Hresult result, usize required_size) {
  if (result == kPending) return;
  {
    const std::lock_guard state(call->lock);
    if (call->completing) return;
    call->completing = true;
  }
  // Read and hold before publishing (upstream #5490): once the status is set,
  // or the cleanup below has run, the title may free or reuse the block and
  // close its queue handle. A block in flight is valid; its status stays
  // pending until published below. The routine goes into the task itself,
  // and the queue is opened (a reference of ours) now.
  CompletionRoutine* const routine = block->callback;
  const Ref<Queue> completion_queue = routine != nullptr ? open_queue(block->queue) : Ref<Queue>{};
  const bool release_now = result < 0 || required_size == 0;
  if (release_now) {
    // Cleanup runs before the block leaves the calls and its status is
    // published: neither lock is held meanwhile, the block stays valid, and
    // a waiting XAsyncGetStatus keeps waiting until the result is published.
    call->invoke(kOpCleanup, block, 0, nullptr);
  }
  {
    // The calls stay locked across removal and the status store, so that no
    // waiting XAsyncGetStatus misses the block among the calls while its
    // status is still pending; removal comes first, so that a caller who
    // sees the final status can use the block again at once.
    Calls& all = calls();
    const std::lock_guard calls_guard(all.lock);
    const std::lock_guard state(call->lock);
    if (release_now) {
      const auto it = all.map.find(block);
      if (it != all.map.end() && it->second == call) all.map.erase(it);
    }
    size_word(block).store(required_size, std::memory_order_release);
    status_word(block).store(status_bits(result), std::memory_order_release);
    call->done = true;
    call->finished.notify_all();
  }
  if (routine != nullptr) {
    const Task task{block, nullptr, routine};
    if (!completion_queue || submit(completion_queue, kCompletion, 0, task) != kOk) task.run(true);
  }
}

// As XAsyncComplete, but only while `block` still carries the call with
// `expected_context`: a worker that ends after its call was cancelled must
// not complete a new call begun on the same block.
void complete_with_context(AsyncBlock* block, const void* expected_context, Hresult result, usize required_size) {
  const std::shared_ptr<Call> call = find_call(block);
  if (!call || call->context != expected_context) return;
  complete_call(call, block, result, required_size);
}

void scheduled_work(void* context, bool canceled) {
  AsyncBlock* block = static_cast<AsyncBlock*>(context);
  const std::shared_ptr<Call> call = find_call(block);
  if (!call) return;
  const Hresult hr = canceled ? kAbort : call->invoke(kOpDoWork, block, 0, nullptr);
  if (hr != kPending) XAsyncComplete(block, hr, 0);
}

}  // namespace

Hresult XTaskQueueCreate(u32 work, u32 completion, Queue** out) {
  const std::optional<Mode> work_mode = mode_from_raw(work);
  const std::optional<Mode> completion_mode = mode_from_raw(completion);
  if (!work_mode || !completion_mode) return kInvalidArg;
  if (out == nullptr) return kInvalidArg;
  Ref<Port> work_port = Port::create(*work_mode);
  Ref<Port> completion_port = Port::create(*completion_mode);
  *out = make_queue(std::move(work_port), std::move(completion_port)).into_raw();
  return kOk;
}

Hresult XTaskQueueGetPort(Queue* handle, u32 port, void** out) {
  const Ref<Queue> queue = open_queue(handle);
  if (!queue) return kInvalidArg;
  if (port > kCompletion || out == nullptr) return kInvalidArg;
  *out = queue->ports[port].get();
  return kOk;
}

Hresult XTaskQueueCreateComposite(void* work, void* completion, Queue** out) {
  if (work == nullptr || completion == nullptr || out == nullptr) return kInvalidArg;
  // Port handles from `XTaskQueueGetPort`, whose queues are open.
  Ref<Port> work_port = Ref<Port>::share(static_cast<Port*>(work));
  Ref<Port> completion_port = Ref<Port>::share(static_cast<Port*>(completion));
  *out = make_queue(std::move(work_port), std::move(completion_port)).into_raw();
  return kOk;
}

Hresult XTaskQueueDuplicateHandle(Queue* handle, Queue** out) {
  Ref<Queue> queue = open_queue(handle);
  if (!queue || out == nullptr) return kInvalidArg;
  *out = queue.into_raw();
  return kOk;
}

void XTaskQueueCloseHandle(Queue* handle) {
  // A handle we returned; this drops its reference.
  if (handle != nullptr) Ref<Queue>::drop(handle);
}

bool XTaskQueueDispatch(Queue* handle, u32 port, u32 timeout_ms) {
  const Ref<Queue> queue = open_queue(handle);
  if (!queue) return false;
  if (port > kCompletion) return false;
  Port* target = queue->ports[port].get();
  if (target->mode != Mode::Manual || queue->is_terminated()) return false;
  std::optional<ScheduledTask> task = target->take(timeout_ms, [&] { return queue->is_terminated(); });
  if (!task) return false;
  task->run(task->is_canceled());
  return true;
}

Hresult XTaskQueueSubmitDelayedCallback(Queue* handle, u32 port, u32 delay_ms, void* context, Callback* callback) {
  const Ref<Queue> queue = open_queue(handle);
  if (!queue || callback == nullptr) return kInvalidArg;
  return submit(queue, port, delay_ms, Task{context, callback});
}

Hresult XTaskQueueTerminate(Queue* handle, bool wait, void* context, TerminatedCallback* callback) {
  const Ref<Queue> queue = open_queue(handle);
  if (!queue) return kInvalidArg;
  std::optional<TermCallback> term_cb;
  if (callback != nullptr) term_cb = TermCallback{context, callback};
  const std::shared_ptr<QueueAccounting> accounting = queue->accounting;
  {
    const std::lock_guard guard(accounting->lock);
    accounting->term_terminated = true;
    accounting->terminated.store(true, std::memory_order_release);
    if (!wait && term_cb) {
      accounting->pending_callbacks.push_back(*term_cb);
      term_cb.reset();
    }
    accounting->term_cv.notify_all();
  }
  std::vector<ScheduledTask> pending = queue->drain_pending_tasks();
  if (!wait) {
    if (!pending.empty()) {
      std::thread([pending = std::move(pending)]() mutable {
        larp::thread::set_name("xasync: cancel pending");
        placement::title_thread();
        for (ScheduledTask& task : pending) task.run(true);
      }).detach();
    }
    accounting->dispatch_pending_termination_callbacks();
    return kOk;
  }

  for (ScheduledTask& task : pending) task.run(true);
  accounting->dispatch_pending_termination_callbacks();
  RunningCallbackGuard running;
  {
    std::unique_lock guard(accounting->lock);
    accounting->term_cv.wait(guard, [&] {
      return accounting->outstanding == 0 && accounting->running_callbacks == 0 &&
             accounting->pending_callbacks.empty();
    });
    if (term_cb) {
      ++accounting->running_callbacks;
      running = RunningCallbackGuard(accounting);
    }
  }
  if (term_cb) {
    term_cb->run();
    running.release();
  }
  return kOk;
}

Hresult XTaskQueueRegisterMonitor(Queue* handle, void* context, MonitorCallback* callback, u64* token) {
  static std::atomic<u64> next_token{1};
  const Ref<Queue> queue = open_queue(handle);
  if (!queue || callback == nullptr) return kInvalidArg;
  if (token == nullptr) return kInvalidArg;
  const u64 id = next_token.fetch_add(1, std::memory_order_relaxed);
  {
    const std::lock_guard guard(queue->monitors_lock);
    queue->monitors.push_back(Monitor{id, context, callback});
  }
  *token = id;
  return kOk;
}

void XTaskQueueUnregisterMonitor(Queue* handle, u64 token) {
  const Ref<Queue> queue = open_queue(handle);
  if (!queue) return;
  const std::lock_guard guard(queue->monitors_lock);
  std::erase_if(queue->monitors, [token](const Monitor& m) { return m.id == token; });
}

bool XTaskQueueGetCurrentProcessTaskQueue(Queue** out) {
  Ref<Queue> found = process_queue();
  const bool any = static_cast<bool>(found);
  if (out != nullptr) *out = found.into_raw();
  return any;
}

void XTaskQueueSetCurrentProcessTaskQueue(Queue* handle) {
  Ref<Queue> replacement;
  if (handle != nullptr) replacement = open_queue(handle);
  ProcessQueue& state = process_state();
  const std::lock_guard guard(state.lock);
  state.queue = std::move(replacement);
  state.set = true;
}

Hresult XAsyncBegin(AsyncBlock* block, void* context, const void* identity, const char*, Provider* provider) {
  if (provider == nullptr) return kInvalidArg;
  if (block == nullptr) return kInvalidArg;
  const std::shared_ptr<Call> call = std::make_shared<Call>();
  call->provider = provider;
  call->context = context;
  call->identity = identity;
  {
    Calls& all = calls();
    const std::lock_guard guard(all.lock);
    if (all.map.contains(block)) return kInvalidArg;
    status_word(block).store(status_bits(kPending), std::memory_order_release);
    size_word(block).store(0, std::memory_order_release);
    all.map.emplace(block, call);
  }
  // A failed begin fails the call, so the completion routine still runs.
  const Hresult hr = call->invoke(kOpBegin, block, 0, nullptr);
  if (hr < 0) XAsyncComplete(block, hr, 0);
  return kOk;
}

Hresult XAsyncSchedule(AsyncBlock* block, u32 delay_ms) {
  if (block == nullptr || !find_call(block)) return kInvalidArg;
  // A block in flight is valid.
  const Ref<Queue> queue = open_queue(block->queue);
  if (!queue) return kInvalidArg;
  return submit(queue, kWork, delay_ms, Task{block, &scheduled_work});
}

void XAsyncComplete(AsyncBlock* block, Hresult result, usize required_size) {
  const std::shared_ptr<Call> call = find_call(block);
  if (!call) return;
  complete_call(call, block, result, required_size);
}

Hresult XAsyncGetStatus(AsyncBlock* block, bool wait) {
  if (block == nullptr) return kInvalidArg;
  if (wait) {
    if (const std::shared_ptr<Call> call = find_call(block)) {
      std::unique_lock done(call->lock);
      call->finished.wait(done, [&] { return call->done; });
    }
  }
  return status(block);
}

Hresult XAsyncGetResultSize(AsyncBlock* block, usize* out) {
  if (block == nullptr || out == nullptr) return kInvalidArg;
  const Hresult hr = status(block);
  // Any nonnegative completion carries a result, not just S_OK: S_FALSE is
  // a success code too and a provider may return data with it.
  if (hr >= 0) *out = size_word(block).load(std::memory_order_acquire);
  return hr;
}

void XAsyncCancel(AsyncBlock* block) {
  if (const std::shared_ptr<Call> call = find_call(block)) {
    {
      const std::lock_guard state(call->lock);
      if (call->completing) return;
    }
    call->invoke(kOpCancel, block, 0, nullptr);
    complete_call(call, block, kAbort, 0);
  }
}

Hresult XAsyncGetResult(AsyncBlock* block, const void* identity, usize buffer_size, void* buffer, usize* used) {
  if (block == nullptr) return kInvalidArg;
  const Hresult hr = status(block);
  const usize size = size_word(block).load(std::memory_order_acquire);
  if (hr < 0 || size == 0) {
    if (hr >= 0 && used != nullptr) *used = 0;
    return hr;
  }
  // Checked and removed in one step, so that two callers at once cannot run
  // the provider's result and cleanup against each other; the call stays
  // for the errors a caller can retry after.
  std::shared_ptr<Call> call;
  {
    Calls& all = calls();
    const std::lock_guard guard(all.lock);
    const auto it = all.map.find(block);
    if (it == all.map.end()) return kIllegalMethodCall;
    if (it->second->identity != identity) return kInvalidArg;
    if (buffer_size < size || buffer == nullptr) return kNotSufficientBuffer;
    call = std::move(it->second);
    all.map.erase(it);
  }
  const Hresult got = call->invoke(kOpGetResult, block, buffer_size, buffer);
  if (used != nullptr) *used = size;
  call->invoke(kOpCleanup, block, 0, nullptr);
  return got;
}

Hresult finished(AsyncBlock* block, const void* identity, Hresult hr) {
  if (hr < 0) return finished_with(block, identity, std::unexpected(hr));
  return finished_with(block, identity, std::vector<u8>());
}

namespace {

Hresult finished_provider(u32 op, const ProviderData* data) {
  // The runtime passes valid provider data; the context is the boxed result
  // until cleanup frees it.
  AsyncData* result = static_cast<AsyncData*>(data->context);
  switch (op) {
    case kOpCleanup:
      // Boxed in finished_with(); nothing runs after cleanup.
      delete result;
      break;
    case kOpBegin: {
      // Copied out: completing may clean up.
      const Hresult hr = result->has_value() ? kOk : result->error();
      const usize len = result->has_value() ? (*result)->size() : 0;
      XAsyncComplete(data->block, hr, len);
      break;
    }
    case kOpGetResult:
      // The runtime checked the buffer's size.
      if (result->has_value() && !(*result)->empty()) {
        std::memmove(data->buffer, (*result)->data(), (*result)->size());
      }
      break;
    default:
      break;
  }
  return kOk;
}

// Counted: the call holds one reference until cleanup, the worker another,
// so a call cancelled while its work runs does not free the state under it.
struct PendingState {
  std::atomic<usize> refs{1};
  std::mutex lock;
  std::function<AsyncData()> work;
  std::vector<u8> bytes;
  std::atomic<bool> cleaned{false};
};

Hresult pending_provider(u32 op, const ProviderData* data) {
  // The runtime passes valid provider data; the context is the call's
  // reference to the state until cleanup gives it up.
  PendingState* state = static_cast<PendingState*>(data->context);
  switch (op) {
    case kOpCleanup: {
      // The call's reference from pending_with().
      const Ref<PendingState> owned = Ref<PendingState>::adopt(state);
      owned->cleaned.store(true, std::memory_order_release);
      break;
    }
    case kOpBegin: {
      // The state lives while begin runs; the worker gets its own reference.
      Ref<PendingState> worker_state = Ref<PendingState>::share(state);
      std::function<AsyncData()> work;
      {
        const std::lock_guard guard(state->lock);
        work = std::move(state->work);
        state->work = nullptr;
      }
      AsyncBlock* const block = data->block;
      std::thread([block, worker_state = std::move(worker_state), work = std::move(work)] {
        larp::thread::set_name("xasync: asynchronous work");
        // (Its completion can run the title's callback on this thread.)
        placement::title_thread();
        AsyncData result = work ? work() : AsyncData(std::unexpected(kAbort));
        if (worker_state->cleaned.load(std::memory_order_acquire)) return;
        Hresult hr = kOk;
        usize len = 0;
        if (result.has_value()) {
          len = result->size();
          const std::lock_guard guard(worker_state->lock);
          worker_state->bytes = std::move(*result);
        } else {
          hr = result.error();
        }
        // The worker's reference lives across this, so the context cannot
        // be that of a newer call on the same block.
        complete_with_context(block, worker_state.get(), hr, len);
      }).detach();
      break;
    }
    case kOpGetResult: {
      // The runtime checked the buffer's size.
      const std::lock_guard guard(state->lock);
      if (!state->bytes.empty()) std::memmove(data->buffer, state->bytes.data(), state->bytes.size());
      break;
    }
    default:
      break;
  }
  return kOk;
}

Hresult run_provider(u32 op, const ProviderData* data) {
  // The runtime passes valid provider data.
  switch (op) {
    case kOpBegin:
      return XAsyncSchedule(data->block, 0);
    case kOpDoWork: {
      // The context is the `Work` given to `XAsyncRun`.
      Work* work = reinterpret_cast<Work*>(data->context);
      return work(data->block);
    }
    default:
      return kOk;
  }
}

}  // namespace

Hresult finished_with(AsyncBlock* block, const void* identity, AsyncData result) {
  AsyncData* context = new AsyncData(std::move(result));
  const Hresult hr = XAsyncBegin(block, context, identity, nullptr, &finished_provider);
  if (hr < 0) {
    // Refused before the call existed, so no cleanup will come; still ours.
    delete context;
  }
  return hr;
}

Hresult pending_with(AsyncBlock* block, const void* identity, std::function<AsyncData()> work) {
  PendingState* context = new PendingState;
  context->work = std::move(work);
  const Hresult hr = XAsyncBegin(block, context, identity, nullptr, &pending_provider);
  if (hr < 0) {
    // Refused before the call existed; still ours.
    Ref<PendingState>::drop(context);
  }
  return hr;
}

Hresult XAsyncRun(AsyncBlock* block, Work* work) {
  if (work == nullptr) return kInvalidArg;
  const void* identity = reinterpret_cast<const void*>(&XAsyncRun);
  return XAsyncBegin(block, reinterpret_cast<void*>(work), identity, nullptr, &run_provider);
}

namespace {

using This = const Object*;

Hresult m_get_status(This, AsyncBlock* b, u8 wait) { return XAsyncGetStatus(b, wait != 0); }
Hresult m_get_result_size(This, AsyncBlock* b, usize* out) { return XAsyncGetResultSize(b, out); }
void m_cancel(This, AsyncBlock* b) { XAsyncCancel(b); }
Hresult m_run(This, AsyncBlock* b, Work* work) { return XAsyncRun(b, work); }
Hresult m_begin(This, AsyncBlock* b, void* context, const void* identity, const char* name, Provider* provider) {
  return XAsyncBegin(b, context, identity, name, provider);
}
Hresult m_schedule(This, AsyncBlock* b, u32 delay) { return XAsyncSchedule(b, delay); }
void m_complete(This, AsyncBlock* b, Hresult hr, usize size) { XAsyncComplete(b, hr, size); }
Hresult m_get_result(This, AsyncBlock* b, const void* identity, usize size, void* buffer, usize* used) {
  return XAsyncGetResult(b, identity, size, buffer, used);
}
Hresult m_create(This, u32 work, u32 completion, Queue** out) { return XTaskQueueCreate(work, completion, out); }
Hresult m_create_composite(This, void* work, void* completion, Queue** out) {
  return XTaskQueueCreateComposite(work, completion, out);
}
Hresult m_get_port(This, Queue* q, u32 port, void** out) { return XTaskQueueGetPort(q, port, out); }
Hresult m_duplicate(This, Queue* q, Queue** out) { return XTaskQueueDuplicateHandle(q, out); }
bool m_dispatch(This, Queue* q, u32 port, u32 timeout) { return XTaskQueueDispatch(q, port, timeout); }
void m_close(This, Queue* q) { XTaskQueueCloseHandle(q); }
Hresult m_submit(This, Queue* q, u32 port, void* context, Callback* callback) {
  return XTaskQueueSubmitDelayedCallback(q, port, 0, context, callback);
}
Hresult m_submit_delayed(This, Queue* q, u32 port, u32 delay, void* context, Callback* callback) {
  return XTaskQueueSubmitDelayedCallback(q, port, delay, context, callback);
}
Hresult m_terminate(This, Queue* q, u8 wait, void* context, TerminatedCallback* callback) {
  return XTaskQueueTerminate(q, wait != 0, context, callback);
}
Hresult m_register_monitor(This, Queue* q, void* context, MonitorCallback* callback, u64* token) {
  return XTaskQueueRegisterMonitor(q, context, callback, token);
}
void m_unregister_monitor(This, Queue* q, u64 token) { XTaskQueueUnregisterMonitor(q, token); }
bool m_get_process_queue(This, Queue** out) { return XTaskQueueGetCurrentProcessTaskQueue(out); }
void m_set_process_queue(This, Queue* q) { XTaskQueueSetCurrentProcessTaskQueue(q); }
// The runtime's debug check that the caller is not a time-critical thread,
// which every runtime call in a title makes first.
void m_check_thread(This) {}

const Methods<31> kVtable = {{
    LARP_HLE_MISSING(0),                 // 0x00 QueryInterface
    LARP_HLE_SLOT(xgameruntime::add_ref),  // 0x08 AddRef
    LARP_HLE_SLOT(xgameruntime::add_ref),  // 0x10 Release: the object is static
    LARP_HLE_SLOT(m_get_status),         // 0x18
    LARP_HLE_SLOT(m_get_result_size),    // 0x20
    LARP_HLE_SLOT(m_cancel),             // 0x28
    LARP_HLE_SLOT(m_run),                // 0x30
    LARP_HLE_SLOT(m_begin),              // 0x38
    LARP_HLE_MISSING(8),                 // 0x40
    LARP_HLE_SLOT(m_schedule),           // 0x48
    LARP_HLE_SLOT(m_complete),           // 0x50
    LARP_HLE_SLOT(m_get_result),         // 0x58
    LARP_HLE_SLOT(m_create),             // 0x60
    LARP_HLE_SLOT(m_create_composite),   // 0x68
    LARP_HLE_SLOT(m_get_port),           // 0x70
    LARP_HLE_SLOT(m_duplicate),          // 0x78
    LARP_HLE_SLOT(m_dispatch),           // 0x80
    LARP_HLE_SLOT(m_close),              // 0x88
    LARP_HLE_SLOT(m_submit),             // 0x90
    LARP_HLE_SLOT(m_submit_delayed),     // 0x98
    LARP_HLE_MISSING(20),                // 0xa0 register a wait handle
    LARP_HLE_MISSING(21),                // 0xa8 unregister it
    LARP_HLE_SLOT(m_terminate),          // 0xb0
    LARP_HLE_SLOT(m_register_monitor),   // 0xb8
    LARP_HLE_SLOT(m_unregister_monitor), // 0xc0
    LARP_HLE_SLOT(m_get_process_queue),  // 0xc8
    LARP_HLE_SLOT(m_set_process_queue),  // 0xd0
    LARP_HLE_MISSING(27),                // 0xd8 thread time-sensitivity
    LARP_HLE_MISSING(28),                // 0xe0
    LARP_HLE_SLOT(m_check_thread),       // 0xe8
    LARP_HLE_MISSING(30),                // 0xf0
}};

}  // namespace

const xgameruntime::Object object{kVtable.slots, "task queue"};

namespace {
const Interface kInterfaces[] = {{kProvider, kProvider, &object}};
}  // namespace

std::span<const xgameruntime::Interface> interfaces() noexcept { return kInterfaces; }

}  // namespace larp::hle::xasync

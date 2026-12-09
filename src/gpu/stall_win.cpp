#include "larp/gpu/stall.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <thread>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/pipeline.h"
#include "larp/gpu/queue.h"

namespace larp::gpu::stall {

namespace {

// Threads with a slot at most; later ones note nothing.
constexpr usize kSlots = 256;

// A cache line of its own: only its thread writes it.
struct alignas(64) SlotCell {
  std::atomic<u32> thread{0};  // 0: free
  std::atomic<u32> what{0};
  std::atomic<u64> arg{0};
  // Milliseconds since the process's clock began, as g_coarse had it.
  std::atomic<u64> since{0};
};

SlotCell g_slot[kSlots];
std::atomic<u32> g_taken{0};
// The clock (now_ms) as the watching thread last read it (every 100 ms):
// what a note stores, with no clock read of its own.
std::atomic<u64> g_coarse{0};
// The thread that last took a lock of watch (0 the guards', 1 the
// journal's), and when (g_coarse).
std::atomic<u64> g_taker[2][2]{};

// This thread's slot (UINT32_MAX: none yet; kSlots: none left).
thread_local u32 t_mine = UINT32_MAX;

std::mutex g_hooks_mu;
StallHooks g_hooks;

StallHooks hooks() {
  const std::lock_guard lock(g_hooks_mu);
  return g_hooks;
}

u64 now_ms() noexcept {
  static const auto start = std::chrono::steady_clock::now();
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

// g_coarse, or the clock itself while nothing keeps it.
u64 coarse() noexcept {
  const u64 at = g_coarse.load(std::memory_order_relaxed);
  return at == 0 ? now_ms() : at;
}

SlotCell* slot() noexcept {
  if (t_mine == UINT32_MAX) {
    const u32 i = std::min<u32>(g_taken.fetch_add(1, std::memory_order_relaxed), kSlots);
    if (i < kSlots) g_slot[i].thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    t_mine = i;
  }
  return t_mine < kSlots ? &g_slot[t_mine] : nullptr;
}

u64 after_s() {
  static const u64 s = detail::parse_stall_s(env::var(L"LARP_STALL_S"));
  return s;
}

std::atomic<void (*)()> g_stacks{nullptr};

// Every thread's stack, once per run.
void stacks(std::string_view why) {
  static std::atomic<bool> done{false};
  const auto dump = g_stacks.load(std::memory_order_acquire);
  if (dump == nullptr) return;
  if (done.exchange(true, std::memory_order_relaxed)) return;
  log_text(Level::Warn, "gpu", std::format("stall: {}; every thread's stack follows (said once)", why));
  dump();
}

// The UTF-16 a lossy UTF-8 conversion makes of it, as String::from_utf16_lossy.
std::string utf8(std::wstring_view w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<usize>(std::max(n, 0)), '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
  return out;
}

// The name a thread was given (SetThreadDescription), if any.
std::string name_of(u32 thread) {
  const HANDLE handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, thread);
  if (handle == nullptr) return {};
  PWSTR text = nullptr;
  std::string name;
  if (SUCCEEDED(GetThreadDescription(handle, &text)) && text != nullptr) {
    usize n = 0;
    while (text[n] != 0 && n < 256) ++n;
    name = utf8(std::wstring_view(text, n));
    LocalFree(text);
  }
  CloseHandle(handle);
  return name;
}

// LARP_DATA_DIR as the Rust's var_os reads it.
std::optional<std::wstring> data_dir() {
  const DWORD n = GetEnvironmentVariableW(L"LARP_DATA_DIR", nullptr, 0);
  if (n == 0) return std::nullopt;
  std::wstring w(n, L'\0');
  const DWORD got = GetEnvironmentVariableW(L"LARP_DATA_DIR", w.data(), n);
  if (got == 0 || got >= n) return std::nullopt;
  w.resize(got);
  return w;
}

Doing of(pipeline::Doing what) noexcept {
  return what == pipeline::Doing::PipelineWait ? Doing::PipelineWait : Doing::PipelineMake;
}

// The notes the hooks' begin/end pairs hold, innermost last.
thread_local std::vector<Noted> t_held;

}  // namespace

std::string_view name(Doing what) noexcept {
  switch (what) {
    case Doing::Nothing: return "Nothing";
    case Doing::Idle: return "Idle";
    case Doing::GuardsLock: return "GuardsLock";
    case Doing::JournalLock: return "JournalLock";
    case Doing::ReadingWait: return "ReadingWait";
    case Doing::ChangeWait: return "ChangeWait";
    case Doing::Handler: return "Handler";
    case Doing::CardWait: return "CardWait";
    case Doing::LineWait: return "LineWait";
    case Doing::WideWait: return "WideWait";
    case Doing::PipelineWait: return "PipelineWait";
    case Doing::PipelineMake: return "PipelineMake";
  }
  return "Nothing";
}

Noted::Noted(Noted&& other) noexcept : before_(std::exchange(other.before_, std::nullopt)) {}

Noted& Noted::operator=(Noted&& other) noexcept {
  if (this != &other) {
    restore();
    before_ = std::exchange(other.before_, std::nullopt);
  }
  return *this;
}

Noted::~Noted() { restore(); }

void Noted::restore() noexcept {
  if (!before_) return;
  if (SlotCell* s = slot()) {
    s->what.store(before_->what, std::memory_order_relaxed);
    s->arg.store(before_->arg, std::memory_order_relaxed);
    s->since.store(before_->since, std::memory_order_relaxed);
  }
  before_.reset();
}

Noted doing(Doing what, u64 arg) noexcept {
  Noted noted;
  SlotCell* s = slot();
  if (s == nullptr) return noted;
  noted.before_ = Noted::Before{s->what.load(std::memory_order_relaxed), s->arg.load(std::memory_order_relaxed),
                                s->since.load(std::memory_order_relaxed)};
  s->arg.store(arg, std::memory_order_relaxed);
  s->since.store(coarse(), std::memory_order_relaxed);
  s->what.store(static_cast<u32>(what), std::memory_order_relaxed);
  return noted;
}

void took(usize which) noexcept {
  // Stored only where it changes: a thread that takes the lock again and
  // again within the same tenth of a second leaves the line shared.
  const u64 thread = GetCurrentThreadId(), at = coarse();
  if (g_taker[which][0].load(std::memory_order_relaxed) != thread) g_taker[which][0].store(thread, std::memory_order_relaxed);
  if (g_taker[which][1].load(std::memory_order_relaxed) != at) g_taker[which][1].store(at, std::memory_order_relaxed);
}

void start() {
  static std::once_flag once;
  if (after_s() == 0) return;
  std::call_once(once, [] {
    g_coarse.store(now_ms(), std::memory_order_relaxed);
    std::thread([] {
      SetThreadDescription(GetCurrentThread(), L"larp-stall");
      detail::Watch w{frame::current(), now_ms(), 0};
      for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        g_coarse.store(now_ms(), std::memory_order_relaxed);
        if (const auto tick = hooks().host_tick) tick();
        const u64 frame = frame::current();
        const u32 act = detail::look(w, frame, now_ms(), after_s());
        if (act == 0) continue;
        say(std::format("no frame begun for {} s (frame {})", (now_ms() - w.since_ms) / 1000, frame));
        if (act == 2) stacks("still no frame");
      }
    }).detach();
  });
}

void stacks_with(void (*dump)()) noexcept {
  void (*none)() = nullptr;
  g_stacks.compare_exchange_strong(none, dump, std::memory_order_acq_rel);
}

void say(std::string_view why) {
  const std::vector<std::string> lines = detail::report(why);
  // Into a file of its own first: if what stopped the title is the log
  // itself, the lines below never come out.
  if (const auto dir = data_dir()) {
    std::ofstream file(std::filesystem::path(*dir) / L"stalls.log", std::ios::app | std::ios::binary);
    if (file) {
      for (usize i = 0; i < lines.size(); ++i) file << (i == 0 ? "" : "  ") << lines[i] << '\n';
    }
  }
  for (usize i = 0; i < lines.size(); ++i) {
    log_text(Level::Warn, "gpu", i == 0 ? lines[i] : "  stall: " + lines[i]);
  }
}

void set_stall_hooks(const StallHooks& h) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = h;
}

void install() {
  frame::FrameHooks f = frame::frame_hooks();
  f.stall_start = [] { start(); };
  frame::set_frame_hooks(f);
  pipeline::PipelineHooks p = pipeline::pipeline_hooks();
  p.stall_doing = [](pipeline::Doing what, u64 frame, bool begins) {
    if (begins) {
      t_held.push_back(doing(of(what), frame));
    } else if (!t_held.empty()) {
      t_held.pop_back();
    }
  };
  pipeline::set_pipeline_hooks(p);
  queue::QueueHooks q = queue::queue_hooks();
  q.stall_idle = [](bool begins) {
    if (begins) {
      t_held.push_back(doing(Doing::Idle, 0));
    } else if (!t_held.empty()) {
      t_held.pop_back();
    }
  };
  queue::set_queue_hooks(q);
}

namespace detail {

u64 parse_stall_s(std::optional<std::string_view> value) noexcept {
  if (!value) return 20;
  std::string_view v = *value;
  constexpr std::string_view space = " \t\n\r\f\v";
  const usize from = v.find_first_not_of(space);
  if (from == std::string_view::npos) return 20;
  v = v.substr(from, v.find_last_not_of(space) - from + 1);
  // u64's parse: digits only, an optional leading '+', no overflow.
  if (!v.empty() && v.front() == '+') v.remove_prefix(1);
  if (v.empty()) return 20;
  u64 n = 0;
  for (const char c : v) {
    if (c < '0' || c > '9') return 20;
    const u64 d = static_cast<u64>(c - '0');
    if (n > (UINT64_MAX - d) / 10) return 20;
    n = n * 10 + d;
  }
  return n;
}

Doing from(u32 n) noexcept { return n <= static_cast<u32>(Doing::PipelineMake) ? static_cast<Doing>(n) : Doing::Nothing; }

std::optional<Slot> mine() noexcept {
  const SlotCell* s = slot();
  if (s == nullptr) return std::nullopt;
  return Slot{s->thread.load(std::memory_order_relaxed), s->what.load(std::memory_order_relaxed),
              s->arg.load(std::memory_order_relaxed), s->since.load(std::memory_order_relaxed)};
}

std::array<u64, 2> taker(usize which) noexcept {
  return {g_taker[which][0].load(std::memory_order_relaxed), g_taker[which][1].load(std::memory_order_relaxed)};
}

u32 look(Watch& w, u64 frame, u64 now, u64 after) noexcept {
  if (frame != w.frame) {
    w = Watch{frame, now, 0};
    return 0;
  }
  const u64 s = (now > w.since_ms ? now - w.since_ms : 0) / 1000;
  // Said at the time, and once more at three times it (what moved between
  // the two tells a slow wait from a stuck one).
  if ((w.said == 0 && s >= after) || (w.said == 1 && s >= 3 * after)) {
    ++w.said;
    return w.said;
  }
  return 0;
}

std::vector<std::string> report(std::string_view why) {
  const u64 now = now_ms();
  const usize taken = std::min<usize>(g_taken.load(std::memory_order_relaxed), kSlots);
  std::vector<std::string> lines;
  usize idle = 0;
  for (usize i = 0; i < taken; ++i) {
    const SlotCell& s = g_slot[i];
    const Doing what = from(s.what.load(std::memory_order_relaxed));
    if (what == Doing::Nothing) continue;
    if (what == Doing::Idle) {
      ++idle;
      continue;
    }
    const u32 thread = s.thread.load(std::memory_order_relaxed);
    const u64 since = s.since.load(std::memory_order_relaxed);
    lines.push_back(std::format("thread {} \"{}\": {} at {:#x} for {} ms", thread, name_of(thread), name(what),
                                s.arg.load(std::memory_order_relaxed), now > since ? now - since : 0));
  }
  // What waiting queues hold: a title thread may wait for a fence whose
  // signal a queue holds behind a wait.
  const std::vector<std::string> queues = queue::held_report();
  const StallHooks h = hooks();
  const LocksState locks = h.watch_locks_state != nullptr ? h.watch_locks_state() : LocksState{};
  const auto taker_line = [&](usize w) {
    const u64 t = g_taker[w][0].load(std::memory_order_relaxed), at = g_taker[w][1].load(std::memory_order_relaxed);
    return std::format("last taken by thread {} \"{}\" {} ms ago", t, name_of(static_cast<u32>(t)), now > at ? now - at : 0);
  };
  std::vector<std::string> out;
  out.reserve(1 + lines.size() + queues.size());
  out.push_back(std::format(
      "stall: {}; {}; {} threads of ours noted a wait ({} more idle); guards' lock {} ({}), journal's {} ({}); {}", why,
      h.host_submitting_now != nullptr ? h.host_submitting_now() : std::string(), lines.size(), idle,
      locks.guards ? "held" : "free", taker_line(0), locks.journal ? "held" : "free", taker_line(1), locks.text));
  out.insert(out.end(), lines.begin(), lines.end());
  out.insert(out.end(), queues.begin(), queues.end());
  return out;
}

}  // namespace detail

}  // namespace larp::gpu::stall

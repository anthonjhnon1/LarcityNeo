// Thread notices for title images (port of larp-loader threads.rs).
//
// Not ported: the Rust saves its own image's static TLS block around the
// notices of threads Rust's std started, because std aborts when its
// per-thread state was touched before it set the thread up. The C++ runtime
// initialises its thread-locals on demand and has no such check, and putting
// the block back would undo that initialisation, so nothing is saved here.
#include "larp/loader/threads.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <span>
#include <utility>

#include <windows.h>

#include <tlhelp32.h>
#include <winternl.h>

#include "larp/core/log.h"
#include "larp/loader/image.h"
#include "larp/loader/tls_watch.h"

namespace larp::threads {

namespace {

constexpr u32 kDllThreadAttach = 2;
constexpr u32 kDllThreadDetach = 3;

struct Mapped {
  std::shared_ptr<const loader::LoadedImage> image;
  // Its `DLL_PROCESS_ATTACH` is done; only then does it get thread notices.
  bool attached = false;
  // `DisableThreadLibraryCalls`: no more `DllMain` thread notices.
  bool quiet = false;
};

// Every title image we mapped, in load order. Never destroyed: threads end
// after the static destructors ran.
struct Registry {
  std::mutex lock;
  std::vector<Mapped> images;
};

Registry& registry() noexcept {
  static Registry* const r = new Registry;
  return *r;
}

// Set once the process is ending: no more thread notices.
std::atomic<bool> g_exiting{false};

// How long title images may take to detach before the process ends anyway
// (a thread ended while holding a lock their detach code wants).
constexpr u64 kDetachDeadlineMs = 5000;

// The exit watchdog's thread id, set when it runs its own code; 0 until then.
std::atomic<u32> g_watchdog{0};

// Ends this process when the title images do not detach in time. It does
// not use the heap or any lock: a thread that ended can hold them.
void end_process() noexcept { TerminateProcess(GetCurrentProcess(), 1); }

DWORD WINAPI watchdog_main(void*) {
  g_watchdog.store(GetCurrentThreadId(), std::memory_order_seq_cst);
  Sleep(static_cast<DWORD>(kDetachDeadlineMs));
  end_process();
  return 0;
}

constexpr NTSTATUS kStatusNoMoreEntries = static_cast<NTSTATUS>(0x8000001Au);

using NtGetNextThreadFn = NTSTATUS(NTAPI*)(HANDLE process, HANDLE thread, ACCESS_MASK access, ULONG attributes,
                                           ULONG flags, PHANDLE next);

// Thread ids already seen, on the stack: after `TerminateThread` a thread
// that ended can hold the process heap's lock, so nothing here allocates.
struct StackThreadSet {
  std::array<u32, detail::kMaxTrackedThreads> ids{};
  usize len = 0;

  [[nodiscard]] bool contains(u32 id) const noexcept { return std::find(ids.begin(), ids.begin() + len, id) != ids.begin() + len; }
  // False when already there or full.
  bool insert(u32 id) noexcept {
    if (contains(id) || len >= ids.size()) return false;
    ids[len++] = id;
    return true;
  }
};

// Open handles of threads to end, on the stack.
struct TargetHandles {
  std::array<HANDLE, detail::kMaxThreadBatch> handles{};
  usize len = 0;

  TargetHandles() = default;
  TargetHandles(const TargetHandles&) = delete;
  TargetHandles& operator=(const TargetHandles&) = delete;
  ~TargetHandles() {
    for (usize i = 0; i < len; ++i) CloseHandle(handles[i]);
  }
  [[nodiscard]] bool empty() const noexcept { return len == 0; }
  [[nodiscard]] bool full() const noexcept { return len >= handles.size(); }
  void push(HANDLE h) noexcept {
    if (!full()) handles[len++] = h;
  }
  void terminate_and_close() noexcept {
    for (usize i = 0; i < len; ++i) {
      TerminateThread(handles[i], 0);
      CloseHandle(handles[i]);
    }
    len = 0;
  }
};

// A thread's start routine (`ThreadQuerySetWin32StartAddress`); a system
// call, no lock of ours or the loader's.
std::optional<uptr> thread_start_address(HANDLE handle) noexcept {
  constexpr int kThreadQuerySetWin32StartAddress = 9;
  uptr start = 0;
  const NTSTATUS status =
      NtQueryInformationThread(handle, static_cast<THREADINFOCLASS>(kThreadQuerySetWin32StartAddress), &start,
                               static_cast<ULONG>(sizeof start), nullptr);
  if (status != 0) return std::nullopt;
  return start;
}

bool thread_in(HANDLE handle, std::optional<detail::Span> span) noexcept {
  const auto start = thread_start_address(handle);
  return start && detail::in_span(*start, span);
}

// Threads of this process not seen yet, through `NtGetNextThread` (no
// snapshot buffer). False when the walk failed before finding any.
bool collect_targets_nt(NtGetNextThreadFn nt_next, StackThreadSet& seen, std::optional<detail::Span> ntdll,
                        TargetHandles& targets) noexcept {
  const HANDLE process = GetCurrentProcess();
  HANDLE cur = nullptr;
  for (;;) {
    HANDLE next = nullptr;
    const NTSTATUS status = nt_next(process, cur, THREAD_QUERY_LIMITED_INFORMATION, 0, 0, &next);
    if (cur != nullptr) CloseHandle(cur);
    cur = nullptr;
    if (status == kStatusNoMoreEntries) return true;
    if (status < 0 || next == nullptr) return !targets.empty();
    cur = next;
    const DWORD id = GetThreadId(cur);
    if (id == 0 || !seen.insert(id)) continue;
    const HANDLE thread = OpenThread(THREAD_TERMINATE | THREAD_QUERY_INFORMATION, FALSE, id);
    if (thread == nullptr) continue;
    if (thread_in(thread, ntdll)) {
      CloseHandle(thread);
      continue;
    }
    targets.push(thread);
    if (targets.full()) {
      CloseHandle(cur);
      return true;
    }
  }
}

// The same through a thread snapshot, when `NtGetNextThread` is missing or
// failed.
void collect_targets_snapshot(DWORD process, StackThreadSet& seen, std::optional<detail::Span> ntdll,
                              TargetHandles& targets) noexcept {
  const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return;
  THREADENTRY32 entry{};
  entry.dwSize = static_cast<DWORD>(sizeof entry);
  BOOL more = Thread32First(snapshot, &entry);
  while (more) {
    if (entry.th32OwnerProcessID == process && seen.insert(entry.th32ThreadID)) {
      const HANDLE thread = OpenThread(THREAD_TERMINATE | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
      if (thread != nullptr) {
        if (thread_in(thread, ntdll)) {
          CloseHandle(thread);
        } else {
          targets.push(thread);
          if (targets.full()) break;
        }
      }
    }
    more = Thread32Next(snapshot, &entry);
  }
  CloseHandle(snapshot);
}

// Ends every thread of the process but this one and those in `keep` (and
// the ones started while doing so), as `ExitProcess` does first; except the
// system's thread-pool workers, which `TerminateThread` refuses (the process
// fails fast) and which run no title code (no title image uses that pool).
// ntdll's range and `NtGetNextThread` are found before any thread ends;
// after that only stack storage and system calls are used, so a thread that
// ended holding the heap's or the loader's lock does not stop this one
// (upstream #5543: the vectors and `GetModuleHandleExW` here used to).
void end_other_threads(std::span<const u32> keep) noexcept {
  const HMODULE ntdll_module = GetModuleHandleA("ntdll.dll");
  const std::optional<detail::Span> ntdll = detail::ntdll_span();
  const auto nt_next = ntdll_module != nullptr
                           ? reinterpret_cast<NtGetNextThreadFn>(
                                 reinterpret_cast<void*>(GetProcAddress(ntdll_module, "NtGetNextThread")))
                           : nullptr;
  const DWORD process = GetCurrentProcessId();
  StackThreadSet seen;
  seen.insert(GetCurrentThreadId());
  for (const u32 id : keep) seen.insert(id);
  TargetHandles targets;
  for (;;) {
    const bool walked = nt_next != nullptr && collect_targets_nt(nt_next, seen, ntdll, targets);
    if (!walked) collect_targets_snapshot(process, seen, ntdll, targets);
    if (targets.empty()) break;
    targets.terminate_and_close();
  }
}

// Process exit (the CRT's `exit`, which titles call), in `ExitProcess`'s
// order: the title's exit functions have run; every other thread ends
// (title threads and ours); every attached image gets `DLL_PROCESS_DETACH`,
// DLLs in reverse initialisation order, then the exe's TLS callbacks; then
// the CRT ends the process.
void __cdecl detach_all() {
  std::vector<std::shared_ptr<const loader::LoadedImage>> dlls;
  std::vector<std::shared_ptr<const loader::LoadedImage>> exes;
  {
    Registry& r = registry();
    const std::lock_guard<std::mutex> guard(r.lock);
    for (auto m = r.images.rbegin(); m != r.images.rend(); ++m) {
      if (!m->attached) continue;
      m->attached = false;
      (m->image->info().is_dll() ? dlls : exes).push_back(m->image);
    }
  }
  const usize images = dlls.size() + exes.size();
  LARP_LOG(Info, "loader", "process exit: ending other threads, detaching title images", LARP_KV(images));
  g_exiting.store(true, std::memory_order_seq_cst);
  // As on Windows, a lock a thread held when it ended stays taken; detach
  // code that waits for one would hang the exit. The watchdog runs before
  // the other threads end: a thread that ends can hold the heap lock or the
  // loader lock, and a new thread needs both to start. After the deadline
  // it only ends the process; it does not log, because logging needs the
  // heap and the log writer's lock.
  const HANDLE watchdog_thread = CreateThread(nullptr, 0, &watchdog_main, nullptr, 0, nullptr);
  if (watchdog_thread != nullptr) CloseHandle(watchdog_thread);
  // Its start (loader notices) is done only when it runs its own code. The
  // loader notices need the loader lock. This thread can hold it, or a
  // thread that waits for this thread can hold it. Then the watchdog does
  // not start, so this wait has the same deadline.
  const u64 waiting = GetTickCount64();
  u32 watchdog = 0;
  for (;;) {
    watchdog = g_watchdog.load(std::memory_order_seq_cst);
    if (watchdog != 0) break;
    if (GetTickCount64() - waiting >= kDetachDeadlineMs) end_process();
    SwitchToThread();
  }
  end_other_threads(std::span<const u32>(&watchdog, 1));
  // Attached images are bound. A non-null third argument tells the entry
  // points the process is ending.
  void* const ending = reinterpret_cast<void*>(uptr{1});
  for (const auto& image : dlls) (void)image->notify(loader::kDllProcessDetach, true, ending);
  for (const auto& image : exes) (void)image->notify(loader::kDllProcessDetach, true, ending);
}

void NTAPI on_thread(void*, DWORD reason, void*) {
  if (reason != kDllThreadAttach && reason != kDllThreadDetach) return;
  if (g_exiting.load(std::memory_order_seq_cst)) {
    return;  // our exit watchdog, or threads ending with the process
  }
  // A snapshot: title code may map and attach another DLL from here.
  std::vector<std::pair<std::shared_ptr<const loader::LoadedImage>, bool>> notify;
  {
    Registry& r = registry();
    const std::lock_guard<std::mutex> guard(r.lock);
    for (const Mapped& m : r.images) {
      if (m.attached) notify.emplace_back(m.image, !m.quiet);
    }
  }
  if (notify.empty()) return;
  // Ahead of the title's notices, which may write the watched words (a
  // no-op without LARP_DIAGNOSTICS).
  if (reason == kDllThreadAttach) tls_watch::arm_this_thread();
  // Starts in load order, ends in reverse, as the Windows loader does.
  // Attached images have their imports bound.
  if (reason == kDllThreadAttach) {
    for (auto it = notify.begin(); it != notify.end(); ++it) (void)it->first->notify(reason, it->second, nullptr);
  } else {
    for (auto it = notify.rbegin(); it != notify.rend(); ++it) (void)it->first->notify(reason, it->second, nullptr);
  }
}

}  // namespace

// Windows calls every pointer between the CRT's markers `.CRT$XLA` and
// `.CRT$XLZ`; `XLAV` sorts ahead of the usual `XLB`, so ours runs before any
// other callback linked into the exe.
#pragma section(".CRT$XLAV", long, read)
extern "C" __declspec(allocate(".CRT$XLAV")) const PIMAGE_TLS_CALLBACK larp_on_thread_callback = &on_thread;
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:larp_on_thread_callback")

void mapped(const loader::LoadedImage& image) noexcept {
  // Reads our own static, so the linker keeps it (and its section).
  const void* const volatile keep = &larp_on_thread_callback;
  (void)keep;
  auto shared = std::make_shared<const loader::LoadedImage>(image);
  const uptr base = shared->base();
  Registry& r = registry();
  const std::lock_guard<std::mutex> guard(r.lock);
  std::erase_if(r.images, [base](const Mapped& m) { return m.image->base() == base; });
  r.images.push_back(Mapped{std::move(shared), false, false});
}

namespace detail {

void mark_attached(uptr base) noexcept {
  Registry& r = registry();
  const std::lock_guard<std::mutex> guard(r.lock);
  const auto at = std::find_if(r.images.begin(), r.images.end(),
                               [base](const Mapped& m) { return m.image->base() == base; });
  if (at == r.images.end()) return;
  Mapped m = std::move(*at);
  r.images.erase(at);
  m.attached = true;
  r.images.push_back(std::move(m));
}

std::vector<Row> rows() {
  Registry& r = registry();
  const std::lock_guard<std::mutex> guard(r.lock);
  std::vector<Row> out;
  out.reserve(r.images.size());
  for (const Mapped& m : r.images) out.push_back(Row{m.image->base(), m.attached, m.quiet});
  return out;
}

}  // namespace detail

void attached(uptr base) noexcept {
  detail::mark_attached(base);
  static std::atomic<bool> at_exit{false};
  // Registered before the title's own exit functions, so it runs after
  // them, as `ExitProcess` follows `exit`'s functions on Windows.
  if (!at_exit.exchange(true, std::memory_order_seq_cst)) std::atexit(&detach_all);
}

void detached(uptr base) noexcept {
  Registry& r = registry();
  const std::lock_guard<std::mutex> guard(r.lock);
  for (Mapped& m : r.images) {
    if (m.image->base() == base) {
      m.attached = false;
      break;
    }
  }
}

void unmapped(uptr base) noexcept {
  Registry& r = registry();
  const std::lock_guard<std::mutex> guard(r.lock);
  std::erase_if(r.images, [base](const Mapped& m) { return m.image->base() == base; });
}

std::optional<bool> disable_thread_calls(uptr base) noexcept {
  Registry& r = registry();
  const std::lock_guard<std::mutex> guard(r.lock);
  for (Mapped& m : r.images) {
    if (m.image->base() != base) continue;
    if (m.image->info().tls.has_value()) return false;
    m.quiet = true;
    return true;
  }
  return std::nullopt;
}

}  // namespace larp::threads

namespace larp::threads::detail {

std::optional<Span> pe_image_span(uptr base, std::span<const u8> headers) noexcept {
  const auto u16_at = [&](usize at) -> std::optional<u16> {
    if (at > headers.size() || headers.size() - at < 2) return std::nullopt;
    return static_cast<u16>(headers[at] | (headers[at + 1] << 8));
  };
  const auto u32_at = [&](usize at) -> std::optional<u32> {
    if (at > headers.size() || headers.size() - at < 4) return std::nullopt;
    return static_cast<u32>(headers[at]) | (static_cast<u32>(headers[at + 1]) << 8) |
           (static_cast<u32>(headers[at + 2]) << 16) | (static_cast<u32>(headers[at + 3]) << 24);
  };
  if (u16_at(0) != std::optional<u16>(0x5A4D)) return std::nullopt;
  const auto pe = u32_at(0x3C);
  if (!pe || u32_at(*pe) != std::optional<u32>(0x4550)) return std::nullopt;
  const auto magic = u16_at(usize{*pe} + 24);
  if (magic != std::optional<u16>(0x20B) && magic != std::optional<u16>(0x10B)) return std::nullopt;
  // `SizeOfImage` is at offset 56 of the optional header in PE32 and PE32+.
  const auto size = u32_at(usize{*pe} + 24 + 56);
  if (!size || *size == 0 || base > ~uptr{0} - *size) return std::nullopt;
  return Span{base, base + *size};
}

std::optional<Span> ntdll_span() noexcept {
  const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
  if (ntdll == nullptr) return std::nullopt;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(ntdll, &info, sizeof info) == 0 || info.State != MEM_COMMIT || info.Type != MEM_IMAGE ||
      info.RegionSize == 0) {
    return std::nullopt;
  }
  const usize len = std::min<usize>(info.RegionSize, 4096);
  return pe_image_span(reinterpret_cast<uptr>(ntdll), std::span<const u8>(reinterpret_cast<const u8*>(ntdll), len));
}

}  // namespace larp::threads::detail

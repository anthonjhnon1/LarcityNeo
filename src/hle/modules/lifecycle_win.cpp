// The title's life cycle (port of larp-hle modules/lifecycle.rs); see the
// header.
#include "larp/hle/modules/lifecycle.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/modules/placement.h"
#include "larp/hle/modules/gameinput/sdl.h"

#include <windows.h>

namespace larp::hle::lifecycle {

namespace {

// Registration id, routine and context of each suspend routine.
struct Registered {
  usize id;
  Routine* routine;
  void* context;
};

std::mutex g_routines_lock;
std::vector<Registered> g_routines;

// How long the console lets suspend routines run before it ends the title.
constexpr std::chrono::seconds kSuspendDeadline{1};

constexpr u32 kInvalidParameter = 87;  // ERROR_INVALID_PARAMETER

// The window procedure a title window had before ours.
const wchar_t kTitleProc[] = L"larp.wndproc";

// Set in the environment of a relaunched `larp`: an inherited handle of the
// process it replaces.
const wchar_t kRelaunchedFrom[] = L"LARP_RELAUNCHED_FROM";

std::string utf8(std::wstring_view wide) {
  if (wide.empty()) return {};
  const int size = static_cast<int>(wide.size());
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), size, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<usize>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), size, out.data(), n, nullptr, nullptr);
  return out;
}

struct Fitted {
  i32 x, y, width, height;
};

// A console title sizes its window to its render target (3840x2160 on a
// Series X), which can exceed the host's screen. A top-level window larger
// than the work area is shrunk to fit, keeping its proportions, and centred;
// what it shows is scaled to it (the swap chain stretches).
Fitted fit(HWND parent, i32 x, i32 y, i32 width, i32 height) {
  RECT rect{};
  const BOOL known = ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &rect, 0);
  const detail::Area area{static_cast<i32>(rect.left), static_cast<i32>(rect.top), static_cast<i32>(rect.right),
                          static_cast<i32>(rect.bottom)};
  const std::pair<i32, i32> fitted = detail::fit_into(area, width, height);
  if (parent != nullptr || known == 0 || (fitted.first == width && fitted.second == height)) {
    return {x, y, width, height};
  }
  LARP_LOG(Debug, "hle", "title window: fitted to the screen", log_arg("width", width), log_arg("height", height),
           log_arg("to_width", fitted.first), log_arg("to_height", fitted.second));
  const i32 w = fitted.first;
  const i32 h = fitted.second;
  const i32 left = area.left + (area.right - area.left - w) / 2;
  const i32 top = area.top + (area.bottom - area.top - h) / 2;
  return {left, top, w, h};
}

// Compiled host pipelines kept for the next run, then the process ends, as
// the console ends a suspended title.
void end() {
  save_pipeline_cache();
  ::TerminateProcess(::GetCurrentProcess(), 0);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  // A user close (close button, Alt+F4, window or taskbar menu); a console
  // title never sees one, nor a WM_CLOSE from it.
  if (message == WM_SYSCOMMAND && (wparam & 0xFFF0) == static_cast<WPARAM>(SC_CLOSE)) {
    gameinput::sdl::release_for_shutdown();
    end_title("window closed", {});
    return 0;
  }
  // Alt or F10 puts a window into menu mode: the system runs a modal menu
  // loop on the thread that owns the window, which is the title's. The title
  // then stops (no frames, no input) until a key ends the loop, and nothing
  // shows it, since the window has no menu bar; the title aborts itself
  // about half a minute later. A console has no window menu. The mouse still
  // opens it from the title bar.
  if (message == WM_SYSCOMMAND && (wparam & 0xFFF0) == static_cast<WPARAM>(SC_KEYMENU)) return 0;
  // Alt+Enter is the layer's (a console title has no such key): the window
  // the picture is shown in becomes a borderless one over its monitor, or
  // goes back.
  if (alt_enter(hwnd, message, wparam, lparam)) return 0;
  // Mouse and keyboard (`gameinput::mnk`): buttons, the wheel, the cursor.
  if (const std::optional<iptr> handled = window_input(hwnd, message, wparam, lparam)) return *handled;
  // The procedure `hook` stored, called the way the system would.
  const HANDLE title = ::GetPropW(hwnd, kTitleProc);
  if (message == WM_NCDESTROY) ::RemovePropW(hwnd, kTitleProc);
  return ::CallWindowProcW(reinterpret_cast<WNDPROC>(title), hwnd, message, wparam, lparam);
}

// Puts our procedure in front of the title's. The title's procedure is
// stored before ours can run.
void hook(HWND hwnd) {
  if (hwnd == nullptr) return;
  const LONG_PTR title = ::GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
  ::SetPropW(hwnd, kTitleProc, reinterpret_cast<HANDLE>(title));
  ::SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&window_proc));
}

// Whoever comes first (the routines or the deadline) runs `then`; the other
// waits for it, so the process never ends halfway through.
struct Ending {
  std::mutex lock;
  std::function<void()> then;
};

void finish(const std::shared_ptr<Ending>& ending, std::string_view how) {
  const std::lock_guard guard(ending->lock);
  LARP_LOG(Info, "hle", "title: ending", log_arg("how", how));
  if (std::function<void()> then = std::exchange(ending->then, nullptr)) then();
  end();
}

std::wstring current_exe() {
  std::wstring out(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = ::GetModuleFileNameW(nullptr, out.data(), static_cast<DWORD>(out.size()));
    if (n == 0) return {};
    if (n < out.size()) {
      out.resize(n);
      return out;
    }
    out.resize(out.size() * 2);
  }
}

// One argument, quoted as the C runtime's command-line parser reads it.
void append_arg(std::wstring& command, std::wstring_view arg) {
  if (!command.empty()) command += L' ';
  const bool quote = arg.empty() || arg.find_first_of(L" \t") != std::wstring_view::npos;
  if (quote) command += L'"';
  usize backslashes = 0;
  for (const wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
    } else {
      if (c == L'"') command.append(backslashes + 1, L'\\');
      backslashes = 0;
    }
    command += c;
  }
  if (quote) {
    command.append(backslashes, L'\\');
    command += L'"';
  }
}

bool same_name(std::wstring_view a, std::wstring_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    const wchar_t x = a[i] >= L'a' && a[i] <= L'z' ? static_cast<wchar_t>(a[i] - 32) : a[i];
    const wchar_t y = b[i] >= L'a' && b[i] <= L'z' ? static_cast<wchar_t>(b[i] - 32) : b[i];
    if (x != y) return false;
  }
  return true;
}

// Our environment with `name` set to `value`, as a block for the child (ours
// stays as it is).
std::vector<wchar_t> environment_with(std::wstring_view name, std::wstring_view value) {
  std::vector<wchar_t> block;
  if (wchar_t* strings = ::GetEnvironmentStringsW()) {
    for (const wchar_t* s = strings; *s != 0;) {
      const std::wstring_view entry(s);
      // A name may start with `=` (the per-drive current directories).
      const usize eq = entry.find(L'=', 1);
      const bool same = eq != std::wstring_view::npos && same_name(entry.substr(0, eq), name);
      if (!same) block.insert(block.end(), s, s + entry.size() + 1);
      s += entry.size() + 1;
    }
    ::FreeEnvironmentStringsW(strings);
  }
  block.insert(block.end(), name.begin(), name.end());
  block.push_back(L'=');
  block.insert(block.end(), value.begin(), value.end());
  block.push_back(0);
  block.push_back(0);
  return block;
}

// A decimal `usize` as the Rust parses one: an optional `+`, digits, no
// overflow.
std::optional<usize> parse_usize(std::wstring_view text) noexcept {
  if (!text.empty() && text.front() == L'+') text.remove_prefix(1);
  if (text.empty()) return std::nullopt;
  usize value = 0;
  for (const wchar_t c : text) {
    if (c < L'0' || c > L'9') return std::nullopt;
    const usize digit = static_cast<usize>(c - L'0');
    if (value > (~usize{0} - digit) / 10) return std::nullopt;
    value = value * 10 + digit;
  }
  return value;
}

}  // namespace

u32 RegisterAppStateChangeNotification(Routine* routine, void* context, usize* registration) {
  if (routine == nullptr) return kInvalidParameter;
  if (registration == nullptr) return kInvalidParameter;
  static std::atomic<usize> next{1};
  const usize id = next.fetch_add(1, std::memory_order_relaxed);
  {
    const std::lock_guard guard(g_routines_lock);
    g_routines.push_back({id, routine, context});
  }
  *registration = id;
  return 0;
}

void UnregisterAppStateChangeNotification(usize registration) {
  const std::lock_guard guard(g_routines_lock);
  std::erase_if(g_routines, [registration](const Registered& r) { return r.id == registration; });
}

void* CreateWindowExW(u32 ex_style, const wchar_t* cls, const wchar_t* name, u32 style, i32 x, i32 y, i32 width,
                      i32 height, void* parent, void* menu, void* instance, const void* param) {
  const Fitted f = fit(static_cast<HWND>(parent), x, y, width, height);
  // The title's own arguments, forwarded (the size fitted).
  const HWND hwnd =
      ::CreateWindowExW(ex_style, cls, name, style, f.x, f.y, f.width, f.height, static_cast<HWND>(parent),
                        static_cast<HMENU>(menu), static_cast<HINSTANCE>(instance), const_cast<void*>(param));
  hook(hwnd);
  return hwnd;
}

void* CreateWindowExA(u32 ex_style, const char* cls, const char* name, u32 style, i32 x, i32 y, i32 width,
                      i32 height, void* parent, void* menu, void* instance, const void* param) {
  const Fitted f = fit(static_cast<HWND>(parent), x, y, width, height);
  const HWND hwnd =
      ::CreateWindowExA(ex_style, cls, name, style, f.x, f.y, f.width, f.height, static_cast<HWND>(parent),
                        static_cast<HMENU>(menu), static_cast<HINSTANCE>(instance), const_cast<void*>(param));
  hook(hwnd);
  return hwnd;
}

namespace detail {

std::pair<i32, i32> fit_into(const Area& area, i32 width, i32 height) noexcept {
  const i32 aw = area.right - area.left;
  const i32 ah = area.bottom - area.top;
  if (width <= 0 || height <= 0 || aw <= 0 || ah <= 0 || (width <= aw && height <= ah)) return {width, height};
  const double sx = static_cast<double>(aw) / static_cast<double>(width);
  const double sy = static_cast<double>(ah) / static_cast<double>(height);
  const double scale = sx < sy ? sx : sy;
  return {static_cast<i32>(static_cast<double>(width) * scale), static_cast<i32>(static_cast<double>(height) * scale)};
}

}  // namespace detail

void end_title(std::string_view why, std::function<void()> then) {
  static std::atomic<bool> ending_now{false};
  if (ending_now.exchange(true)) return;
  std::vector<Registered> suspend;
  {
    const std::lock_guard guard(g_routines_lock);
    suspend = g_routines;
  }
  LARP_LOG(Info, "hle", "title: suspending", log_arg("routines", suspend.size()), log_arg("why", why));
  auto ending = std::make_shared<Ending>();
  ending->then = std::move(then);
  // Not on the calling thread: titles hand the suspend to their window
  // thread and wait for it inside the routine.
  std::thread([ending, suspend = std::move(suspend)]() {
    ::larp::thread::set_name("larp: title suspend routines");
    placement::title_thread();
    for (const Registered& r : suspend) r.routine(1, r.context);
    finish(ending, "suspended");
  }).detach();
  std::thread([ending]() {
    std::this_thread::sleep_for(kSuspendDeadline);
    finish(ending, "did not finish suspending in time");
  }).detach();
}

void relaunch(std::vector<std::wstring> args) {
  HANDLE me = nullptr;
  // An inheritable duplicate of our own process handle.
  const bool duplicated = ::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentProcess(), ::GetCurrentProcess(), &me,
                                            0, TRUE, DUPLICATE_SAME_ACCESS) != 0;
  const std::wstring exe = current_exe();
  std::wstring command;
  append_arg(command, exe);
  std::wstring shown;
  for (const std::wstring& arg : args) {
    append_arg(command, arg);
    append_arg(shown, arg);
  }
  std::vector<wchar_t> environment;
  if (duplicated) environment = environment_with(kRelaunchedFrom, std::to_wstring(reinterpret_cast<usize>(me)));
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  PROCESS_INFORMATION child{};
  DWORD error = 0;
  bool spawned = false;
  if (exe.empty()) {
    error = ::GetLastError();
  } else {
    spawned = ::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT,
                               duplicated ? environment.data() : nullptr, nullptr, &startup, &child) != 0;
    if (!spawned) error = ::GetLastError();
  }
  const std::string text = utf8(shown);
  if (spawned) {
    LARP_LOG(Info, "hle", "relaunch: started", log_arg("pid", static_cast<u32>(child.dwProcessId)),
             log_arg("args", text));
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  } else {
    LARP_LOG(Warn, "hle", "relaunch: failed, the title just ends", log_arg("e", static_cast<u32>(error)),
             log_arg("args", text));
  }
}

void wait_for_previous() {
  wchar_t text[64];
  const DWORD n = ::GetEnvironmentVariableW(kRelaunchedFrom, text, static_cast<DWORD>(std::size(text)));
  if (n == 0 || n >= std::size(text)) return;
  const std::optional<usize> value = parse_usize(std::wstring_view(text, n));
  if (!value) return;
  // Our own variable, removed before any other thread reads it.
  ::SetEnvironmentVariableW(kRelaunchedFrom, nullptr);
  // The inherited process handle the previous process gave us.
  const HANDLE handle = reinterpret_cast<HANDLE>(*value);
  ::WaitForSingleObject(handle, 30'000);
  ::CloseHandle(handle);
}

HleModule module() {
  static constexpr std::string_view kDlls[] = {
      "api-ms-win-core-psm-appnotify-*",
      "ext-ms-win-rtcore-ntuser-window-*",
  };
  HleModule out;
  out.name = "lifecycle";
  out.dlls = kDlls;
  out.exports = {
      LARP_HLE_EXPORT(RegisterAppStateChangeNotification),
      LARP_HLE_EXPORT(UnregisterAppStateChangeNotification),
      LARP_HLE_EXPORT(CreateWindowExW),
      LARP_HLE_EXPORT(CreateWindowExA),
  };
  return out;
}

}  // namespace larp::hle::lifecycle

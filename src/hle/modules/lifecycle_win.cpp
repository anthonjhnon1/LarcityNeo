// The title's life cycle (port of larp-hle modules/lifecycle.rs); see the
// header.
#include "larp/hle/modules/lifecycle.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/placement.h"

#include <windows.h>

namespace larp::hle::lifecycle {

namespace {

// The constrained-before-quiesced delivery of the console. A desktop host
// does not deliver the constrained notification on a title window close.
detail::Notifications& constrained() {
  static detail::Notifications* n = new detail::Notifications;  // title threads until exit
  return *n;
}
detail::Notifications& routines() {
  static detail::Notifications* n = new detail::Notifications;
  return *n;
}

// How long the console lets suspend routines run before it ends the title.
constexpr std::chrono::seconds kSuspendDeadline{1};

constexpr u32 kInvalidParameter = 87;  // ERROR_INVALID_PARAMETER

// The window procedure each subclassed title window had before ours, by
// window. Kept here and not in a window property (`SetPropW`), which makes a
// global atom and fails with ERROR_NOT_ENOUGH_MEMORY when the session's
// global atom table is full.
struct TitleProcs {
  std::mutex mu;
  std::unordered_map<uptr, LONG_PTR> by_window;
};
TitleProcs& title_procs() {
  static TitleProcs* p = new TitleProcs;
  return *p;
}

std::optional<std::string> environment(const wchar_t* name) {
  wchar_t text[64];
  const DWORD n = ::GetEnvironmentVariableW(name, text, static_cast<DWORD>(std::size(text)));
  if (n >= std::size(text)) return std::string("?");  // longer than any value read here
  if (n == 0 && ::GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
  std::string out;
  for (DWORD i = 0; i < n; ++i) out.push_back(text[i] < 0x80 ? static_cast<char>(text[i]) : '?');
  return out;
}

std::string_view trimmed(std::string_view v) {
  const auto space = [](char c) { return c == ' ' || (c >= 9 && c <= 13); };
  while (!v.empty() && space(v.front())) v.remove_prefix(1);
  while (!v.empty() && space(v.back())) v.remove_suffix(1);
  return v;
}

// ---- the title bar's theme (modules/theme.rs) ----

std::optional<u32> apps_use_light_theme() {
  DWORD value = 0;
  DWORD size = sizeof value;
  const LSTATUS status =
      ::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
  if (status != ERROR_SUCCESS) return std::nullopt;
  return static_cast<u32>(value);
}

void theme_apply(HWND hwnd) {
  std::optional<std::string> setting = environment(L"LARP_DARK_TITLE");
  if (!setting) setting = environment(L"DARNER_DARK_TITLE");
  const std::optional<bool> dark = detail::wants_dark(
      detail::theme_mode(setting ? std::optional<std::string_view>(*setting) : std::nullopt), apps_use_light_theme());
  if (!dark) return;
  using SetAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
  static const SetAttribute set_attribute = []() -> SetAttribute {
    const HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll");
    return dwm ? reinterpret_cast<SetAttribute>(reinterpret_cast<void*>(::GetProcAddress(dwm, "DwmSetWindowAttribute")))
               : nullptr;
  }();
  if (set_attribute == nullptr) return;
  const BOOL value = *dark ? TRUE : FALSE;
  // DWMWA_USE_IMMERSIVE_DARK_MODE (20), or 19 as older systems number it.
  if (set_attribute(hwnd, 20, &value, sizeof value) < 0 && set_attribute(hwnd, 19, &value, sizeof value) < 0) return;
  ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  LARP_LOG(Debug, "hle", "title bar theme applied", log_arg("dark", *dark));
}

// WM_SETTINGCHANGE: the system's colours changed.
void theme_apply_for_setting(HWND hwnd, LPARAM lparam) {
  if (lparam == 0) return;
  const wchar_t* const text = reinterpret_cast<const wchar_t*>(lparam);
  usize len = 0;
  while (len < 64 && text[len] != 0) ++len;
  if (std::wstring_view(text, len) == L"ImmersiveColorSet") theme_apply(hwnd);
}

// Detaches the Windows IME from `hwnd`, so that input methods never show
// candidate boxes or take keys during play. Opt out with `LARP_IME_DETACH=0`.
void detach_ime(HWND hwnd) {
  static const bool enabled = []() {
    const std::optional<std::string> v = environment(L"LARP_IME_DETACH");
    return !(v && trimmed(*v) == "0");
  }();
  if (!enabled || hwnd == nullptr) return;
  using Associate = BOOL(WINAPI*)(HWND, void*, DWORD);
  static const Associate associate = []() -> Associate {
    const HMODULE imm = ::LoadLibraryW(L"imm32.dll");
    return imm ? reinterpret_cast<Associate>(reinterpret_cast<void*>(::GetProcAddress(imm, "ImmAssociateContextEx")))
               : nullptr;
  }();
  // A null context with no flags detaches the IME from this window only.
  if (associate != nullptr) (void)associate(hwnd, nullptr, 0);
}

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
  gameinput::shutdown();
  save_pipeline_cache();
  ::TerminateProcess(::GetCurrentProcess(), 0);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  // A user close (close button, Alt+F4, window or taskbar menu); a console
  // title never sees one, nor a WM_CLOSE from it.
  if (message == WM_SYSCOMMAND && (wparam & 0xFFF0) == static_cast<WPARAM>(SC_CLOSE)) {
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
  if (message == WM_SETTINGCHANGE) theme_apply_for_setting(hwnd, lparam);
  if (message == WM_SETFOCUS) detach_ime(hwnd);
  if (alt_enter(hwnd, message, wparam, lparam)) return 0;
  // Mouse and keyboard (the input modules' handler): buttons, the wheel, the
  // cursor. A handled message answers 0, as the Rust's.
  if (window_input(hwnd, message, wparam, lparam)) return 0;
  LONG_PTR title = 0;
  {
    TitleProcs& procs = title_procs();
    const std::lock_guard guard(procs.mu);
    if (const auto it = procs.by_window.find(reinterpret_cast<uptr>(hwnd)); it != procs.by_window.end()) {
      title = it->second;
      if (message == WM_NCDESTROY) procs.by_window.erase(it);
    }
  }
  // The procedure, or the system's ANSI/Unicode call token, `hook` kept;
  // the default procedure without one, not a call of nothing.
  if (title == 0) return ::DefWindowProcW(hwnd, message, wparam, lparam);
  return ::CallWindowProcW(reinterpret_cast<WNDPROC>(title), hwnd, message, wparam, lparam);
}

// Puts our procedure in front of the title's. The title's procedure is kept
// before ours can run, so every forwarded message reaches it.
void hook(HWND hwnd) {
  if (hwnd == nullptr) return;
  const LONG_PTR ours = reinterpret_cast<LONG_PTR>(&window_proc);
  const LONG_PTR previous = ::GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
  if (previous == 0 || previous == ours) return;
  TitleProcs& procs = title_procs();
  const uptr key = reinterpret_cast<uptr>(hwnd);
  {
    const std::lock_guard guard(procs.mu);
    procs.by_window[key] = previous;
  }
  ::SetLastError(0);
  const LONG_PTR replaced = ::SetWindowLongPtrW(hwnd, GWLP_WNDPROC, ours);
  if (replaced == 0 && ::GetLastError() != 0) {
    const DWORD error = ::GetLastError();
    {
      const std::lock_guard guard(procs.mu);
      procs.by_window.erase(key);
    }
    LARP_LOG(Warn, "hle", "title window: failed to install window procedure; leaving original intact",
             log_arg("hwnd", key), log_arg("error", static_cast<u32>(error)));
    return;
  }
  if (replaced != 0 && replaced != previous && replaced != ours) {
    const std::lock_guard guard(procs.mu);
    procs.by_window[key] = replaced;
  }
  theme_apply(hwnd);
  detach_ime(hwnd);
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
  return routines().add(routine, context, registration);
}

void UnregisterAppStateChangeNotification(usize registration) { routines().remove(registration); }

u32 RegisterAppConstrainedChangeNotification(Routine* routine, void* context, usize* registration) {
  return constrained().add(routine, context, registration);
}

void UnregisterAppConstrainedChangeNotification(usize registration) { constrained().remove(registration); }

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

u32 Notifications::add(Routine* routine, void* context, usize* out) {
  if (routine == nullptr) return kInvalidParameter;
  if (out == nullptr) return kInvalidParameter;
  // One counter for every notification, as the Rust's.
  static std::atomic<usize> next{1};
  const usize id = next.fetch_add(1, std::memory_order_relaxed);
  const std::lock_guard guard(mu_);
  // The title's token is written before the routine can run.
  *out = id;
  entries_.push_back({id, routine, context});
  return 0;
}

void Notifications::remove(usize id) {
  const std::thread::id me = std::this_thread::get_id();
  std::unique_lock lock(mu_);
  std::erase_if(entries_, [id](const Entry& e) { return e.id == id; });
  done_.wait(lock, [&] {
    for (const Running& r : running_)
      if (r.id == id && r.thread != me) return false;
    return true;
  });
}

void Notifications::notify() {
  std::vector<usize> ids;
  {
    const std::lock_guard guard(mu_);
    for (const Entry& e : entries_) ids.push_back(e.id);
  }
  const std::thread::id me = std::this_thread::get_id();
  for (const usize id : ids) {
    Entry entry{};
    {
      const std::lock_guard guard(mu_);
      const auto it = std::find_if(entries_.begin(), entries_.end(), [id](const Entry& e) { return e.id == id; });
      if (it == entries_.end()) continue;
      entry = *it;
      running_.push_back({id, me});
    }
    entry.routine(1, entry.context);
    {
      const std::lock_guard guard(mu_);
      for (usize i = running_.size(); i-- > 0;) {
        if (running_[i].id == id && running_[i].thread == me) {
          running_[i] = running_.back();
          running_.pop_back();
          break;
        }
      }
    }
    done_.notify_all();
  }
}

void constrain_then_suspend(Notifications& constrained, Notifications& suspend) {
  constrained.notify();
  suspend.notify();
}

bool keeps_title_proc(void* hwnd) {
  TitleProcs& procs = title_procs();
  const std::lock_guard guard(procs.mu);
  return procs.by_window.contains(reinterpret_cast<uptr>(hwnd));
}

void hook_window(void* hwnd) { hook(static_cast<HWND>(hwnd)); }

ThemeMode theme_mode(std::optional<std::string_view> text) noexcept {
  if (!text) return ThemeMode::Auto;
  const std::string_view t = trimmed(*text);
  if (t == "1") return ThemeMode::Dark;
  if (t == "0") return ThemeMode::Off;
  return ThemeMode::Auto;
}

std::optional<bool> wants_dark(ThemeMode mode, std::optional<u32> apps_use_light_theme) noexcept {
  switch (mode) {
    case ThemeMode::Off: return std::nullopt;
    case ThemeMode::Dark: return true;
    case ThemeMode::Auto: break;
  }
  return apps_use_light_theme == 0u;
}

}  // namespace detail

namespace {
// Set by the first `end_title`: the title is suspending to end.
std::atomic<bool> g_ending{false};
}  // namespace

bool title_ending() noexcept { return g_ending.load(std::memory_order_acquire); }

void end_title(std::string_view why, std::function<void()> then) {
  if (g_ending.exchange(true, std::memory_order_acq_rel)) return;
  LARP_LOG(Info, "hle", "title: constraining then suspending", log_arg("why", why));
  auto ending = std::make_shared<Ending>();
  ending->then = std::move(then);
  // Not on the calling thread: titles hand the suspend to their window
  // thread and wait for it inside the routine.
  std::thread([ending]() {
    ::larp::thread::set_name("larp: title suspend routines");
    placement::title_thread();
    detail::constrain_then_suspend(constrained(), routines());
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
      LARP_HLE_EXPORT(RegisterAppConstrainedChangeNotification),
      LARP_HLE_EXPORT(UnregisterAppConstrainedChangeNotification),
      LARP_HLE_EXPORT(CreateWindowExW),
      LARP_HLE_EXPORT(CreateWindowExA),
  };
  return out;
}

}  // namespace larp::hle::lifecycle

// The title's life cycle (port of larp-hle modules/lifecycle.rs). A console
// title is never told it is closing: quitting it or launching a new game
// first suspends it (its suspend routines run, and it has a second to save)
// and then ends the process. Closing the title's window does the same here;
// a new launch then starts `larp` again, which waits for this process to be
// gone.
#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/hle/registry.h"

namespace larp::hle::lifecycle {

// A suspend routine.
using Routine = void(u8 quiesced, void* context);

u32 RegisterAppStateChangeNotification(Routine* routine, void* context, usize* registration);
void UnregisterAppStateChangeNotification(usize registration);
// The constrained notification, delivered before the suspend routines when
// the title is ended (a desktop host does not deliver it on a window close).
u32 RegisterAppConstrainedChangeNotification(Routine* routine, void* context, usize* registration);
void UnregisterAppConstrainedChangeNotification(usize registration);

// The title's window: fitted to the host's screen, and our procedure put in
// front of the title's.
void* CreateWindowExW(u32 ex_style, const wchar_t* cls, const wchar_t* name, u32 style, i32 x, i32 y, i32 width,
                      i32 height, void* parent, void* menu, void* instance, const void* param);
// See CreateWindowExW.
void* CreateWindowExA(u32 ex_style, const char* cls, const char* name, u32 style, i32 x, i32 y, i32 width,
                      i32 height, void* parent, void* menu, void* instance, const void* param);

// Suspends the title as the console does when it ends it, runs `then`
// (once, if any), then ends the process. Returns at once; later calls do
// nothing. `why` must outlive the call (a literal).
void end_title(std::string_view why, std::function<void()> then);

// Whether `end_title` has been called: what the title does from then on is
// its suspend before the process ends (its audio engine letting go of the
// output, say), not a fault.
[[nodiscard]] bool title_ending() noexcept;

// Starts `larp` again with `args` (after the title has suspended); the new
// process waits until this one has ended.
void relaunch(std::vector<std::wstring> args);

// In a relaunched `larp`: waits (30 s at most) for the process it replaces
// to be gone, so the two never share the title's files.
void wait_for_previous();

namespace detail {
// A rectangle as `RECT`.
struct Area {
  i32 left, top, right, bottom;
};
// `width` x `height` scaled down to fit `area`, or unchanged if it fits (or
// is `CW_USEDEFAULT`).
[[nodiscard]] std::pair<i32, i32> fit_into(const Area& area, i32 width, i32 height) noexcept;

// The routines of one notification. A routine may unregister any routine
// (its own too) while it runs; unregistering from another thread waits until
// a running call of that routine has returned.
class Notifications {
 public:
  u32 add(Routine* routine, void* context, usize* out);
  void remove(usize id);
  // Calls each routine registered when the call began and still registered
  // when its turn comes, with `quiesced` 1.
  void notify();

 private:
  struct Entry {
    usize id;
    Routine* routine;
    void* context;
  };
  struct Running {
    usize id;
    std::thread::id thread;
  };
  std::mutex mu_;
  std::condition_variable done_;
  std::vector<Entry> entries_;
  std::vector<Running> running_;
};
// Constrained first, then quiesced.
void constrain_then_suspend(Notifications& constrained, Notifications& suspend);

// Whether a window's earlier procedure is kept for `hwnd` (while it is
// subclassed by ours; removed at WM_NCDESTROY).
[[nodiscard]] bool keeps_title_proc(void* hwnd);
// Puts our procedure in front of the window's; a second call does nothing.
void hook_window(void* hwnd);

// The title bar's theme (larp-hle modules/theme.rs). `LARP_DARK_TITLE`:
// unset or `auto` follows the system theme, `1` is always dark, `0` leaves
// the window alone.
enum class ThemeMode : u8 { Auto, Dark, Off };
[[nodiscard]] ThemeMode theme_mode(std::optional<std::string_view> text) noexcept;
// Whether the title bar is made dark; none: left alone.
[[nodiscard]] std::optional<bool> wants_dark(ThemeMode mode, std::optional<u32> apps_use_light_theme) noexcept;
}  // namespace detail

[[nodiscard]] HleModule module();

}  // namespace larp::hle::lifecycle

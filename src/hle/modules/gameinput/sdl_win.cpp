// Port of larp-hle modules/gameinput/sdl.rs.
//
// SDL's video subsystem is not started, so SDL makes no window to show; its
// joystick code makes message-only windows, which no enumeration of windows
// lists.
#include "larp/hle/modules/gameinput/sdl.h"
#include "larp/hle/modules/lifecycle.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <format>
#include <mutex>

#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "larp/core/crc32.h"
#include "larp/core/log.h"

#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>

namespace larp::hle::gameinput::sdl {

namespace {

using Clock = std::chrono::steady_clock;

/// The thread's period. XInput is read at each poll (8 ms); a snapshot is at
/// most this much older than SDL's state when a poll reads it.
constexpr std::chrono::milliseconds kTick{1};
/// How long the hub's start waits for SDL to start before it gives up on it.
constexpr std::chrono::seconds kStartWait{10};
/// SDL runs a rumble for a duration; the title, as XInput, sets a speed that
/// holds until the next. A speed is sent for this long and sent again after
/// kRumbleResend (SDL then only moves its end), so it holds until the title
/// changes it, and ends by itself should this thread stop.
constexpr u32 kRumbleHoldMs = 2000;
constexpr std::chrono::seconds kRumbleResend{1};

// SDL3, declared by hand from SDL 3.4's headers (no SDL headers here).
constexpr u32 kSdlInitGamepad = 0x2000;  // SDL_INIT_GAMEPAD
using Gamepad = void*;                   // SDL_Gamepad*

/// SDL's hints for a process that is not SDL's app, set before it starts
/// (`SDL_hints.h`).
struct Hint {
  const char* name;
  const char* value;
};
constexpr Hint kHints[3] = {
    // SDL would set the system timer to 1 ms for the process: the title's
    // timing would then differ with SDL3.dll there or not.
    {"SDL_TIMER_RESOLUTION", "0"},
    // SDL would turn SIGINT and SIGTERM into a quit event nobody here reads.
    {"SDL_NO_SIGNAL_HANDLERS", "1"},
    // The pads are read whatever window has focus, as XInput reads them;
    // focus is the layer's to judge (the keyboard's).
    {"SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1"},
};

/// The SDL functions used, with their signatures from SDL 3.4's headers.
struct Api {
  int (*get_version)() = nullptr;
  void (*set_main_ready)() = nullptr;
  bool (*set_hint)(const char*, const char*) = nullptr;
  bool (*init)(u32) = nullptr;
  void (*quit)() = nullptr;
  const char* (*get_error)() = nullptr;
  void (*sdl_free)(void*) = nullptr;
  void (*set_joystick_events_enabled)(bool) = nullptr;
  void (*set_gamepad_events_enabled)(bool) = nullptr;
  void (*update_gamepads)() = nullptr;
  u32* (*get_gamepads)(int*) = nullptr;
  Gamepad (*open_gamepad)(u32) = nullptr;
  void (*close_gamepad)(Gamepad) = nullptr;
  bool (*gamepad_connected)(Gamepad) = nullptr;
  const char* (*get_gamepad_name)(Gamepad) = nullptr;
  bool (*get_gamepad_button)(Gamepad, int) = nullptr;
  i16 (*get_gamepad_axis)(Gamepad, int) = nullptr;
  bool (*rumble_gamepad)(Gamepad, u16, u16, u32) = nullptr;
  bool (*rumble_gamepad_triggers)(Gamepad, u16, u16, u32) = nullptr;
  const char* (*get_gamepad_path)(Gamepad) = nullptr;
  u16 (*get_gamepad_vendor)(Gamepad) = nullptr;
  u16 (*get_gamepad_product)(Gamepad) = nullptr;

  /// SDL's message for the last error on this thread.
  [[nodiscard]] std::string error() const;
  /// The pads SDL lists now, in the order they connected; nullopt when SDL
  /// fails to say.
  [[nodiscard]] std::optional<std::vector<u32>> gamepads() const;
};

/// A C string of SDL's, or "" for none.
std::string text(const char* s) { return s == nullptr ? std::string() : std::string(s); }

std::string Api::error() const { return text(get_error()); }

std::optional<std::vector<u32>> Api::gamepads() const {
  int count = 0;
  u32* list = get_gamepads(&count);
  if (list == nullptr) return std::nullopt;
  // SDL's array of `count` ids, freed with SDL_free.
  std::vector<u32> ids(list, list + (count > 0 ? count : 0));
  sdl_free(list);
  return ids;
}

template <class F>
bool find(HMODULE module, const char* name, F*& out) {
  out = reinterpret_cast<F*>(GetProcAddress(module, name));
  return out != nullptr;
}

/// The executable's folder.
std::optional<Path> exe_folder(DWORD& error) {
  std::wstring buffer(260, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (n == 0) {
      error = GetLastError();
      return std::nullopt;
    }
    if (n < buffer.size()) {
      buffer.resize(n);
      return Path(buffer).parent_path();
    }
    buffer.resize(buffer.size() * 2);
  }
}

/// `SDL3.dll` from `LARP_SDL_PATH`'s folder or the executable's, and its path.
std::expected<std::pair<Api, Path>, std::string> load() {
  Path folder;
  if (auto named = env_path(L"LARP_SDL_PATH")) {
    folder = std::move(*named);
  } else {
    DWORD error = 0;
    auto beside = exe_folder(error);
    if (!beside) {
      return std::unexpected(
          std::format("no SDL3.dll: the executable's folder is not known (os error {})", error));
    }
    folder = std::move(*beside);
  }
  const Path path = folder / L"SDL3.dll";
  const HMODULE module = LoadLibraryW(path.c_str());
  if (module == nullptr) {
    const DWORD error = GetLastError();
    return std::unexpected(std::format("SDL3.dll not loaded from {} (os error {}; LARP_SDL_PATH names its folder)",
                                       path_text(path), error));
  }
  Api api;
  const char* missing = nullptr;
#define LARP_SDL_BIND(field, name) \
  if (missing == nullptr && !find(module, name, api.field)) missing = name
  LARP_SDL_BIND(get_version, "SDL_GetVersion");
  LARP_SDL_BIND(set_main_ready, "SDL_SetMainReady");
  LARP_SDL_BIND(set_hint, "SDL_SetHint");
  LARP_SDL_BIND(init, "SDL_Init");
  LARP_SDL_BIND(quit, "SDL_Quit");
  LARP_SDL_BIND(get_error, "SDL_GetError");
  LARP_SDL_BIND(sdl_free, "SDL_free");
  LARP_SDL_BIND(set_joystick_events_enabled, "SDL_SetJoystickEventsEnabled");
  LARP_SDL_BIND(set_gamepad_events_enabled, "SDL_SetGamepadEventsEnabled");
  LARP_SDL_BIND(update_gamepads, "SDL_UpdateGamepads");
  LARP_SDL_BIND(get_gamepads, "SDL_GetGamepads");
  LARP_SDL_BIND(open_gamepad, "SDL_OpenGamepad");
  LARP_SDL_BIND(close_gamepad, "SDL_CloseGamepad");
  LARP_SDL_BIND(gamepad_connected, "SDL_GamepadConnected");
  LARP_SDL_BIND(get_gamepad_name, "SDL_GetGamepadName");
  LARP_SDL_BIND(get_gamepad_button, "SDL_GetGamepadButton");
  LARP_SDL_BIND(get_gamepad_axis, "SDL_GetGamepadAxis");
  LARP_SDL_BIND(rumble_gamepad, "SDL_RumbleGamepad");
#undef LARP_SDL_BIND
  find(module, "SDL_RumbleGamepadTriggers", api.rumble_gamepad_triggers);
  find(module, "SDL_GetGamepadPath", api.get_gamepad_path);
  find(module, "SDL_GetGamepadVendor", api.get_gamepad_vendor);
  find(module, "SDL_GetGamepadProduct", api.get_gamepad_product);
  if (missing != nullptr) return std::unexpected(std::format("{} has no {}", path_text(path), missing));
  return std::pair<Api, Path>{api, path};
}

/// A slot's pad as the poll reads it.
struct Snapshot {
  PadState state;
  /// What is down, in Packets' layout.
  u32 down = 0;
  /// The changes of the slot's state the thread has seen.
  u32 changes = 0;
};

using Speeds = std::pair<u16, u16>;

/// What the suspend routine needs to write a report to a pad's HID handle.
struct HidTarget {
  HANDLE handle = INVALID_HANDLE_VALUE;
  u16 output_length = 0;
  bool bluetooth = false;
};

/// Between the thread and the source.
struct Shared {
  std::atomic<bool> stopping{false};
  std::atomic<bool> close_release_sent{false};
  /// Serializes the HID reports of the thread and of the suspend routine.
  std::recursive_mutex hid_mutex;
  std::array<std::optional<HidTarget>, PADS> hid_targets{};
  std::mutex stopped_mutex;
  std::condition_variable stopped_cv;
  bool stopped = false;
  std::mutex pads_mutex;
  std::array<std::optional<Snapshot>, PADS> pads{};
  /// The motor speeds the title asked for last per slot (low, high) that the
  /// thread has not sent yet.
  std::mutex rumble_mutex;
  std::array<std::optional<Speeds>, PADS> rumble{};
  std::array<std::optional<Speeds>, PADS> triggers{};
};

std::mutex g_close_shared_mutex;
std::shared_ptr<Shared> g_close_shared;

void release_targets(Shared& shared, std::string_view reason);

/// The source: SDL's pads, the keyboard as with XInput.
class Sdl final : public Source {
 public:
  explicit Sdl(std::shared_ptr<Shared> shared) noexcept : shared_(std::move(shared)) {}

  std::optional<PadState> pad(usize slot) override {
    std::optional<Snapshot> snapshot;
    {
      std::lock_guard lock(shared_->pads_mutex);
      snapshot = shared_->pads[slot];
    }
    if (!snapshot) {
      packets_.gone(slot);
      return std::nullopt;
    }
    packets_.read(slot, snapshot->changes, snapshot->down, snapshot->state);
    return snapshot->state;
  }

  std::vector<KeyState> keys() override { return host::keys(); }

  /// Leaves the speeds for the thread, which owns SDL.
  Rumbler rumbler() const override {
    return [shared = shared_](usize slot, u16 low, u16 high, u16 left_trigger, u16 right_trigger) {
      std::lock_guard lock(shared->rumble_mutex);
      shared->rumble[slot] = Speeds{low, high};
      shared->triggers[slot] = Speeds{left_trigger, right_trigger};
    };
  }

 private:
  std::shared_ptr<Shared> shared_;
  Packets packets_;
};

/// The start's answer, handed over as an unbuffered channel does: a thread
/// that starts after the wait gave up finds no one to tell, and stops SDL.
struct Started {
  std::mutex mutex;
  std::condition_variable cv;
  std::optional<std::expected<std::string, std::string>> result;
  bool abandoned = false;

  bool send(std::expected<std::string, std::string> r) {
    std::lock_guard lock(mutex);
    if (abandoned) return false;
    result = std::move(r);
    cv.notify_all();
    return true;
  }
};

/// SDL loaded, its hints set and its gamepads started.
std::expected<std::pair<Api, std::string>, std::string> start_sdl() {
  auto loaded = load();
  if (!loaded) return std::unexpected(loaded.error());
  const Api& api = loaded->first;
  // SDL_Init refuses a process whose entry point is not SDL's without it.
  api.set_main_ready();
  for (const Hint& hint : kHints) api.set_hint(hint.name, hint.value);
  if (!api.init(kSdlInitGamepad)) {
    const std::string why = api.error();
    api.quit();
    return std::unexpected(std::format("SDL's gamepads did not start: {}", why));
  }
  // Nothing reads SDL's events here: the state is read from the pads.
  api.set_joystick_events_enabled(false);
  api.set_gamepad_events_enabled(false);
  const int version = api.get_version();
  std::string what = std::format("SDL {}.{}.{} ({})", version / 1000000, version / 1000 % 1000, version % 1000,
                                 path_text(loaded->second));
  return std::pair<Api, std::string>{api, std::move(what)};
}

Raw read_raw(const Api& api, Gamepad gamepad) {
  Raw raw;
  for (const SdlButton& b : BUTTONS) {
    if (api.get_gamepad_button(gamepad, b.button)) raw.buttons |= b.bit;
  }
  for (usize axis = 0; axis < AXES; ++axis) raw.axes[axis] = api.get_gamepad_axis(gamepad, static_cast<int>(axis));
  return raw;
}

Snapshot snapshot_of(const Raw& raw, u32 changes) {
  Snapshot s;
  s.state = raw.state();
  s.down = raw.down();
  s.changes = changes;
  return s;
}

using Trigger = std::array<u8, 11>;

struct Triggers {
  Trigger left{};
  Trigger right{};

  friend constexpr bool operator==(const Triggers&, const Triggers&) = default;
};

constexpr Trigger kEffectOff{0x05};

constexpr Trigger zone_effect(u8 mode, u8 force, u8 frequency) {
  Trigger effect{};
  effect[0] = mode;
  effect[1] = 0xFF;
  effect[2] = 0x03;
  u32 bits = 0;
  for (usize zone = 0; zone < 10; ++zone) bits |= static_cast<u32>(force) << (3 * zone);
  effect[3] = static_cast<u8>(bits & 0xFF);
  effect[4] = static_cast<u8>((bits >> 8) & 0xFF);
  effect[5] = static_cast<u8>((bits >> 16) & 0xFF);
  effect[6] = static_cast<u8>((bits >> 24) & 0xFF);
  effect[9] = frequency;
  return effect;
}

Trigger vibration(u16 level) {
  if (level == 0) return Trigger{};
  const float clamped = static_cast<float>(level) / 65535.0f;
  const u8 force = static_cast<u8>(std::lround(clamped * 7.0f));
  if (force == 0) return Trigger{};
  return zone_effect(0x26, force, static_cast<u8>(std::lround(28.0f + clamped * 52.0f)));
}

Triggers resolve(const Triggers& sent, const Triggers& wanted) {
  const auto one = [](const Trigger& prev, const Trigger& next) -> Trigger {
    if (next[0] != 0) return next;
    if (prev[0] != 0 && prev[0] != 0x05) return kEffectOff;
    return Trigger{};
  };
  return Triggers{one(sent.left, wanted.left), one(sent.right, wanted.right)};
}

constexpr u16 kSony = 0x054C;
constexpr u16 kDualSense = 0x0CE6;
constexpr u16 kDualSenseEdge = 0x0DF2;

struct Hid {
  HANDLE handle = INVALID_HANDLE_VALUE;
  u16 output_length = 0;
  bool bluetooth = false;
  Triggers sent;
  std::optional<std::array<u8, 3>> sent_lightbar;
};

std::optional<Hid> open_hid(const Api& api, Gamepad gamepad) {
  if (api.get_gamepad_path == nullptr || api.get_gamepad_vendor == nullptr || api.get_gamepad_product == nullptr) {
    return std::nullopt;
  }
  if (api.get_gamepad_vendor(gamepad) != kSony) return std::nullopt;
  const u16 product = api.get_gamepad_product(gamepad);
  if (product != kDualSense && product != kDualSenseEdge) return std::nullopt;
  const char* path = api.get_gamepad_path(gamepad);
  if (path == nullptr || *path == '\0') return std::nullopt;
  const int wide = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
  if (wide <= 0) return std::nullopt;
  std::wstring name(static_cast<usize>(wide), L'\0');
  if (MultiByteToWideChar(CP_UTF8, 0, path, -1, name.data(), wide) <= 0) return std::nullopt;
  const HANDLE handle = CreateFileW(name.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
  PHIDP_PREPARSED_DATA preparsed = nullptr;
  if (HidD_GetPreparsedData(handle, &preparsed) == 0) {
    CloseHandle(handle);
    return std::nullopt;
  }
  HIDP_CAPS caps{};
  const NTSTATUS status = HidP_GetCaps(preparsed, &caps);
  HidD_FreePreparsedData(preparsed);
  if (status != HIDP_STATUS_SUCCESS || caps.OutputReportByteLength == 0) {
    CloseHandle(handle);
    return std::nullopt;
  }
  Hid hid;
  hid.handle = handle;
  hid.output_length = caps.OutputReportByteLength;
  hid.bluetooth = caps.InputReportByteLength > 64 || std::string_view(path).find("00001124") != std::string_view::npos;
  return hid;
}

std::vector<u8> report(const Hid& hid, u16 low, u16 high, const Triggers& triggers,
                      const std::optional<std::array<u8, 3>>& lightbar) {
  const usize common = hid.bluetooth ? 3 : 1;
  std::vector<u8> bytes(std::max<usize>(hid.output_length, hid.bluetooth ? 78 : 48), 0);
  if (hid.bluetooth) {
    bytes[0] = 0x31;
    bytes[1] = 0x00;
    bytes[2] = 0x10;
  } else {
    bytes[0] = 0x02;
  }
  bytes[common] = 0x03;
  if (triggers.right[0] != 0) {
    bytes[common] |= 0x04;
    for (usize i = 0; i < 11; ++i) bytes[common + 10 + i] = triggers.right[i];
  }
  if (triggers.left[0] != 0) {
    bytes[common] |= 0x08;
    for (usize i = 0; i < 11; ++i) bytes[common + 21 + i] = triggers.left[i];
  }
  bytes[common + 2] = static_cast<u8>(high >> 8);
  bytes[common + 3] = static_cast<u8>(low >> 8);
  if (lightbar) {
    bytes[common + 1] |= 0x04;
    bytes[common + 38] |= 0x02;
    bytes[common + 41] = 0x02;
    bytes[common + 44] = (*lightbar)[0];
    bytes[common + 45] = (*lightbar)[1];
    bytes[common + 46] = (*lightbar)[2];
  }
  if (hid.bluetooth) {
    const u8 header = 0xA2;
    const u32 crc = crc32(crc32(0, std::span<const u8>(&header, 1)), std::span<const u8>(bytes.data(), 74));
    bytes[74] = static_cast<u8>(crc & 0xFF);
    bytes[75] = static_cast<u8>((crc >> 8) & 0xFF);
    bytes[76] = static_cast<u8>((crc >> 16) & 0xFF);
    bytes[77] = static_cast<u8>((crc >> 24) & 0xFF);
  }
  return bytes;
}

void release_targets(Shared& shared, std::string_view reason) {
  std::lock_guard lock(shared.hid_mutex);
  Triggers off;
  off.left = kEffectOff;
  off.right = kEffectOff;
  const std::optional<std::array<u8, 3>> lightbar{std::array<u8, 3>{0, 0, 0x40}};
  bool released = false;
  for (usize slot = 0; slot < PADS; ++slot) {
    if (!shared.hid_targets[slot]) continue;
    const HidTarget target = *shared.hid_targets[slot];
    Hid hid;
    hid.output_length = target.output_length;
    hid.bluetooth = target.bluetooth;
    const std::vector<u8> bytes = report(hid, 0, 0, off, lightbar);
    DWORD written = 0;
    const BOOL sent = WriteFile(target.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    if (sent != 0 && written == static_cast<DWORD>(bytes.size())) {
      LARP_LOG(Info, "gameinput", "host pads: DualSense reset report sent", log_arg("slot", slot),
               log_arg("reason", reason));
      released = true;
    } else {
      LARP_LOG(Warn, "gameinput", "host pads: could not send DualSense reset report", log_arg("slot", slot),
               log_arg("reason", reason), log_arg("why", GetLastError()));
    }
  }
  if (!released) LARP_LOG(Warn, "gameinput", "host pads: no DualSense HID target to reset", log_arg("reason", reason));
}

/// A pad SDL opened, in a slot.
struct Pad {
  u32 id = 0;
  Gamepad gamepad = nullptr;
  std::string name;
  Raw raw;
  /// The speeds being held, and when they were last sent.
  std::optional<std::pair<Speeds, Clock::time_point>> rumble;
  std::optional<std::pair<Speeds, Clock::time_point>> triggers;
  std::optional<Hid> hid;
};

void close_hid(Shared& shared, Pad& pad) {
  if (!pad.hid) return;
  std::lock_guard lock(shared.hid_mutex);
  CloseHandle(pad.hid->handle);
  pad.hid.reset();
}

/// The messages of this thread's windows: any window SDL made on it gets
/// them here, as an app's event loop would give them.
void pump() {
  MSG message{};
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
}

/// What the thread keeps across ticks.
struct Thread {
  Api api;
  Shared* shared = nullptr;
  std::array<std::optional<Pad>, PADS> pads{};
  /// Per slot, the changes of its state seen, a pad coming counting as one:
  /// it only rises, whichever pad is in the slot.
  std::array<u32, PADS> changes{};
  /// Pads SDL did not open, not tried again while it lists them.
  std::vector<u32> refused;
  /// SDL refused a rumble (said once).
  bool rumble_refused = false;
  bool trigger_refused = false;
  bool hid_refused = false;

  /// Tells the suspend routine which handle to write the release report to.
  void publish(usize slot, const Pad& pad) {
    std::lock_guard lock(shared->hid_mutex);
    if (pad.hid) {
      shared->hid_targets[slot] = HidTarget{pad.hid->handle, pad.hid->output_length, pad.hid->bluetooth};
    } else {
      shared->hid_targets[slot].reset();
    }
  }

  void tick() {
    pump();
    api.update_gamepads();
    plug();
    read();
    rumble();
  }

  /// Closes the pads that went, opens those that came.
  void plug() {
    const auto listed = api.gamepads();
    if (!listed) return;
    const auto lists = [&](u32 id) {
      for (const u32 other : *listed) {
        if (other == id) return true;
      }
      return false;
    };
    for (usize slot = 0; slot < PADS; ++slot) {
      if (!pads[slot]) continue;
      Pad& pad = *pads[slot];
      if (lists(pad.id) && api.gamepad_connected(pad.gamepad)) continue;
      LARP_LOG(Info, "gameinput", "host pads: disconnected", log_arg("slot", slot), log_arg("name", pad.name));
      close_hid(*shared, pad);
      publish(slot, pad);
      api.close_gamepad(pad.gamepad);
      pads[slot].reset();
      std::lock_guard lock(shared->pads_mutex);
      shared->pads[slot].reset();
    }
    std::erase_if(refused, [&](u32 id) { return !lists(id); });
    for (const u32 id : *listed) {
      bool known = false;
      for (const u32 r : refused) known = known || r == id;
      for (const auto& p : pads) known = known || (p && p->id == id);
      if (known) continue;
      usize slot = PADS;
      for (usize i = 0; i < PADS; ++i) {
        if (!pads[i]) {
          slot = i;
          break;
        }
      }
      if (slot == PADS) return;
      const Gamepad gamepad = api.open_gamepad(id);
      if (gamepad == nullptr) {
        const std::string why = api.error();
        LARP_LOG(Warn, "gameinput", "host pads: SDL did not open a pad, it is left out", log_arg("id", id),
                 log_arg("why", why));
        refused.push_back(id);
        continue;
      }
      Pad pad;
      pad.id = id;
      pad.gamepad = gamepad;
      pad.name = text(api.get_gamepad_name(gamepad));
      LARP_LOG(Info, "gameinput", "host pads: connected", log_arg("slot", slot), log_arg("name", pad.name));
      pad.raw = read_raw(api, gamepad);
      pad.hid = open_hid(api, gamepad);
      if (pad.hid) {
        LARP_LOG(Info, "gameinput", "host pads: DualSense HID opened", log_arg("slot", slot),
                 log_arg("bluetooth", pad.hid->bluetooth));
      } else if (pad.name.find("DualSense") != std::string::npos) {
        LARP_LOG(Warn, "gameinput", "host pads: DualSense HID output unavailable; adaptive effects cannot be sent",
                 log_arg("slot", slot));
      }
      const Raw raw = pad.raw;
      pads[slot] = std::move(pad);
      publish(slot, *pads[slot]);
      changes[slot] += 1;
      std::lock_guard lock(shared->pads_mutex);
      shared->pads[slot] = snapshot_of(raw, changes[slot]);
    }
  }

  /// The open pads' states into the snapshot.
  void read() {
    std::array<std::optional<Snapshot>, PADS> changed{};
    bool any = false;
    for (usize slot = 0; slot < PADS; ++slot) {
      if (!pads[slot]) continue;
      Pad& pad = *pads[slot];
      const Raw raw = read_raw(api, pad.gamepad);
      if (raw != pad.raw) {
        pad.raw = raw;
        changes[slot] += 1;
        changed[slot] = snapshot_of(raw, changes[slot]);
        any = true;
      }
    }
    if (any) {
      std::lock_guard lock(shared->pads_mutex);
      for (usize slot = 0; slot < PADS; ++slot) {
        if (changed[slot]) shared->pads[slot] = changed[slot];
      }
    }
  }

  /// Sends the speeds the title asked for, and again those held (a request
  /// for an empty slot is dropped, as XInput's fails); 0, 0 stops.
  void rumble() {
    std::array<std::optional<Speeds>, PADS> asked{};
    std::array<std::optional<Speeds>, PADS> asked_triggers{};
    {
      std::lock_guard lock(shared->rumble_mutex);
      asked = shared->rumble;
      asked_triggers = shared->triggers;
      shared->rumble = {};
      shared->triggers = {};
    }
    for (usize slot = 0; slot < PADS; ++slot) {
      if (!pads[slot]) continue;
      Pad& pad = *pads[slot];
      std::optional<Speeds> speeds = asked[slot];
      if (!speeds && pad.rumble && Clock::now() - pad.rumble->second >= kRumbleResend) speeds = pad.rumble->first;
      std::optional<Speeds> triggers = asked_triggers[slot];
      if (!triggers && pad.triggers && Clock::now() - pad.triggers->second >= kRumbleResend) {
        triggers = pad.triggers->first;
      }
      if (pad.hid && hid_write(slot, pad, speeds, triggers)) {
        if (speeds) {
          if (speeds->first == 0 && speeds->second == 0) {
            pad.rumble.reset();
          } else {
            pad.rumble = std::pair<Speeds, Clock::time_point>{*speeds, Clock::now()};
          }
        }
        if (triggers) {
          if (triggers->first == 0 && triggers->second == 0) {
            pad.triggers.reset();
          } else {
            pad.triggers = std::pair<Speeds, Clock::time_point>{*triggers, Clock::now()};
          }
        }
        continue;
      }
      if (speeds) {
        const bool stop = speeds->first == 0 && speeds->second == 0;
        const bool sent = api.rumble_gamepad(pad.gamepad, speeds->first, speeds->second, stop ? 0 : kRumbleHoldMs);
        if (!sent && !rumble_refused) {
          rumble_refused = true;
          const std::string why = api.error();
          LARP_LOG(Warn, "gameinput", "host pads: SDL refused a rumble, the pad stays still", log_arg("slot", slot),
                   log_arg("why", why));
        }
        if (stop) {
          pad.rumble.reset();
        } else {
          pad.rumble = std::pair<Speeds, Clock::time_point>{*speeds, Clock::now()};
        }
      }
      if (api.rumble_gamepad_triggers == nullptr) continue;
      if (!triggers) continue;
      const bool stop = triggers->first == 0 && triggers->second == 0;
      const bool sent =
          api.rumble_gamepad_triggers(pad.gamepad, triggers->first, triggers->second, stop ? 0 : kRumbleHoldMs);
      if (!sent && !trigger_refused) {
        trigger_refused = true;
        const std::string why = api.error();
        LARP_LOG(Warn, "gameinput", "host pads: SDL refused a trigger rumble, the pad stays still",
                 log_arg("slot", slot), log_arg("why", why));
      }
      if (stop) {
        pad.triggers.reset();
      } else {
        pad.triggers = std::pair<Speeds, Clock::time_point>{*triggers, Clock::now()};
      }
    }
  }

  bool hid_write(usize slot, Pad& pad, const std::optional<Speeds>& speeds, const std::optional<Speeds>& triggers) {
    std::lock_guard lock(shared->hid_mutex);
    Hid& hid = *pad.hid;
    const TriggerEffects built = adaptive_triggers();
    Triggers wanted;
    if (pad.triggers) {
      wanted.left = vibration(pad.triggers->first.first);
      wanted.right = vibration(pad.triggers->first.second);
    }
    if (triggers) {
      wanted.left = vibration(triggers->first);
      wanted.right = vibration(triggers->second);
    }
    if (built.left[0] != 0) wanted.left = built.left;
    if (built.right[0] != 0) wanted.right = built.right;
    const Triggers next = resolve(hid.sent, wanted);
    const auto lightbar = built.lightbar ? built.lightbar : hid.sent_lightbar;
    if (!speeds && next == hid.sent && lightbar == hid.sent_lightbar) return true;
    const u16 low = speeds ? speeds->first : (pad.rumble ? pad.rumble->first.first : 0);
    const u16 high = speeds ? speeds->second : (pad.rumble ? pad.rumble->first.second : 0);
    const std::vector<u8> bytes = report(hid, low, high, next, lightbar);
    DWORD written = 0;
    if (WriteFile(hid.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) == 0 ||
        written != static_cast<DWORD>(bytes.size())) {
      const DWORD error = GetLastError();
      if (!hid_refused) {
        hid_refused = true;
        LARP_LOG(Warn, "gameinput", "host pads: a DualSense took no HID report, SDL drives it", log_arg("slot", slot),
                 log_arg("why", error));
      }
      close_hid(*shared, pad);
      publish(slot, pad);
      return false;
    }
    hid.sent = next;
    hid.sent_lightbar = lightbar;
    return true;
  }

  void release(usize slot, Pad& pad) {
    std::lock_guard lock(shared->hid_mutex);
    Hid& hid = *pad.hid;
    const Triggers next = resolve(hid.sent, Triggers{});
    const std::optional<std::array<u8, 3>> lightbar{std::array<u8, 3>{0, 0, 0x40}};
    const std::vector<u8> bytes = report(hid, 0, 0, next, lightbar);
    DWORD written = 0;
    const BOOL sent = WriteFile(hid.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    if (sent != 0 && written == static_cast<DWORD>(bytes.size())) {
      LARP_LOG(Info, "gameinput", "host pads: DualSense effects released at shutdown");
    } else {
      LARP_LOG(Warn, "gameinput", "host pads: could not release DualSense effects at shutdown",
               log_arg("why", GetLastError()));
    }
    close_hid(*shared, pad);
    publish(slot, pad);
  }

  /// Closes the pads and stops SDL.
  void stop() {
    for (usize slot = 0; slot < PADS; ++slot) {
      if (pads[slot]) {
        if (pads[slot]->hid) {
          bool expected = false;
          if (shared->close_release_sent.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            release(slot, *pads[slot]);
          } else {
            close_hid(*shared, *pads[slot]);
            publish(slot, *pads[slot]);
          }
        }
        api.close_gamepad(pads[slot]->gamepad);
      }
      pads[slot].reset();
    }
    api.quit();
  }
};

void suspend(u8 quiesced, void* context) {
  if (quiesced == 0 || context == nullptr) return;
  auto& shared = *static_cast<Shared*>(context);
  shared.stopping.store(true, std::memory_order_release);
  bool expected = false;
  if (shared.close_release_sent.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    release_targets(shared, "title suspension");
  }
}

/// The thread that owns SDL: starts it, tells `ready` how it went, then
/// ticks for as long as the process runs.
void run(const std::shared_ptr<Started>& ready, const std::shared_ptr<Shared>& shared) {
  auto started = start_sdl();
  if (!started) {
    ready->send(std::unexpected(started.error()));
    return;
  }
  Thread thread_state;
  thread_state.api = started->first;
  thread_state.shared = shared.get();
  // The first poll sees the pads there are.
  thread_state.tick();
  if (!ready->send(std::expected<std::string, std::string>(std::move(started->second)))) {
    thread_state.stop();
    return;
  }
  {
    const std::lock_guard lock(g_close_shared_mutex);
    g_close_shared = shared;
  }
  while (!shared->stopping.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(kTick);
    if (!shared->stopping.load(std::memory_order_acquire)) thread_state.tick();
  }
  thread_state.stop();
  {
    const std::lock_guard lock(g_close_shared_mutex);
    if (g_close_shared == shared) g_close_shared.reset();
  }
  {
    std::lock_guard lock(shared->stopped_mutex);
    shared->stopped = true;
  }
  shared->stopped_cv.notify_all();
}

}  // namespace

void release_for_shutdown() {
  std::shared_ptr<Shared> shared;
  {
    const std::lock_guard lock(g_close_shared_mutex);
    shared = g_close_shared;
  }
  if (!shared) {
    LARP_LOG(Warn, "gameinput", "host pads: no DualSense state available for shutdown reset");
    return;
  }
  shared->stopping.store(true, std::memory_order_release);
  bool expected = false;
  if (shared->close_release_sent.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    release_targets(*shared, "before title shutdown");
  }
}

PadState Raw::state() const noexcept {
  const auto stick = [](float v) {
    const float f = v / 32767.0f;
    return f < -1.0f ? -1.0f : (f > 1.0f ? 1.0f : f);
  };
  const auto trigger = [](float v) {
    const float f = v / 32767.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
  };
  const auto axis = [&](usize i) { return static_cast<float>(axes[i]); };
  PadState out;
  out.buttons = buttons;
  out.left_trigger = trigger(axis(4));
  out.right_trigger = trigger(axis(5));
  out.left_x = stick(axis(0));
  out.left_y = stick(-axis(1));
  out.right_x = stick(axis(2));
  out.right_y = stick(-axis(3));
  return out;
}

u32 Raw::down() const noexcept {
  return static_cast<u32>(host::xinput_buttons(buttons)) | (static_cast<u32>(axes[4] >= TRIGGER_DOWN) << 16) |
         (static_cast<u32>(axes[5] >= TRIGGER_DOWN) << 17);
}

std::expected<std::unique_ptr<Source>, std::string> start() {
  auto shared = std::make_shared<Shared>();
  auto ready = std::make_shared<Started>();
  std::thread([ready, shared] {
    thread::set_name("gameinput: sdl");
    run(ready, shared);
  }).detach();
  std::unique_lock lock(ready->mutex);
  if (!ready->cv.wait_for(lock, kStartWait, [&] { return ready->result.has_value(); })) {
    ready->abandoned = true;
    return std::unexpected(std::format("SDL's gamepads did not start within {} s", kStartWait.count()));
  }
  if (!*ready->result) return std::unexpected(ready->result->error());
  const std::string what = **ready->result;
  lock.unlock();
  usize registration = 0;
  const u32 status = lifecycle::RegisterAppStateChangeNotification(&suspend, shared.get(), &registration);
  if (status != 0) {
    LARP_LOG(Warn, "gameinput", "host pads: could not register the DualSense suspend routine",
             log_arg("status", status));
  }
  LARP_LOG(Info, "gameinput", "host pads: from SDL", log_arg("source", what));
  return std::unique_ptr<Source>(std::make_unique<Sdl>(std::move(shared)));
}

}  // namespace larp::hle::gameinput::sdl

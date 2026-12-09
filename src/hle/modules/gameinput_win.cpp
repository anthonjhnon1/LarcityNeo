// Port of larp-hle modules/gameinput.rs (with its inner `mod host`).
#include "larp/hle/modules/gameinput.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <thread>

#include "larp/core/log.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/host.h"
#include "larp/hle/modules/gameinput/mnk.h"
#include "larp/hle/modules/gameinput/script.h"
#include "larp/hle/modules/gameinput/sdl.h"
#include "larp/hle/modules/gameinput/stats.h"
#include "larp/hle/modules/placement.h"
#include "larp/hle/modules/xasync.h"
#include "larp/hle/pending.h"
#include "larp/hle/runtime.h"

#include <windows.h>

namespace larp::hle::gameinput {

std::atomic<bool> HOST_PAD_USED{false};
std::array<std::atomic<u64>, PADS> HOST_PACKETS{};
std::array<std::atomic<u64>, PADS> HOST_PACKET_STEPS{};

namespace {

using Clock = std::chrono::steady_clock;

Duration since(Instant from) noexcept { return std::chrono::duration_cast<Duration>(Clock::now() - from); }

constexpr Hresult kNoInterface = static_cast<Hresult>(0x80004002u);

/// Input kinds (bits) our devices have.
constexpr u32 kKeyboardKind = 0x10;
constexpr u32 kGamepadKind = 0x40000;
/// Device status of a connected device: connected, input enabled.
constexpr u32 kStatusConnected = 0x3;
constexpr u32 kAsyncEnumeration = 1;

/// Readings kept per device for next/previous lookups.
constexpr usize kHistory = 32;
constexpr std::chrono::milliseconds kPoll{8};

bool has_key(std::span<const KeyState> keys, u8 vk) noexcept {
  for (const KeyState& k : keys) {
    if (k.virtual_key == vk) return true;
  }
  return false;
}

float larger(float a, float b) noexcept { return a > b ? a : b; }

}  // namespace

u64 now() noexcept {
  static const Instant start = Clock::now();
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

bool f10_open() noexcept { return mnk::MENU_OPEN.load(std::memory_order_relaxed); }

void Packets::read(usize slot, u32 packet_now, u32 down_now, const PadState& pad) {
  const u32 steps = packet[slot] ? packet_now - *packet[slot] : 0;
  if (!packet[slot] || *packet[slot] != packet_now) {
    packet[slot] = packet_now;
    HOST_PACKETS[slot].fetch_add(1, std::memory_order_relaxed);
    HOST_PACKET_STEPS[slot].fetch_add(steps, std::memory_order_relaxed);
  }
  // A line per press and release, with the log's own time: beside the
  // kernel's time for the same event it gives the delay below this read.
  if (down_now != down[slot]) {
    const u32 before = down[slot];
    const std::string buttons = std::format("{:#06x} -> {:#06x}", before & 0xffff, down_now & 0xffff);
    const std::string triggers = std::format("({}, {}) -> ({}, {})", (before >> 16) & 1, (before >> 17) & 1,
                                             (down_now >> 16) & 1, (down_now >> 17) & 1);
    LARP_LOG_RATE(Debug, 20, 0, "gameinput",
                  "input edge: host slot buttons, triggers down (left, right), packet number up",
                  log_arg("slot", slot), log_arg("buttons", buttons), log_arg("triggers", triggers),
                  log_arg("packet_up", steps));
    down[slot] = down_now;
  }
  if (!HOST_PAD_USED.load(std::memory_order_relaxed) && pad.pressed()) {
    HOST_PAD_USED.store(true, std::memory_order_relaxed);
    LARP_LOG(Debug, "gameinput", "input: a host pad is in use, the keyboard no longer presses the pads",
             log_arg("slot", slot));
  }
}

void Packets::gone(usize slot) noexcept { packet[slot].reset(); }

PadState fallback(std::span<const KeyState> keys) noexcept {
  const auto on = [&](u8 vk) { return has_key(keys, vk) ? 1.0f : 0.0f; };
  PadState out;
  for (const KeyButton& kb : FALLBACK_BUTTONS) {
    if (has_key(keys, kb.key)) out.buttons |= kb.button;
  }
  out.left_trigger = on(0x5A);                // Z
  out.right_trigger = on(0x43);               // C
  out.left_x = on(0x44) - on(0x41);           // D - A
  out.left_y = on(0x57) - on(0x53);           // W - S
  out.right_x = on(0x4C) - on(0x4A);          // L - J
  out.right_y = on(0x49) - on(0x4B);          // I - K
  return out;
}

PadState merged(const std::array<std::optional<PadState>, PADS>& pads) noexcept {
  const auto reach = [](float x, float y) { return x * x + y * y; };
  PadState all;
  for (const auto& slot : pads) {
    if (!slot) continue;
    const PadState& pad = *slot;
    all.buttons |= pad.buttons;
    all.left_trigger = larger(all.left_trigger, pad.left_trigger);
    all.right_trigger = larger(all.right_trigger, pad.right_trigger);
    if (reach(pad.left_x, pad.left_y) > reach(all.left_x, all.left_y)) {
      all.left_x = pad.left_x;
      all.left_y = pad.left_y;
    }
    if (reach(pad.right_x, pad.right_y) > reach(all.right_x, all.right_y)) {
      all.right_x = pad.right_x;
      all.right_y = pad.right_y;
    }
  }
  return all;
}

PadState with_keys(PadState pad, const PadState& keys) noexcept {
  const auto pick = [](float p, float k) { return k != 0.0f ? k : p; };
  PadState out;
  out.buttons = pad.buttons | keys.buttons;
  out.left_trigger = pick(pad.left_trigger, keys.left_trigger);
  out.right_trigger = pick(pad.right_trigger, keys.right_trigger);
  out.left_x = pick(pad.left_x, keys.left_x);
  out.left_y = pick(pad.left_y, keys.left_y);
  out.right_x = pick(pad.right_x, keys.right_x);
  out.right_y = pick(pad.right_y, keys.right_y);
  return out;
}

u32 menu_actions(const PadState& pad, std::span<const KeyState> keys) noexcept {
  namespace menu = pending::settings;
  struct KeyAction {
    u8 key;
    u32 action;
  };
  struct ButtonAction {
    u32 bit;
    u32 action;
  };
  // Virtual keys: F10, the arrows, Enter, Escape, Tab, Page Up, Page Down.
  static constexpr KeyAction kKeys[10] = {
      {0x79, menu::TOGGLE},  {0x26, menu::UP},        {0x28, menu::DOWN},      {0x25, menu::LEFT},
      {0x27, menu::RIGHT},   {0x0D, menu::CONFIRM},   {0x1B, menu::BACK},      {0x09, menu::NEXT_PAGE},
      {0x21, menu::PREV_PAGE}, {0x22, menu::NEXT_PAGE},
  };
  static constexpr ButtonAction kButtons[8] = {
      {UP, menu::UP},     {DOWN, menu::DOWN}, {LEFT, menu::LEFT},               {RIGHT, menu::RIGHT},
      {A, menu::CONFIRM}, {B, menu::BACK},    {LEFT_SHOULDER, menu::PREV_PAGE}, {RIGHT_SHOULDER, menu::NEXT_PAGE},
  };
  u32 held = 0;
  for (const KeyAction& k : kKeys) {
    if (has_key(keys, k.key)) held |= k.action;
  }
  for (const ButtonAction& b : kButtons) {
    if ((pad.buttons & b.bit) != 0) held |= b.action;
  }
  // The left stick as a d-pad.
  if (pad.left_y > 0.5f) held |= menu::UP;
  if (pad.left_y < -0.5f) held |= menu::DOWN;
  if (pad.left_x < -0.5f) held |= menu::LEFT;
  if (pad.left_x > 0.5f) held |= menu::RIGHT;
  return held;
}

std::pair<PadState, std::vector<KeyState>> menu_input(PadState pad, std::vector<KeyState> keys) {
  const u32 held = menu_actions(pad, keys);
  const bool anything = !keys.empty() || pad.pressed();
  const bool taken = pending::settings::input(held, anything);
  mnk::MENU_OPEN.store(taken, std::memory_order_relaxed);
  if (taken) return {PadState{}, std::vector<KeyState>{}};
  return {pad, std::move(keys)};
}

std::optional<Path> env_path(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need <= 1) return std::nullopt;  // unset, or empty (the terminator alone)
  std::wstring value(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
  if (got == 0 || got >= need) return std::nullopt;
  value.resize(got);
  return Path(value);
}

std::string path_text(const Path& path) {
  const auto text = path.u8string();
  return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// ---- The objects the title calls ----

struct Hub;

struct Object {
  const void* const* vtable;
  Hub* hub;
};

namespace {

/// What a device says about itself. The title reads `id` (+0x20); the rest
/// follows the public layout and is zero where we have nothing to say.
struct DeviceInfo {
  u32 size;
  u16 vendor;
  u16 product;
  u16 revision;
  u8 interface_number;
  u8 collection;
  u16 usage[2];
  u16 versions[8];
  u8 id[32];
  u8 root_id[32];
  i32 family;
  u32 capabilities;
  u32 supported_input;
  u32 rumble_motors;
  /// Counts and optional detail pointers.
  u64 rest[26];
};
static_assert(offsetof(DeviceInfo, id) == 0x20);

struct Device {
  const void* const* vtable;
  Hub* hub;
  usize index;
  DeviceInfo info;
};

const void* const* input_table() noexcept;
const void* const* device_table() noexcept;
const void* const* reading_table() noexcept;

u32 kind_of(usize index) noexcept { return index == KEYBOARD ? kKeyboardKind : kGamepadKind; }

void init_device(Device& device, usize index) {
  device = Device{};
  device.vtable = device_table();
  device.index = index;
  DeviceInfo& info = device.info;
  info.size = static_cast<u32>(sizeof(DeviceInfo));
  std::memcpy(info.id, "larp", 4);
  info.id[31] = static_cast<u8>(index + 1);
  std::memcpy(info.root_id, info.id, sizeof info.id);
  info.supported_input = kind_of(index);
  // Low and high frequency.
  info.rumble_motors = index == PAD ? 0x3u : 0u;
}

struct Value {
  bool is_pad = false;
  PadState pad{};
  std::vector<KeyState> keys;

  friend bool operator==(const Value&, const Value&) = default;
};

struct Reading {
  const void* const* vtable;
  std::atomic<u32> refs;
  const Device* device;
  u64 sequence;
  u64 timestamp;
  Value value;

  Reading(const Device* d, u64 seq, u64 time, Value v)
      : vtable(reading_table()), refs(1), device(d), sequence(seq), timestamp(time), value(std::move(v)) {}

  [[nodiscard]] u32 kind() const noexcept { return value.is_pad ? kGamepadKind : kKeyboardKind; }
};

u32 reading_add_ref(const Reading* self);
u32 reading_release(const Reading* self);

/// A counted reference to a reading.
class Ref {
 public:
  explicit Ref(Reading* r) noexcept : r_(r) {}
  Ref(Ref&& o) noexcept : r_(std::exchange(o.r_, nullptr)) {}
  Ref& operator=(Ref&& o) noexcept {
    if (this != &o) {
      if (r_ != nullptr) reading_release(r_);
      r_ = std::exchange(o.r_, nullptr);
    }
    return *this;
  }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  ~Ref() {
    if (r_ != nullptr) reading_release(r_);
  }
  [[nodiscard]] Reading* get() const noexcept { return r_; }
  Reading* operator->() const noexcept { return r_; }

 private:
  Reading* r_;
};

using DeviceCallback = void (*)(u64 token, void* context, const Device* device, u64 timestamp, u32 current,
                                u32 previous);

struct Event;

struct Registration {
  u64 token = 0;
  /// One device's address, or 0 for any.
  uptr device = 0;
  u32 kind = 0;
  u32 status = 0;
  void* context = nullptr;
  DeviceCallback callback = nullptr;

  [[nodiscard]] bool matches(const std::array<Device, DEVICES>& devices, usize index) const noexcept {
    return (kind_of(index) & kind) != 0 && (device == 0 || device == reinterpret_cast<uptr>(&devices[index]));
  }
  [[nodiscard]] Event event(usize device_index, u64 timestamp, u32 current, u32 previous) const noexcept;
};

struct Event {
  Registration registration;
  usize device;
  u64 timestamp;
  u32 current;
  u32 previous;
};

Event Registration::event(usize device_index, u64 timestamp, u32 current, u32 previous) const noexcept {
  return Event{*this, device_index, timestamp, current, previous};
}

struct Slot {
  bool connected = false;
  u64 sequence = 0;
  std::deque<Ref> history;
};

struct State {
  std::array<Slot, DEVICES> slots;
  std::vector<Registration> callbacks;
  /// Asynchronous enumerations, delivered by the next poll.
  std::vector<Event> pending;
  /// Device callbacks running now: token and thread.
  std::vector<std::pair<u64, u32>> running;

  /// Records a device's state: a reading when it changed, callbacks when the
  /// device came or went.
  void update(const std::array<Device, DEVICES>& devices, usize index, std::optional<Value> value, u64 now_us,
              std::vector<Event>& events) {
    Slot& slot = slots[index];
    const bool was = slot.connected;
    slot.connected = value.has_value();
    if (value && (!was || slot.history.empty() || !(slot.history.back()->value == *value))) {
      slot.sequence += 1;
      if (value->is_pad) stats::changed(index, slot.sequence, now_us);
      if (slot.history.size() == kHistory) slot.history.pop_front();
      slot.history.emplace_back(new Reading(&devices[index], slot.sequence, now_us, std::move(*value)));
    }
    if (was != slot.connected) {
      LARP_LOG(Debug, "gameinput", "input device: connection changed", log_arg("device", index),
               log_arg("connected", !was));
      const u32 current = was ? 0 : kStatusConnected;
      const u32 previous = was ? kStatusConnected : 0;
      for (const Registration& r : callbacks) {
        if (r.matches(devices, index) && (r.status & kStatusConnected) != 0) {
          events.push_back(r.event(index, now_us, current, previous));
        }
      }
    }
  }

  /// A poll's state for the two devices: `pad` the host's pads joined, `keys`
  /// the keyboard's.
  std::vector<Event> poll(const std::array<Device, DEVICES>& devices, PadState pad, std::vector<KeyState> keys) {
    const u64 now_us = now();
    std::vector<Event> events = std::move(pending);
    pending.clear();
    // The keyboard's and mouse's presses on the pad: from bindings.ini when
    // it is on (`mnk`), with a host pad or without; else the fixed table's
    // keys until a host pad has pressed something (with a pad in the user's
    // hands the keyboard is a keyboard).
    PadState typed;
    if (const auto sampled = mnk::sample(keys)) {
      typed = *sampled;
    } else if (!HOST_PAD_USED.load(std::memory_order_relaxed)) {
      typed = fallback(keys);
    }
    Value pad_value;
    pad_value.is_pad = true;
    pad_value.pad = with_keys(pad, typed);
    update(devices, PAD, std::move(pad_value), now_us, events);
    Value key_value;
    key_value.keys = std::move(keys);
    update(devices, KEYBOARD, std::move(key_value), now_us, events);
    return events;
  }
};

/// The performance panel's key, F9: each press shows or hides the panel. The
/// title is not given the key.
constexpr u8 kF9 = 0x78;

std::vector<KeyState> perf_key(std::vector<KeyState> keys) {
  static std::atomic<bool> held_before{false};
  const bool held = has_key(keys, kF9);
  if (held_before.exchange(held, std::memory_order_relaxed) != held && held) overlay_perf_toggle();
  std::erase_if(keys, [](const KeyState& k) { return k.virtual_key == kF9; });
  return keys;
}

#if defined(LARP_DIAGNOSTICS)
/// Diagnostics: F7 captures the next frame with its targets; F8, while the
/// pass recorder is on, starts or stops its continuous recording. The title
/// is not given a key taken here.
std::vector<KeyState> record_keys(std::vector<KeyState> keys) {
  static constexpr u8 kKeys[2] = {0x76, 0x77};
  static std::atomic<bool> held_before[2] = {};
  const bool taken[2] = {true, passrec_on()};
  for (usize i = 0; i < 2; ++i) {
    if (!taken[i]) continue;
    const bool held = has_key(keys, kKeys[i]);
    if (held_before[i].exchange(held, std::memory_order_relaxed) != held && held) {
      if (i == 0) {
        capture_key();
      } else {
        passrec_key();
      }
    }
  }
  std::erase_if(keys, [&](const KeyState& k) {
    return (taken[0] && k.virtual_key == kKeys[0]) || (taken[1] && k.virtual_key == kKeys[1]);
  });
  return keys;
}
#endif

/// While the layer makes the title's pipelines the title gets a pad at rest
/// and no keys: it stands at its menu, and its world starts with a press
/// made after the last pipeline. The layer's own menu and keys are served
/// before this.
std::pair<PadState, std::vector<KeyState>> held_at_menu(std::pair<PadState, std::vector<KeyState>> input) {
  if (holding_input()) return {PadState{}, std::vector<KeyState>{}};
  return input;
}

}  // namespace

struct Hub {
  Object object{};
  std::array<Device, DEVICES> devices{};
  /// Apart from the state: XInput can be slow, and the title reads readings
  /// every frame.
  std::mutex source_mutex;
  std::unique_ptr<Source> source;
  /// Sets motor speeds on the host; taken by the rumble thread alone.
  std::mutex rumbler_mutex;
  Rumbler rumbler;
  /// The motor levels the title asked for last and the rumble thread has not
  /// set yet: the low motor's level << 48, the high's << 32, the left
  /// trigger's << 16, the right's.
  std::atomic<u64> rumble_wanted{0};
  /// Whether the levels above were asked for since the rumble thread last
  /// took them.
  std::atomic<bool> rumble_pending{false};
  std::mutex state_mutex;
  State state;
  /// A device callback returned.
  std::condition_variable returned;

  [[nodiscard]] std::optional<usize> index(const Device* device) const noexcept {
    for (usize i = 0; i < DEVICES; ++i) {
      if (&devices[i] == device) return i;
    }
    return std::nullopt;
  }

  /// Sets on the host the newest motor levels the title asked for since the
  /// last time, on every host pad: they are all the one pad's.
  void rumble() {
    if (!rumble_pending.exchange(false, std::memory_order_acquire)) return;
    const u64 wanted = rumble_wanted.load(std::memory_order_relaxed);
    std::lock_guard lock(rumbler_mutex);
    for (usize slot = 0; slot < PADS; ++slot) {
      rumbler(slot, static_cast<u16>((wanted >> 48) & 0xffff), static_cast<u16>((wanted >> 32) & 0xffff),
              static_cast<u16>((wanted >> 16) & 0xffff), static_cast<u16>(wanted & 0xffff));
    }
  }

  /// Runs callbacks, never under our lock: they call back into us. One
  /// unregistered since the event was taken does not run, and
  /// `UnregisterCallback` waits for one that runs.
  void deliver(const std::vector<Event>& events) {
    const u32 me = thread::current_id();
    for (const Event& e : events) {
      const Registration& r = e.registration;
      {
        std::lock_guard lock(state_mutex);
        bool there = false;
        for (const Registration& c : state.callbacks) there = there || c.token == r.token;
        if (!there) continue;
        state.running.emplace_back(r.token, me);
      }
      r.callback(r.token, r.context, &devices[e.device], e.timestamp, e.current, e.previous);
      {
        std::lock_guard lock(state_mutex);
        for (usize i = 0; i < state.running.size(); ++i) {
          if (state.running[i].first == r.token && state.running[i].second == me) {
            state.running[i] = state.running.back();
            state.running.pop_back();
            break;
          }
        }
      }
      returned.notify_all();
    }
  }

  /// Reads the host once; device callbacks run on the calling thread.
  void poll() {
    stats::poll_begins();
    std::array<std::optional<PadState>, PADS> pads;
    std::vector<KeyState> keys;
    {
      const Instant asked = Clock::now();
      std::lock_guard lock(source_mutex);
      const Duration wait = since(asked);
      for (usize slot = 0; slot < PADS; ++slot) pads[slot] = source->pad(slot);
      const Instant typed = Clock::now();
      keys = source->keys();
      stats::poll_host(wait, since(typed));
    }
    stats::host_pads(pads, now());
#if defined(LARP_DIAGNOSTICS)
    keys = record_keys(std::move(keys));
#endif
    auto input = held_at_menu(menu_input(merged(pads), perf_key(std::move(keys))));
    std::vector<Event> events;
    {
      std::lock_guard lock(state_mutex);
      events = state.poll(devices, input.first, std::move(input.second));
    }
    stats::polled();
    deliver(events);
  }
};

namespace {

Hub* new_hub(std::unique_ptr<Source> source) {
  Hub* hub = new Hub;  // never freed
  hub->object = Object{input_table(), hub};
  for (usize i = 0; i < DEVICES; ++i) {
    init_device(hub->devices[i], i);
    hub->devices[i].hub = hub;
  }
  hub->rumbler = source->rumbler();
  hub->source = std::move(source);
  return hub;
}

/// A hub over the host's input, polled from now on.
Hub* start_hub(std::unique_ptr<Source> source) {
  Hub* hub = new_hub(std::move(source));
  on_every_report(&stats::report);
  on_present(&stats::presented);
  hub->poll();
  std::thread([hub] {
    thread::set_name("gameinput: poll");
    placement::title_thread();
    for (;;) {
      std::this_thread::sleep_for(kPoll);
      hub->poll();
    }
  }).detach();
  std::thread([hub] {
    thread::set_name("gameinput: rumble");
    for (;;) {
      std::this_thread::sleep_for(kPoll);
      hub->rumble();
    }
  }).detach();
  return hub;
}

/// The host's input: pads from SDL when it starts, else from XInput; the
/// keyboard either way.
std::unique_ptr<Source> host_source() {
  auto started = sdl::start();
  if (started) return std::move(*started);
  const std::string why = started.error();
  LARP_LOG(Warn, "gameinput", "host pads: from XInput, which sees no DualShock 4 or DualSense",
           log_arg("why", why));
  return std::make_unique<host::Host>();
}

Hub* the_hub() {
  static Hub* const hub = start_hub(script::wrap(host_source()));
  return hub;
}

using Out = const void**;

Hub& hub_of(const Object* self) noexcept { return *self->hub; }

/// Clears a COM out pointer and returns `hr`.
Hresult fail(Out out, Hresult hr) noexcept {
  if (out != nullptr) *out = nullptr;
  return hr;
}

/// Gives the title a reference to `reading`, or fails as with none.
Hresult hand(Out out, const Reading* reading) {
  if (out == nullptr) return xasync::kInvalidArg;
  if (reading != nullptr) {
    reading_add_ref(reading);
    *out = reading;
    return xgameruntime::kOk;
  }
  return fail(out, READING_NOT_FOUND);
}

Hresult no_interface(const void*, const void*, Out out) {
  LARP_LOG(Warn, "gameinput", "input: QueryInterface not implemented");
  return fail(out, kNoInterface);
}

/// The input object and devices live as long as the process.
u32 add_ref(const void*) { return 1; }

u64 timestamp(const Object*) {
  stats::timestamp();
  return now();
}

/// Counts what a reading call on `device` answers (`stats`).
void counted(const State& state, std::optional<usize> device, const Reading* found, bool current) {
  if (found == nullptr) {
    stats::failed(device, false);
    return;
  }
  if (found->value.is_pad) {
    const usize index = found->device->index;
    stats::pad_reading(index, found->sequence, found->timestamp, state.slots[index].sequence, current);
  }
}

Hresult current_reading(const Object* self, u32 kind, const Device* device, Out out) {
  Hub& hub = hub_of(self);
  const std::optional<usize> index = hub.index(device);
  stats::call(stats::Call::Current, index);
  std::lock_guard lock(hub.state_mutex);
  const State& state = hub.state;
  const auto newest = [&](usize i) -> const Reading* {
    const auto& history = state.slots[i].history;
    if (history.empty() || (history.back()->kind() & kind) == 0) return nullptr;
    return history.back().get();
  };
  const Reading* found = nullptr;
  if (device == nullptr) {
    for (usize i = 0; i < DEVICES; ++i) {
      if (!state.slots[i].connected) continue;
      const Reading* r = newest(i);
      if (r != nullptr && (found == nullptr || r->timestamp >= found->timestamp)) found = r;
    }
  } else {
    if (!index) return fail(out, xasync::kInvalidArg);
    if (!state.slots[*index].connected) return fail(out, DEVICE_DISCONNECTED);
    found = newest(*index);
  }
  LARP_LOG(Trace, "gameinput", "input: current reading", log_arg("kind", kind),
           log_arg("device", index ? static_cast<i64>(*index) : i64{-1}),
           log_arg("sequence", found != nullptr ? static_cast<i64>(found->sequence) : i64{-1}));
  counted(state, index, found, true);
  return hand(out, found);
}

/// The reading after (`forward`) or before `reference` on its device.
Hresult relative(const Object* self, const Reading* reference, u32 kind, const Device* device, Out out,
                 bool forward) {
  if (reference == nullptr) return fail(out, xasync::kInvalidArg);
  Hub& hub = hub_of(self);
  const std::optional<usize> index = hub.index(reference->device);
  stats::call(forward ? stats::Call::Next : stats::Call::Previous, index);
  // shortcut: with no device given only the reference's device is walked,
  // not every device's readings in time order; the title walks only keyboard
  // readings (one device) and the current pad's previous one.
  if (!index) return fail(out, xasync::kInvalidArg);
  if (device != nullptr && device != reference->device) return fail(out, xasync::kInvalidArg);
  std::lock_guard lock(hub.state_mutex);
  const auto& history = hub.state.slots[*index].history;
  if (history.empty() || reference->sequence < history.front()->sequence) {
    stats::failed(index, true);
    return fail(out, REFERENCE_TOO_OLD);
  }
  const Reading* found = nullptr;
  if (forward) {
    for (auto it = history.begin(); it != history.end(); ++it) {
      if ((*it)->sequence > reference->sequence && ((*it)->kind() & kind) != 0) {
        found = it->get();
        break;
      }
    }
  } else {
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
      if ((*it)->sequence < reference->sequence && ((*it)->kind() & kind) != 0) {
        found = it->get();
        break;
      }
    }
  }
  counted(hub.state, index, found, false);
  return hand(out, found);
}

Hresult next_reading(const Object* self, const Reading* reference, u32 kind, const Device* device, Out out) {
  return relative(self, reference, kind, device, out, true);
}

Hresult previous_reading(const Object* self, const Reading* reference, u32 kind, const Device* device, Out out) {
  return relative(self, reference, kind, device, out, false);
}

/// The device's reading at `time`, among those still kept.
Hresult temporal_reading(const Object* self, u64 time, const Device* device, Out out) {
  Hub& hub = hub_of(self);
  const std::optional<usize> index = hub.index(device);
  stats::call(stats::Call::Temporal, index);
  if (!index) return fail(out, xasync::kInvalidArg);
  std::lock_guard lock(hub.state_mutex);
  const auto& history = hub.state.slots[*index].history;
  const Reading* found = nullptr;
  for (auto it = history.rbegin(); it != history.rend(); ++it) {
    if ((*it)->timestamp <= time) {
      found = it->get();
      break;
    }
  }
  counted(hub.state, index, found, false);
  return hand(out, found);
}

std::atomic<u64> g_next_token{1};

Hresult token(u64* out) noexcept {
  if (out != nullptr) *out = g_next_token.fetch_add(1, std::memory_order_relaxed);
  return xgameruntime::kOk;
}

// shortcut: reading callbacks never run; the title registers none (it polls).
Hresult register_reading(const Object*, const void*, u32, float, void*, const void*, u64* out) {
  LARP_LOG(Warn, "gameinput", "input: reading callbacks are never called");
  return token(out);
}

/// Device callbacks run on our poll thread when a device comes or goes.
/// Enumeration reports the devices already there: blocking on the caller's
/// thread before we return (the title registers holding a lock its callback
/// takes again), asynchronous on the next poll.
Hresult register_device(const Object* self, const Device* device, u32 kind, u32 status, u32 enumeration,
                        void* context, DeviceCallback callback, u64* out) {
  if (callback == nullptr) return xasync::kInvalidArg;
  Hub& hub = hub_of(self);
  Registration registration;
  registration.token = g_next_token.fetch_add(1, std::memory_order_relaxed);
  registration.device = reinterpret_cast<uptr>(device);
  registration.kind = kind;
  registration.status = status;
  registration.context = context;
  registration.callback = callback;
  std::vector<Event> found;
  {
    std::lock_guard lock(hub.state_mutex);
    State& state = hub.state;
    if (enumeration != 0 && (status & kStatusConnected) != 0) {
      const u64 now_us = now();
      for (usize i = 0; i < DEVICES; ++i) {
        if (state.slots[i].connected && registration.matches(hub.devices, i)) {
          found.push_back(registration.event(i, now_us, kStatusConnected, 0));
        }
      }
    }
    LARP_LOG(Debug, "gameinput", "input: device callback registered", log_arg("kind", kind),
             log_arg("enumeration", enumeration), log_arg("devices", found.size()));
    state.callbacks.push_back(registration);
    if (enumeration == kAsyncEnumeration) {
      for (const Event& e : found) state.pending.push_back(e);
      found.clear();
    }
  }
  if (out != nullptr) *out = registration.token;
  hub.deliver(found);
  return xgameruntime::kOk;
}

/// Guide button and keyboard layout callbacks: neither ever changes here.
Hresult register_other(const Object*, const void*, void*, const void*, u64* out) { return token(out); }

void forget(const Object* self, u64 tok) {
  Hub& hub = hub_of(self);
  std::lock_guard lock(hub.state_mutex);
  std::erase_if(hub.state.callbacks, [tok](const Registration& r) { return r.token == tok; });
  std::erase_if(hub.state.pending, [tok](const Event& e) { return e.registration.token == tok; });
}

void stop_callback(const Object* self, u64 tok) { forget(self, tok); }

/// Stops the callback, then waits up to `timeout` µs for a call of it that
/// is running; false on time-out, or from inside that callback (it cannot
/// wait for itself), as documented. Either way it is never called again.
bool unregister_callback(const Object* self, u64 tok, u64 timeout) {
  forget(self, tok);
  Hub& hub = hub_of(self);
  const u32 me = thread::current_id();
  // A deadline the clock cannot hold: wait without end.
  constexpr u64 kLongestWaitUs = 0x7FFFFFFFFFFFFFFFull / 2000;
  const bool forever = timeout > kLongestWaitUs;
  const Instant deadline =
      forever ? Instant{} : Clock::now() + std::chrono::microseconds(static_cast<i64>(timeout));
  std::unique_lock lock(hub.state_mutex);
  for (;;) {
    usize running = 0;
    bool mine = false;
    for (const auto& r : hub.state.running) {
      if (r.first != tok) continue;
      ++running;
      mine = mine || r.second == me;
    }
    if (mine) return false;
    if (running == 0) return true;
    if (forever) {
      hub.returned.wait(lock);
    } else {
      const Instant at = Clock::now();
      if (at > deadline) return false;
      hub.returned.wait_for(lock, deadline - at);
    }
  }
}

/// Dispatcher and aggregate device: no title of ours asks for them.
Hresult create_dispatcher(const Object*, Out out) {
  LARP_LOG(Warn, "gameinput", "input: dispatcher not implemented");
  return fail(out, xasync::kNotImpl);
}

Hresult create_aggregate(const Object*, u32, Out out) {
  LARP_LOG(Warn, "gameinput", "input: aggregate device not implemented");
  return fail(out, xasync::kNotImpl);
}

Hresult find_by_id(const Object* self, const u8* id, Out out) {
  if (id == nullptr || out == nullptr) return fail(out, xasync::kInvalidArg);
  for (const Device& device : hub_of(self).devices) {
    if (std::memcmp(device.info.id, id, 32) == 0) {
      *out = &device;
      return xgameruntime::kOk;
    }
  }
  return fail(out, DEVICE_NOT_FOUND);
}

/// Lookup by object, platform handle or platform string: our devices have
/// none of these.
Hresult find_device(const Object*, const void*, Out out) { return fail(out, DEVICE_NOT_FOUND); }

Hresult enable_oem_device(const Object*, u16, u16, u8, u8) { return xgameruntime::kOk; }

void set_focus_policy(const Object*, u32) {}

const DeviceInfo* device_info(const Device* self) { return &self->info; }

u32 device_status(const Device* self) {
  Hub& hub = *self->hub;
  std::lock_guard lock(hub.state_mutex);
  return hub.state.slots[self->index].connected ? kStatusConnected : 0;
}

// shortcut: the trigger motors are SDL's alone (`SDL_RumbleGamepadTriggers`);
// XInput has none and drops them.
void set_rumble(const Device* self, const float* params) {
  if (self->index != PAD) return;
  const float low = params != nullptr ? params[0] : 0.0f;
  const float high = params != nullptr ? params[1] : 0.0f;
  const float left_trigger = params != nullptr ? params[2] : 0.0f;
  const float right_trigger = params != nullptr ? params[3] : 0.0f;
  const auto speed = [](float level) -> u64 {
    if (std::isnan(level)) return 0;
    return static_cast<u64>(static_cast<u16>(std::clamp(level, 0.0f, 1.0f) * 65535.0f));
  };
  // The call returns at once, as the API's does: the levels are left for the
  // rumble thread, which sets the newest on the host. The title calls this
  // from its input update; the host's call can block.
  const Instant asked = Clock::now();
  const u64 wanted =
      (speed(low) << 48) | (speed(high) << 32) | (speed(left_trigger) << 16) | speed(right_trigger);
  self->hub->rumble_wanted.store(wanted, std::memory_order_relaxed);
  self->hub->rumble_pending.store(true, std::memory_order_release);
  stats::rumble(since(asked));
}

template <usize SLOT>
Hresult unsupported(const void*) {
  LARP_LOG(Warn, "gameinput", "input device: method not implemented", log_arg("slot", SLOT));
  return xasync::kNotImpl;
}

#define LARP_GAMEINPUT_UNSUPPORTED(n) \
  (reinterpret_cast<const void*>(static_cast<Hresult (*)(const void*)>(&unsupported<n>)))

u32 reading_add_ref(const Reading* self) {
  return const_cast<Reading*>(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

u32 reading_release(const Reading* self) {
  const u32 left = const_cast<Reading*>(self)->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) delete self;
  return left;
}

u32 input_kind(const Reading* self) { return self->kind(); }

u64 sequence_number(const Reading* self, u32 kind) { return (self->kind() & kind) != 0 ? self->sequence : 0; }

u64 reading_timestamp(const Reading* self) { return self->timestamp; }

void reading_device(const Reading* self, const Device** out) {
  // Devices need no reference.
  if (out != nullptr) *out = self->device;
}

u32 key_count(const Reading* self) {
  return self->value.is_pad ? 0u : static_cast<u32>(self->value.keys.size());
}

u32 key_state(const Reading* self, u32 count, KeyState* out) {
  if (self->value.is_pad || out == nullptr) return 0;
  const auto& keys = self->value.keys;
  const usize n = keys.size() < count ? keys.size() : static_cast<usize>(count);
  if (n != 0) std::memcpy(out, keys.data(), n * sizeof(KeyState));
  return static_cast<u32>(n);
}

bool gamepad_state(const Reading* self, PadState* out) {
  if (!self->value.is_pad || out == nullptr) return false;
  *out = self->value.pad;
  return true;
}

/// Kinds our devices do not have: no count, no state.
usize nothing(const void*) { return 0; }

const void* const* input_table() noexcept {
  static const void* const table[22] = {
      LARP_HLE_SLOT(no_interface),         // 0x00
      LARP_HLE_SLOT(add_ref),              // 0x08 AddRef
      LARP_HLE_SLOT(add_ref),              // 0x10 Release
      LARP_HLE_SLOT(timestamp),            // 0x18
      LARP_HLE_SLOT(current_reading),      // 0x20
      LARP_HLE_SLOT(next_reading),         // 0x28
      LARP_HLE_SLOT(previous_reading),     // 0x30
      LARP_HLE_SLOT(temporal_reading),     // 0x38
      LARP_HLE_SLOT(register_reading),     // 0x40
      LARP_HLE_SLOT(register_device),      // 0x48
      LARP_HLE_SLOT(register_other),       // 0x50 guide button
      LARP_HLE_SLOT(register_other),       // 0x58 keyboard layout
      LARP_HLE_SLOT(stop_callback),        // 0x60
      LARP_HLE_SLOT(unregister_callback),  // 0x68
      LARP_HLE_SLOT(create_dispatcher),    // 0x70
      LARP_HLE_SLOT(create_aggregate),     // 0x78
      LARP_HLE_SLOT(find_by_id),           // 0x80
      LARP_HLE_SLOT(find_device),          // 0x88 by object
      LARP_HLE_SLOT(find_device),          // 0x90 by platform handle
      LARP_HLE_SLOT(find_device),          // 0x98 by platform string
      LARP_HLE_SLOT(enable_oem_device),    // 0xa0
      LARP_HLE_SLOT(set_focus_policy),     // 0xa8
  };
  return table;
}

const void* const* device_table() noexcept {
  static const void* const table[21] = {
      LARP_HLE_SLOT(no_interface),       // 0x00
      LARP_HLE_SLOT(add_ref),            // 0x08 AddRef
      LARP_HLE_SLOT(add_ref),            // 0x10 Release
      LARP_HLE_SLOT(device_info),        // 0x18
      LARP_HLE_SLOT(device_status),      // 0x20
      LARP_GAMEINPUT_UNSUPPORTED(0x28),  // battery
      LARP_GAMEINPUT_UNSUPPORTED(0x30),  // force feedback
      LARP_GAMEINPUT_UNSUPPORTED(0x38),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x40),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x48),  // haptics
      LARP_HLE_SLOT(set_rumble),         // 0x50
      LARP_GAMEINPUT_UNSUPPORTED(0x58),  // input synchronization
      LARP_GAMEINPUT_UNSUPPORTED(0x60),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x68),  // power off
      LARP_GAMEINPUT_UNSUPPORTED(0x70),  // raw device access
      LARP_GAMEINPUT_UNSUPPORTED(0x78),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x80),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x88),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x90),  //
      LARP_GAMEINPUT_UNSUPPORTED(0x98),  //
      LARP_GAMEINPUT_UNSUPPORTED(0xa0),  //
  };
  return table;
}

const void* const* reading_table() noexcept {
  static const void* const table[25] = {
      LARP_HLE_SLOT(no_interface),       // 0x00
      LARP_HLE_SLOT(reading_add_ref),    // 0x08
      LARP_HLE_SLOT(reading_release),    // 0x10
      LARP_HLE_SLOT(input_kind),         // 0x18
      LARP_HLE_SLOT(sequence_number),    // 0x20
      LARP_HLE_SLOT(reading_timestamp),  // 0x28
      LARP_HLE_SLOT(reading_device),     // 0x30
      LARP_HLE_SLOT(nothing),            // 0x38 raw report
      LARP_HLE_SLOT(nothing),            // 0x40 controller axes, buttons, switches
      LARP_HLE_SLOT(nothing),            // 0x48
      LARP_HLE_SLOT(nothing),            // 0x50
      LARP_HLE_SLOT(nothing),            // 0x58
      LARP_HLE_SLOT(nothing),            // 0x60
      LARP_HLE_SLOT(nothing),            // 0x68
      LARP_HLE_SLOT(key_count),          // 0x70
      LARP_HLE_SLOT(key_state),          // 0x78
      LARP_HLE_SLOT(nothing),            // 0x80 mouse
      LARP_HLE_SLOT(nothing),            // 0x88 touch
      LARP_HLE_SLOT(nothing),            // 0x90
      LARP_HLE_SLOT(nothing),            // 0x98 motion
      LARP_HLE_SLOT(nothing),            // 0xa0 arcade stick
      LARP_HLE_SLOT(nothing),            // 0xa8 flight stick
      LARP_HLE_SLOT(gamepad_state),      // 0xb0
      LARP_HLE_SLOT(nothing),            // 0xb8 racing wheel
      LARP_HLE_SLOT(nothing),            // 0xc0 UI navigation
  };
  return table;
}

}  // namespace

namespace {

constexpr uptr kApplyRva = 0xc16250;
constexpr uptr kApplySlotRva = 0x65f1cf0;
constexpr uptr kImageLimit = 0x40000000;
constexpr u32 kEffectCount = 64;

constexpr uptr kNotchCallSite = 0xd1ab6a;
constexpr uptr kNotchProducer = 0xd1b510;
constexpr uptr kNotchPlayerVehicle = 0x4dd7540;
constexpr uptr kNotchControlMode = 0x74f3b0;
constexpr uptr kNotchProfileChooser = 0xd1bc90;
constexpr uptr kNotchProducerGate = 0xd1bab0;
constexpr uptr kNotchSourceFind = 0xd1b0b0;
constexpr uptr kNotchSourceGet = 0xd1b010;
constexpr uptr kNotchComponent12 = 0x4ec2d10;
constexpr uptr kNotchComponent17 = 0x4e24670;
constexpr u32 kNotchSource = 1937662562;
constexpr u32 kNotchSourceType = 3185043843;

std::atomic<uptr> g_notch_base{0};
std::atomic<uptr> g_notch_pad{0};
std::atomic<bool> g_notch_active{false};
std::atomic<u32> g_notch_recorded{0xbf800000};
std::atomic<u32> g_notch_last{0xffffffff};

std::atomic<uptr> g_apply_original{0};
std::mutex g_effects_mutex;
TriggerEffects g_effects;

template <class T>
T read_at(const void* address) {
  T value{};
  std::memcpy(&value, address, sizeof value);
  return value;
}

constexpr TriggerEffect kEffectOff{0x05};

TriggerEffect encode_multi_position(u8 mode, const std::array<u8, 10>& strengths, u8 frequency) {
  TriggerEffect effect{};
  u32 mask = 0;
  u32 packed = 0;
  for (usize zone = 0; zone < 10; ++zone) {
    const u8 strength = strengths[zone];
    if (strength == 0) continue;
    mask |= 1u << zone;
    const u32 force = static_cast<u32>((strength < 8 ? strength : 8) - 1);
    packed |= force << (3 * zone);
  }
  if (mask == 0) return kEffectOff;
  effect[0] = mode;
  effect[1] = static_cast<u8>(mask & 0xFF);
  effect[2] = static_cast<u8>((mask >> 8) & 0x03);
  effect[3] = static_cast<u8>(packed & 0xFF);
  effect[4] = static_cast<u8>((packed >> 8) & 0xFF);
  effect[5] = static_cast<u8>((packed >> 16) & 0xFF);
  effect[6] = static_cast<u8>((packed >> 24) & 0xFF);
  effect[9] = frequency;
  return effect;
}

TriggerEffect decode_trigger_effect(i32 kind, const std::array<u8, 16>& values) {
  std::array<u8, 10> strengths{};
  switch (kind) {
    case 2:
      return kEffectOff;
    case 3: {
      const usize position = std::min<usize>(values[0], 9);
      const u8 strength = std::min<u8>(values[1], 8);
      for (usize zone = position; zone < strengths.size(); ++zone) strengths[zone] = strength;
      return encode_multi_position(0x21, strengths, 0);
    }
    case 4: {
      const u8 start = std::clamp<u8>(values[0], 2, 7);
      const u8 end = std::clamp<u8>(values[1], static_cast<u8>(start + 1), 8);
      const u8 strength = std::min<u8>(values[2], 8);
      if (strength == 0) return kEffectOff;
      TriggerEffect effect{};
      const u16 mask = static_cast<u16>((1u << start) | (1u << end));
      effect[0] = 0x25;
      effect[1] = static_cast<u8>(mask & 0xFF);
      effect[2] = static_cast<u8>((mask >> 8) & 0x03);
      effect[3] = static_cast<u8>((strength - 1) & 7);
      return effect;
    }
    case 5: {
      const u8 frequency = values[2];
      if (frequency == 0) return kEffectOff;
      const usize position = std::min<usize>(values[0], 9);
      const u8 amplitude = std::min<u8>(values[1], 8);
      for (usize zone = position; zone < strengths.size(); ++zone) strengths[zone] = amplitude;
      TriggerEffect effect = encode_multi_position(0x26, strengths, frequency);
      if (effect[0] == 0x26) effect[9] = frequency;
      return effect;
    }
    case 7:
      std::copy_n(values.begin(), strengths.size(), strengths.begin());
      return encode_multi_position(0x21, strengths, 0);
    case 8: {
      const u8 start = std::min<u8>(values[0], 8);
      const u8 end = std::clamp<u8>(values[1], static_cast<u8>(start + 1), 9);
      const float slope = (static_cast<float>(values[3]) - static_cast<float>(values[2])) /
                          static_cast<float>(end - start);
      for (usize zone = start; zone <= end; ++zone) {
        strengths[zone] = static_cast<u8>(std::lround(static_cast<float>(values[2]) +
                                                      slope * static_cast<float>(zone - start)));
      }
      for (usize zone = static_cast<usize>(end) + 1; zone < strengths.size(); ++zone) strengths[zone] = values[3];
      return encode_multi_position(0x21, strengths, 0);
    }
    case 9: {
      if (values[0] == 0) return kEffectOff;
      std::copy_n(values.begin() + 1, strengths.size(), strengths.begin());
      return encode_multi_position(0x26, strengths, values[0]);
    }
    default:
      return TriggerEffect{};
  }
}

void capture(uptr base, const void* list) {
  TriggerEffects found = adaptive_triggers();
  if (list == nullptr) return;
  const auto objects = read_at<const u8* const*>(list);
  const u32 count = read_at<u32>(static_cast<const u8*>(list) + 8);
  if (objects == nullptr || count == 0 || count > kEffectCount) return;
  const auto in_image = [base](uptr address, uptr size) {
    if (address < base) return false;
    const uptr offset = address - base;
    return offset <= kImageLimit && size <= kImageLimit - offset;
  };
  static std::mutex seen_mutex;
  static std::vector<std::pair<i32, u32>> seen;
  for (u32 index = 0; index < count; ++index) {
    const u8* object = read_at<const u8*>(objects + index);
    if (object == nullptr) continue;
    const uptr vtable = read_at<uptr>(object);
    if (!in_image(vtable, 16)) continue;
    const uptr getter = read_at<uptr>(reinterpret_cast<const u8*>(vtable) + sizeof(uptr));
    if (!in_image(getter, 1)) continue;
    const auto type_of = reinterpret_cast<i32 (*)(const void*)>(getter);
    const i32 kind = type_of(object);
    const u32 target = read_at<u32>(object + 8);
    if (target == 2 || target == 3 || target == 4) g_notch_active.store(true, std::memory_order_relaxed);
    std::array<u8, 16> values{};
    std::memcpy(values.data(), object + 0x10, values.size());
    bool first = false;
    {
      std::lock_guard lock(seen_mutex);
      const std::pair<i32, u32> key{kind, target};
      if (seen.size() < 64 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
        seen.push_back(key);
        first = true;
      }
    }
    if (first) {
      LARP_LOG(Info, "gameinput", "adaptive triggers: first effect of kind for target", log_arg("kind", kind),
               log_arg("target", target));
    }
    if (target == 2 || target == 3) {
      const TriggerEffect built = decode_trigger_effect(kind, values);
      if (built[0] == 0) continue;
      TriggerEffect& effect = target == 2 ? found.left : found.right;
      effect = built[0] == 0x05 ? TriggerEffect{} : built;
    } else if (target == 4) {
      if (kind == 1) found.lightbar = std::array<u8, 3>{values[0], values[1], values[2]};
      if (kind == 2) found.lightbar = std::array<u8, 3>{0, 0, 0x40};
    }
  }
  set_adaptive_triggers(found);
}

u8 apply_hook(void* pad, const void* list) {
  const uptr original = g_apply_original.load(std::memory_order_acquire);
  if (original == 0) return 0;
  const auto forward = reinterpret_cast<u8 (*)(void*, const void*)>(original);
  const u8 result = forward(pad, list);
  g_notch_pad.store(reinterpret_cast<uptr>(pad), std::memory_order_relaxed);
  if (const std::optional<uptr> base = runtime::main_image()) capture(*base, list);
  return result;
}

bool image_holds(uptr base, uptr offset, uptr size) noexcept {
  if (base > ~static_cast<uptr>(0) - kImageLimit) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER))) return false;
  const uptr nt_offset = static_cast<uptr>(dos->e_lfanew);
  if (nt_offset > kImageLimit - sizeof(IMAGE_NT_HEADERS)) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + nt_offset);
  if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
  const uptr image = static_cast<uptr>(nt->OptionalHeader.SizeOfImage);
  if (image == 0 || image > kImageLimit || offset > image || size > image - offset) return false;
  return true;
}

void install_adaptive_triggers() {
  static std::atomic<bool> installed{false};
  const std::optional<uptr> base = runtime::main_image();
  if (!base || installed.load(std::memory_order_acquire)) return;
  if (!image_holds(*base, kApplySlotRva, sizeof(uptr)) || !image_holds(*base, kApplyRva, 1)) {
    LARP_LOG(Warn, "gameinput", "adaptive triggers: the pad apply slot is outside the title image");
    return;
  }
  auto* slot = reinterpret_cast<uptr*>(*base + kApplySlotRva);
  const uptr original = *base + kApplyRva;
  if (*static_cast<volatile uptr*>(slot) != original) {
    LARP_LOG(Warn, "gameinput", "adaptive triggers: the pad apply slot does not match the title image");
    return;
  }
  DWORD old = 0;
  if (VirtualProtect(slot, sizeof(uptr), PAGE_READWRITE, &old) == 0) {
    LARP_LOG(Warn, "gameinput", "adaptive triggers: could not make the pad apply slot writable");
    return;
  }
  g_apply_original.store(original, std::memory_order_release);
  *static_cast<volatile uptr*>(slot) = reinterpret_cast<uptr>(&apply_hook);
  DWORD restored = 0;
  VirtualProtect(slot, sizeof(uptr), old, &restored);
  installed.store(true, std::memory_order_release);
  LARP_LOG(Info, "gameinput", "adaptive triggers: forwarding the title's DualSense effects");
}

bool notch_decide(u8 klass, bool gated, bool geared, float throttle, float& recorded) noexcept {
  if (!gated) return false;
  if (klass >= 9 && klass <= 11) return true;
  if (geared) {
    recorded = throttle;
    return true;
  }
  if (recorded + 0.1f > throttle && throttle > recorded - 0.1f) return true;
  recorded = -1.0f;
  return false;
}

float notch_throttle() noexcept {
  const uptr pad = g_notch_pad.load(std::memory_order_relaxed);
  if (pad == 0) return -1.0f;
  const float value = read_at<float>(reinterpret_cast<const void*>(pad + 0x4c));
  if (!std::isfinite(value)) return -1.0f;
  return std::clamp(value, -1.0f, 1.0f);
}

void notch(uptr owner, uptr player) {
  if (owner == 0 || player == 0) return;
  const uptr base = g_notch_base.load(std::memory_order_relaxed);
  if (base == 0) return;
  const auto at = [base](uptr offset) { return base + offset; };
  const u32 player_id = read_at<u32>(reinterpret_cast<const void*>(player + 156));
  const uptr holder = reinterpret_cast<uptr (*)(u32)>(at(kNotchPlayerVehicle))(player_id);
  if (holder == 0 || (read_at<u8>(reinterpret_cast<const void*>(holder + 16)) & 0x20) == 0) return;
  const uptr vehicle = read_at<uptr>(reinterpret_cast<const void*>(holder + 2200));
  if (vehicle == 0) return;
  const u8 klass = read_at<u8>(reinterpret_cast<const void*>(vehicle + 250));
  if (klass == 8) return;
  const u32 vehicle_id = read_at<u32>(reinterpret_cast<const void*>(vehicle + 156));
  const u32 mode = reinterpret_cast<u32 (*)(uptr)>(at(kNotchControlMode))(player);
  const bool simple = (mode & ~2u) == 0 || mode == 3;
  u32 key = 0;
  u32 other = 0;
  reinterpret_cast<u64 (*)(uptr, u32*, u32*, u8)>(at(kNotchProfileChooser))(vehicle, &key, &other, simple ? 1 : 0);
  const bool gated = reinterpret_cast<u8 (*)(u32, u64, u8)>(at(kNotchProducerGate))(player_id, vehicle_id, klass) != 0;
  const uptr component12 = reinterpret_cast<uptr (*)(u32)>(at(kNotchComponent12))(vehicle_id);
  const bool flagged = component12 == 0 || read_at<u8>(reinterpret_cast<const void*>(component12 + 0x14d)) != 0;
  const uptr component17 = reinterpret_cast<uptr (*)(u32)>(at(kNotchComponent17))(vehicle_id);
  const bool geared = component17 != 0 &&
                      read_at<u16>(reinterpret_cast<const void*>(component17 + 0x5d0)) != 0xffff &&
                      read_at<u16>(reinterpret_cast<const void*>(component17 + 0x5d8)) != 0xffff;
  const float throttle = notch_throttle();
  u32 bits = g_notch_recorded.load(std::memory_order_relaxed);
  float recorded = 0.0f;
  std::memcpy(&recorded, &bits, sizeof recorded);
  const bool apply = notch_decide(klass, gated && flagged, geared, throttle, recorded);
  std::memcpy(&bits, &recorded, sizeof bits);
  g_notch_recorded.store(bits, std::memory_order_relaxed);

  const uptr registry = owner + 704;
  u8 handle[4]{};
  reinterpret_cast<u64 (*)(uptr, u8*, u32)>(at(kNotchSourceFind))(registry, handle, kNotchSource);
  if (handle[2] == 0 || static_cast<u16>(handle[0] | (handle[1] << 8)) == 0) return;
  const u8 key_handle[4]{handle[0], handle[1], handle[2], 0};
  uptr got[2]{};
  reinterpret_cast<u64 (*)(uptr, uptr*, const u8*)>(at(kNotchSourceGet))(registry, got, key_handle);
  const uptr refs = got[0];
  const uptr source = got[1];
  if (source == 0) return;
  const uptr* table = read_at<const uptr*>(reinterpret_cast<const void*>(source));
  auto* busy = reinterpret_cast<std::atomic<i32>*>(owner + 744);
  if (reinterpret_cast<u8 (*)(uptr, u32)>(table[0])(source, kNotchSourceType) != 0) {
    busy->fetch_add(1, std::memory_order_seq_cst);
    reinterpret_cast<std::atomic<i32>*>(refs)->fetch_sub(1, std::memory_order_seq_cst);
    if (apply) {
      reinterpret_cast<void (*)(uptr, u32)>(table[10])(source, key);
    } else {
      *reinterpret_cast<u8*>(source + 24) = 0;
    }
    busy->fetch_sub(1, std::memory_order_seq_cst);
  } else {
    reinterpret_cast<std::atomic<i32>*>(refs)->fetch_sub(1, std::memory_order_seq_cst);
  }

  const u32 state = static_cast<u32>(klass) | (static_cast<u32>(gated) << 8) | (static_cast<u32>(flagged) << 9) |
                    (static_cast<u32>(geared) << 10) | (static_cast<u32>(apply) << 11) | ((key & 0xfff) << 12);
  if (g_notch_last.exchange(state, std::memory_order_relaxed) != state) {
    LARP_LOG(Info, "gameinput", "R2 notch (PS5 vehicle block)", log_arg("class", static_cast<u32>(klass)),
             log_arg("gate", gated), log_arg("geared", geared), log_arg("throttle", throttle),
             log_arg("apply", apply), log_arg("key", key));
  }
}

u8 notch_producer(uptr owner, uptr player) {
  const uptr base = g_notch_base.load(std::memory_order_acquire);
  if (base == 0) return 0;
  const u8 result = reinterpret_cast<u8 (*)(uptr, uptr)>(base + kNotchProducer)(owner, player);
  if (g_notch_active.load(std::memory_order_relaxed)) notch(owner, player);
  return result;
}

void* page_near(uptr target) noexcept {
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  const uptr step = info.dwAllocationGranularity != 0 ? info.dwAllocationGranularity : 0x10000;
  constexpr uptr kReach = 0x7fff0000;
  const uptr start = target & ~(step - 1);
  for (uptr address = start; address >= step && start - address <= kReach; address -= step) {
    if (void* page = VirtualAlloc(reinterpret_cast<void*>(address), step, MEM_RESERVE | MEM_COMMIT,
                                  PAGE_EXECUTE_READWRITE)) {
      return page;
    }
  }
  for (uptr address = start + step; address - start <= kReach; address += step) {
    if (void* page = VirtualAlloc(reinterpret_cast<void*>(address), step, MEM_RESERVE | MEM_COMMIT,
                                  PAGE_EXECUTE_READWRITE)) {
      return page;
    }
  }
  return nullptr;
}

void install_vehicle_notch() {
  static std::atomic<bool> installed{false};
  const std::optional<uptr> base = runtime::main_image();
  if (!base || installed.load(std::memory_order_acquire)) return;
  if (!image_holds(*base, kNotchCallSite, 5) || !image_holds(*base, kNotchProducer, 1)) {
    LARP_LOG(Warn, "gameinput", "R2 notch: the vehicle producer call is outside the title image");
    return;
  }
  auto* site = reinterpret_cast<u8*>(*base + kNotchCallSite);
  const i32 rel = read_at<i32>(site + 1);
  const uptr called = *base + kNotchCallSite + 5 + static_cast<uptr>(static_cast<iptr>(rel));
  if (*site != 0xe8 || called != *base + kNotchProducer) {
    LARP_LOG(Warn, "gameinput", "R2 notch: not installed, the call is not the expected one");
    return;
  }
  auto* page = static_cast<u8*>(page_near(*base + kNotchCallSite));
  if (page == nullptr) {
    LARP_LOG(Warn, "gameinput", "R2 notch: not installed, no page near the image");
    return;
  }
  const uptr hook = reinterpret_cast<uptr>(&notch_producer);
  page[0] = 0x48;
  page[1] = 0xb8;
  std::memcpy(page + 2, &hook, sizeof hook);
  page[10] = 0xff;
  page[11] = 0xe0;
  DWORD old = 0;
  if (VirtualProtect(page, 16, PAGE_EXECUTE_READ, &old) == 0) {
    LARP_LOG(Warn, "gameinput", "R2 notch: not installed, the trampoline stays writable");
    return;
  }
  const auto distance = static_cast<i64>(reinterpret_cast<uptr>(page)) - static_cast<i64>(*base + kNotchCallSite + 5);
  if (distance < -0x7fff0000 || distance > 0x7fff0000) {
    LARP_LOG(Warn, "gameinput", "R2 notch: not installed, the trampoline is out of reach");
    return;
  }
  if (VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old) == 0) {
    LARP_LOG(Warn, "gameinput", "R2 notch: not installed, the call would not become writable");
    return;
  }
  const i32 patch = static_cast<i32>(distance);
  std::memcpy(site + 1, &patch, sizeof patch);
  DWORD restored = 0;
  VirtualProtect(site, 5, old, &restored);
  g_notch_base.store(*base, std::memory_order_release);
  installed.store(true, std::memory_order_release);
  LARP_LOG(Info, "gameinput", "R2 notch: the PS5 vehicle block runs after the title's vehicle trigger producer");
}

}  // namespace

TriggerEffects adaptive_triggers() noexcept {
  std::lock_guard lock(g_effects_mutex);
  return g_effects;
}

void set_adaptive_triggers(const TriggerEffects& effects) noexcept {
  std::lock_guard lock(g_effects_mutex);
  g_effects = effects;
}

Hresult GameInputCreate(const Object** out) {
  LARP_LOG(Debug, "gameinput", "GameInputCreate: called");
  if (out == nullptr) return xasync::kInvalidArg;
  install_adaptive_triggers();
  install_vehicle_notch();
  on_window_input(&mnk::window_message);
  *out = &the_hub()->object;
  return xgameruntime::kOk;
}

HleModule module() {
  static constexpr std::string_view kDlls[] = {"gameinput.dll"};
  HleModule m;
  m.name = "gameinput";
  m.dlls = kDlls;
  // Titles import it by ordinal only.
  m.exports.push_back(HleExport{"#1", reinterpret_cast<uptr>(&GameInputCreate)});
  return m;
}

// ---- Host input: XInput pads, the keyboard while our process has focus ----

namespace host {
namespace {

// XInput, declared by hand: resolved at run time from xinput1_4.dll.
constexpr u16 kDpadUp = 0x0001;
constexpr u16 kDpadDown = 0x0002;
constexpr u16 kDpadLeft = 0x0004;
constexpr u16 kDpadRight = 0x0008;
constexpr u16 kStart = 0x0010;
constexpr u16 kBack = 0x0020;
constexpr u16 kLeftThumb = 0x0040;
constexpr u16 kRightThumb = 0x0080;
constexpr u16 kLeftShoulder = 0x0100;
constexpr u16 kRightShoulder = 0x0200;
constexpr u16 kPadA = 0x1000;
constexpr u16 kPadB = 0x2000;
constexpr u16 kPadX = 0x4000;
constexpr u16 kPadY = 0x8000;

/// `XINPUT_STATE`.
struct XInputState {
  u32 packet_number;
  XInputGamepad gamepad;
};
static_assert(sizeof(XInputState) == 16);

/// `XINPUT_VIBRATION`.
struct XInputVibration {
  u16 left_motor_speed;
  u16 right_motor_speed;
};

using GetStateFn = u32(u32 index, XInputState* state);
using SetStateFn = u32(u32 index, XInputVibration* vibration);

uptr xinput(std::string_view name) {
  const auto found = ::larp::hle::host::function("xinput1_4.dll", name);
  if (!found) {
    LARP_LOG(Warn, "gameinput", "host pads: the host's xinput1_4.dll lacks a function, no XInput pad is seen",
             log_arg("name", name));
    return 0;
  }
  return *found;
}

/// `XInputGetState`; without XInput every slot is empty.
u32 get_state(usize slot, XInputState* state) {
  static GetStateFn* const fn = reinterpret_cast<GetStateFn*>(xinput("XInputGetState"));
  if (fn == nullptr) return ERROR_DEVICE_NOT_CONNECTED;
  return fn(static_cast<u32>(slot), state);
}

void set_state(usize slot, XInputVibration* vibration) {
  static SetStateFn* const fn = reinterpret_cast<SetStateFn*>(xinput("XInputSetState"));
  if (fn != nullptr) fn(static_cast<u32>(slot), vibration);
}

/// Asking XInput about an empty slot is slow (up to 67 ms), so a thread of
/// its own does it, this often (empty_slots()); the poll thread asks only
/// about slots with a pad.
constexpr std::chrono::seconds kEmptySlotRecheck{1};
/// Per host slot: a pad was there when it was last asked about.
std::array<std::atomic<bool>, PADS> g_connected{};
/// A trigger pressed past this counts as down in the edge lines.
constexpr u8 kTriggerDown = 128;

/// Asks XInput about every slot that had no pad when last asked.
void empty_slots() {
  for (usize slot = 0; slot < PADS; ++slot) {
    if (g_connected[slot].load(std::memory_order_relaxed)) continue;
    XInputState state{};
    const Instant asked = Clock::now();
    const bool found = get_state(slot, &state) == 0;
    stats::get_state(since(asked), false);
    g_connected[slot].store(found, std::memory_order_relaxed);
  }
}

bool start_empty_slots() {
  empty_slots();
  std::thread([] {
    thread::set_name("gameinput: empty slots");
    for (;;) {
      std::this_thread::sleep_for(kEmptySlotRecheck);
      empty_slots();
    }
  }).detach();
  return true;
}

struct HostButton {
  u16 host;
  u32 bit;
};

constexpr HostButton kButtons[14] = {
    {kStart, MENU},
    {kBack, VIEW},
    {kPadA, A},
    {kPadB, B},
    {kPadX, X},
    {kPadY, Y},
    {kDpadUp, UP},
    {kDpadDown, DOWN},
    {kDpadLeft, LEFT},
    {kDpadRight, RIGHT},
    {kLeftShoulder, LEFT_SHOULDER},
    {kRightShoulder, RIGHT_SHOULDER},
    {kLeftThumb, LEFT_STICK},
    {kRightThumb, RIGHT_STICK},
};

/// The foreground window is one of ours (the title's or our fallback).
bool focused() {
  DWORD process = 0;
  // A null window gives process 0.
  GetWindowThreadProcessId(GetForegroundWindow(), &process);
  return process == GetCurrentProcessId();
}

}  // namespace

PadState convert(const XInputGamepad& pad) noexcept {
  const auto stick = [](i16 v) {
    const float f = static_cast<float>(v) / 32767.0f;
    return f < -1.0f ? -1.0f : f;
  };
  PadState out;
  for (const HostButton& b : kButtons) {
    if ((pad.buttons & b.host) != 0) out.buttons |= b.bit;
  }
  out.left_trigger = static_cast<float>(pad.left_trigger) / 255.0f;
  out.right_trigger = static_cast<float>(pad.right_trigger) / 255.0f;
  out.left_x = stick(pad.thumb_lx);
  out.left_y = stick(pad.thumb_ly);
  out.right_x = stick(pad.thumb_rx);
  out.right_y = stick(pad.thumb_ry);
  return out;
}

u16 xinput_buttons(u32 buttons) noexcept {
  u32 all = 0;
  for (const HostButton& b : kButtons) {
    if ((buttons & b.bit) != 0) all |= b.host;
  }
  return static_cast<u16>(all);
}

std::optional<PadState> Host::pad(usize slot) {
  // The slots are asked about once here, so that the first poll sees the
  // pads there are, then by a thread of their own.
  static const bool started = start_empty_slots();
  (void)started;
  if (!g_connected[slot].load(std::memory_order_relaxed)) return std::nullopt;
  XInputState state{};
  const Instant asked = Clock::now();
  const bool failed = get_state(slot, &state) != 0;
  stats::get_state(since(asked), !failed);
  if (failed) {
    g_connected[slot].store(false, std::memory_order_relaxed);
    packets_.gone(slot);
    return std::nullopt;
  }
  const u32 down = static_cast<u32>(state.gamepad.buttons) |
                   (static_cast<u32>(state.gamepad.left_trigger >= kTriggerDown) << 16) |
                   (static_cast<u32>(state.gamepad.right_trigger >= kTriggerDown) << 17);
  const PadState out = convert(state.gamepad);
  packets_.read(slot, state.packet_number, down, out);
  return out;
}

std::vector<KeyState> Host::keys() { return host::keys(); }

Rumbler Host::rumbler() const {
  return [](usize slot, u16 low, u16 high, u16, u16) {
    // Every slot is asked to rumble; XInput is slow on an empty one.
    if (!g_connected[slot].load(std::memory_order_relaxed)) return;
    XInputVibration speeds{low, high};
    const Instant asked = Clock::now();
    // An empty slot just fails.
    set_state(slot, &speeds);
    stats::set_state(since(asked));
  };
}

std::vector<KeyState> keys() {
  std::vector<KeyState> down;
  if (!focused()) return down;
  // Left/right modifier keys only, as devices report them; no mouse buttons
  // (below 0x08).
  for (u32 vk = 0x08; vk <= 0xFE; ++vk) {
    if (vk >= 0x10 && vk <= 0x12) continue;
    if (GetAsyncKeyState(static_cast<int>(vk)) >= 0) continue;
    KeyState key;
    key.scan_code = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    key.virtual_key = static_cast<u8>(vk);
    // shortcut: no characters (code point 0); the title reads scan codes and
    // virtual keys only.
    down.push_back(key);
  }
  return down;
}

}  // namespace host

}  // namespace larp::hle::gameinput

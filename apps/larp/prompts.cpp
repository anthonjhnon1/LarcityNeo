// What the prompt style's choice reads from the host, and the key-cap hook's
// placing (the released Rust build's run.rs, 06c7b857); see prompts.h. The
// choice itself is prompts_style.cpp.
#include "prompts.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <setupapi.h>

#include <array>
#include <format>
#include <vector>

#include "larp/core/log.h"
#include "larp/game/builds.h"
#include "larp/hle/host.h"
#include "larp/hle/modules/gameinput/bound_keys.h"
#include "larp/hle/modules/gameinput/mouse.h"

namespace larp::app::prompts {
namespace {

/// The environment variable `name` as UTF-8 (a unit that is no UTF-16 text
/// becomes U+FFFD); nullopt when unset.
std::optional<std::string> env_text(const wchar_t* name) {
  SetLastError(ERROR_SUCCESS);
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need == 0) return GetLastError() == ERROR_ENVVAR_NOT_FOUND ? std::nullopt : std::optional<std::string>("");
  std::wstring value(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
  if (got >= need) return std::nullopt;
  value.resize(got);
  if (value.empty()) return std::string();
  const int bytes =
      WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) return std::string();
  std::string text(static_cast<usize>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), text.data(), bytes, nullptr, nullptr);
  return text;
}

/// `LARP_DUALSENSE` reads no PlayStation pad: `0`, `off`, `false`, `no`.
bool playstation_pads_off() {
  const std::optional<std::string> raw = env_text(L"LARP_DUALSENSE");
  if (!raw) return false;
  const std::array<std::string_view, 4> off = {"0", "off", "false", "no"};
  // No warning for other words: they are the pad reader's.
  std::string_view said = *raw;
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; };
  while (!said.empty() && space(said.front())) said.remove_prefix(1);
  while (!said.empty() && space(said.back())) said.remove_suffix(1);
  for (const std::string_view word : off) {
    if (game::eq_ignore_ascii_case(word, said)) return true;
  }
  return false;
}

/// Whether a PlayStation pad is connected, read from the HID device paths
/// alone, without opening one.
bool playstation_pad_present() {
  if (playstation_pads_off()) return false;
  // The HID device interface class (what `HidD_GetHidGuid` gives).
  const GUID hid = {0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};
  const HDEVINFO set = SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (set == INVALID_HANDLE_VALUE) return false;
  bool found = false;
  for (DWORD index = 0; !found; ++index) {
    SP_DEVICE_INTERFACE_DATA iface{};
    iface.cbSize = sizeof iface;
    if (SetupDiEnumDeviceInterfaces(set, nullptr, &hid, index, &iface) == 0) break;
    DWORD size = 0;
    SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &size, nullptr);
    if (size == 0) continue;
    // u64s keep the detail's alignment.
    std::vector<u64> buffer((static_cast<usize>(size) + 7) / 8);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, size, nullptr, nullptr) == 0) continue;
    std::string path;
    for (const wchar_t* c = detail->DevicePath; *c != L'\0'; ++c) path.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
    found = playstation_pad_in_path(path);
  }
  SetupDiDestroyDeviceInfoList(set);
  return found;
}

/// Whether XInput lists a pad in any of its four slots.
bool xinput_pad_present() {
  struct State {
    u32 packet;
    u16 buttons;
    u8 left_trigger, right_trigger;
    i16 lx, ly, rx, ry;
  };
  static_assert(sizeof(State) == 16);
  using GetState = u32(u32, State*);
  const std::optional<uptr> address = hle::host::function("xinput1_4.dll", "XInputGetState");
  if (!address) return false;
  auto* const get_state = reinterpret_cast<GetState*>(*address);
  for (u32 slot = 0; slot < 4; ++slot) {
    State state{};
    if (get_state(slot, &state) == 0) return true;
  }
  return false;
}

/// The prompt style `LARP_PROMPTS=auto` picks, once at start.
std::optional<Style> auto_prompt_style() {
  // `LARP_CONTROLS`, or `DARNER_CONTROLS`, as the mouse and keyboard engine read it.
  const ControlsMode mode = hle::gameinput::mouse::controls_mode();
  const std::optional<Style> style = pick_prompt_style(mode, &playstation_pad_present, &xinput_pad_present);
  const std::string_view controls = mode == ControlsMode::Mnk ? "mnk" : mode == ControlsMode::Pad ? "pad" : "auto";
  const std::string_view picked = !style                       ? "Xbox"
                                  : *style == Style::KeyCaps   ? "key caps"
                                                               : "PlayStation";
  log_text(Level::Info, "larp::run",
           std::format("prompts: LARP_PROMPTS=auto picked the button style controls=\"{}\" style=\"{}\"", controls,
                       picked));
  return style;
}

}  // namespace

std::optional<std::string> place(const loader::LoadedImage& image, std::string_view blake3_hex) {
  const std::optional<std::string> value = env_text(L"LARP_PROMPTS");
  const Asked asked = prompts_asked(value ? std::optional<std::string_view>(*value) : std::nullopt);
  std::optional<Style> style;
  switch (asked.kind) {
    case Asked::Kind::Auto: style = auto_prompt_style(); break;
    case Asked::Kind::Xbox: break;
    case Asked::Kind::Forced: style = asked.style; break;
  }
  if (!style) return std::nullopt;
  if (*style == Style::KeyCaps) {
    // With mouse and keyboard on, the keys it binds, not the stand-in pad's.
    // (Bindings from a `bindings.ini`, LARP_MNK_BINDINGS, are not of the kind
    // read here: the stand-in pad's keys are shown with them.)
    if (const hle::gameinput::controls::Controls* controls = hle::gameinput::controls::active();
        controls != nullptr && controls->enabled) {
      game::prompts::use_bound_keys(hle::gameinput::controls::bound_keys_of(controls->keys));
    }
  }
  const game::KnownBuild* build = game::identify(blake3_hex);
  if (build == nullptr) return std::nullopt;
  const std::expected<void, std::string> placed =
      game::prompts::hook::install(image.base(), image.info(), build->key_prompts, *style);
  const std::string_view label = *style == Style::PlayStation ? "PlayStation symbols" : "Keyboard key caps";
  if (placed) return std::format("prompts        {}: hook placed", label);
  return std::format("prompts        {}: {}", label, placed.error());
}

}  // namespace larp::app::prompts

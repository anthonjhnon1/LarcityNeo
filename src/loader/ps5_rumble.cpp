// Single-strength rumble with the PS5 build's motor curve (port of
// larp-loader ps5_rumble.rs at 06c7b857).
#include "larp/loader/ps5_rumble.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

#include "larp/core/log.h"

namespace larp::ps5_rumble {
namespace {

/// The single-strength emitter's table entry and the emitter in it.
constexpr usize SLOT = 0x619'4e18;
constexpr usize SINGLE = 0x41c'5e30;
/// The two-motor emitter and its object's table (as the Xbox emitter uses).
constexpr usize DUAL = 0xc1'6170;
constexpr usize DUAL_TABLE = 0x65b'4c68;

std::atomic<uptr> g_base{0};
std::atomic<bool> g_active{false};

#ifdef _WIN32
using SingleFn = void(__stdcall*)(const u8*, usize, usize);
using DualFn = void(__stdcall*)(u8*, usize, usize);

void __stdcall single_emitter(const u8* self, usize arg, usize sink) noexcept {
  const uptr base = g_base.load(std::memory_order_relaxed);
  if (!g_active.load(std::memory_order_relaxed)) {
    const auto original = reinterpret_cast<SingleFn>(base + SINGLE);
    original(self, arg, sink);
    return;
  }
  if (sink == 0 || self == nullptr) {
    return;
  }
  float strength = 0.0f;
  std::memcpy(&strength, self + 0x10, sizeof(strength));
  const auto [large, small] = split(strength);
  std::array<u8, 0x18> dual{};
  const u64 table_addr = static_cast<u64>(base + DUAL_TABLE);
  std::memcpy(dual.data(), &table_addr, sizeof(table_addr));
  std::memcpy(dual.data() + 8, self + 8, 4);
  std::memcpy(dual.data() + 0x10, &small, sizeof(small));
  std::memcpy(dual.data() + 0x14, &large, sizeof(large));
  const auto emit = reinterpret_cast<DualFn>(base + DUAL);
  emit(dual.data(), arg, sink);
}
#endif

}  // namespace

void set_active(bool on) noexcept { g_active.store(on, std::memory_order_relaxed); }

bool active() noexcept { return g_active.load(std::memory_order_relaxed); }

std::pair<float, float> split(float x) noexcept {
  const float v = (std::isnan(x) || x < 0.0f) ? 0.0f : std::min(x, 1.0f);
  if (v == 0.0f) {
    return {0.0f, 0.0f};
  }
  if (v < 0.1f) {
    return {0.0f, v * 5.8333335f + 0.4166667f};
  }
  if (v < 0.9f) {
    return {v * 0.925f + 0.075f, 0.0f};
  }
  return {v * 0.925f + 0.075f, 1.0f};
}

#ifdef _WIN32
void install(uptr base, usize size, bool active_now) noexcept {
  if (SLOT + sizeof(uptr) > size) {
    return;
  }
  auto* at = reinterpret_cast<uptr*>(base + SLOT);
  if (*at != base + SINGLE) {
    LARP_LOG(Warn, "loader.ps5_rumble",
             "not installed, the table entry is not the expected emitter (another build?)");
    return;
  }
  g_base.store(base, std::memory_order_relaxed);
  g_active.store(active_now, std::memory_order_relaxed);
  DWORD old_prot = 0;
  if (!VirtualProtect(at, sizeof(uptr), PAGE_READWRITE, &old_prot)) {
    LARP_LOG(Warn, "loader.ps5_rumble", "not installed, the table would not become writable");
    return;
  }
  *at = reinterpret_cast<uptr>(&single_emitter);
  DWORD unused_prot = 0;
  VirtualProtect(at, sizeof(uptr), old_prot, &unused_prot);

  if (active_now) {
    LARP_LOG(Info, "loader.ps5_rumble",
             "single-strength rumble is split between the motors as on the PS5");
  } else {
    LARP_LOG(Debug, "loader.ps5_rumble",
             "hook placed in standby until a PlayStation pad connects");
  }
}
#endif

}  // namespace larp::ps5_rumble

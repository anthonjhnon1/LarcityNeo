// DualSense haptics: PadHaptics mixer hook and 4-channel USB WASAPI player
// (port of larp-hle modules/gameinput/haptics.rs at 06c7b857).
#include "larp/hle/modules/gameinput/haptics.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "larp/core/log.h"
#include "larp/hle/runtime.h"

namespace larp::hle::gameinput::haptics {
namespace {

/// The mixer's per-group output step (title offset) and its first 17 bytes
/// (`push rsi; push rdi; push rbx; sub rsp, 0xa0; mov rsi, [rcx+0x7b0]`).
constexpr usize OUTPUT_STEP = 0x4e5'9960;
constexpr std::array<u8, 17> OUTPUT_PROLOGUE = {
    0x56, 0x57, 0x53, 0x48, 0x81, 0xec, 0xa0, 0x00, 0x00, 0x00,
    0x48, 0x8b, 0xb1, 0xb0, 0x07, 0x00, 0x00,
};
/// The mix group manager (a pointer, title offset) and the `PadHaptics`
/// group's index (u16, a field of the audio engine object at 0x14aa31d00).
constexpr usize MANAGER = 0xa92'4088;
constexpr usize PAD_HAPTICS_ID = 0xaa3'6944;
/// In the manager: group count (u32) and the groups (pointer).
constexpr usize GROUP_COUNT = 0x14;
constexpr usize GROUPS = 0x18;
constexpr usize GROUP_SIZE = 0x820;
/// In a group: channel buffer pointers, channel count, output object,
/// output (send) count.
constexpr usize GROUP_BUFFERS = 0x670;
constexpr usize GROUP_CHANNELS = 0x7d0;
constexpr usize GROUP_OUTPUT = 0x7b0;
constexpr usize GROUP_SENDS = 0x7cc;

/// Buffer asked of WASAPI and how full we keep it (100 ns units / frames).
constexpr REFERENCE_TIME BUFFER_HNS = 400'000;
constexpr u32 TARGET_FRAMES = RATE / 1000 * 25;

/// `PKEY_Device_FriendlyName`.
constexpr PROPERTYKEY kFriendlyNameKey = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14,
};

/// `KSDATAFORMAT_SUBTYPE_IEEE_FLOAT`.
constexpr GUID kFloatSubtype = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71},
};

std::atomic<uptr> g_image{0};
std::atomic<uptr> g_trampoline{0};
std::atomic<bool> g_hooked{false};
std::atomic<bool> g_player_started{false};
std::atomic<bool> g_active{false};
std::atomic<bool> g_live_disabled{false};
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_log{false};
std::atomic<bool> g_described{false};
std::atomic<u32> g_gain_bits{std::bit_cast<u32>(1.0f)};

std::mutex g_ring_mu;
std::optional<Ring> g_ring;

std::mutex g_wake_mu;
std::condition_variable g_wake_cv;
u64 g_wake_seq = 0;

[[nodiscard]] std::string_view trim_ascii(std::string_view s) noexcept {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

[[nodiscard]] bool eq_ignore_ascii_case(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    auto ca = static_cast<unsigned char>(a[i]);
    auto cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

[[nodiscard]] std::optional<std::string> read_env(const char* name) {
  char* buf = nullptr;
  usize len = 0;
  if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
    return std::nullopt;
  }
  std::string out(buf);
  std::free(buf);
  return out;
}

[[nodiscard]] bool env_flag(const char* name) {
  auto v = read_env(name);
  if (!v.has_value()) return false;
  const std::string_view t = trim_ascii(*v);
  return t == "1" || eq_ignore_ascii_case(t, "true") || eq_ignore_ascii_case(t, "yes") ||
         eq_ignore_ascii_case(t, "on");
}

[[nodiscard]] bool dualsense_disabled_by_env() {
  auto v = read_env("LARP_DUALSENSE");
  if (!v.has_value()) return false;
  const std::string_view t = trim_ascii(*v);
  return t == "0" || eq_ignore_ascii_case(t, "off") || eq_ignore_ascii_case(t, "false") ||
         eq_ignore_ascii_case(t, "no");
}

[[nodiscard]] float gain_from_env() noexcept {
  float db = DEFAULT_GAIN_DB;
  if (auto raw = read_env("LARP_HAPTICS_GAIN_DB"); raw.has_value()) {
    const std::string trimmed(trim_ascii(*raw));
    if (!trimmed.empty()) {
      char* end = nullptr;
      const float parsed = std::strtof(trimmed.c_str(), &end);
      if (end != trimmed.c_str() && *end == '\0' && std::isfinite(parsed)) {
        db = parsed;
      }
    }
  }
  return std::pow(10.0f, db / 20.0f);
}

[[nodiscard]] std::string wide_to_utf8(const wchar_t* ws) {
  if (ws == nullptr || *ws == L'\0') return {};
  const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) return {};
  std::string out(static_cast<usize>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
  return out;
}

template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  ComPtr(ComPtr&& o) noexcept : ptr_(std::exchange(o.ptr_, nullptr)) {}
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) {
      reset();
      ptr_ = std::exchange(o.ptr_, nullptr);
    }
    return *this;
  }

  T* get() const noexcept { return ptr_; }
  T* operator->() const noexcept { return ptr_; }
  T** put() noexcept {
    reset();
    return &ptr_;
  }
  explicit operator bool() const noexcept { return ptr_ != nullptr; }

  void reset() noexcept {
    if (ptr_ != nullptr) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

[[nodiscard]] std::optional<uptr> pad_haptics_group(uptr base) noexcept {
  const uptr manager = *reinterpret_cast<const volatile uptr*>(base + MANAGER);
  if (manager == 0) return std::nullopt;
  const u16 id = *reinterpret_cast<const volatile u16*>(base + PAD_HAPTICS_ID);
  const u32 count = *reinterpret_cast<const volatile u32*>(manager + GROUP_COUNT);
  const uptr groups = *reinterpret_cast<const volatile uptr*>(manager + GROUPS);
  if (id != 0xFFFFu && static_cast<u32>(id) < count && groups != 0) {
    return groups + static_cast<usize>(id) * GROUP_SIZE;
  }
  return std::nullopt;
}

void take(uptr group) noexcept {
  const usize channels = *reinterpret_cast<const volatile u32*>(group + GROUP_CHANNELS);
  const auto* buffers = reinterpret_cast<const float* const*>(group + GROUP_BUFFERS);
  if (g_log.load(std::memory_order_relaxed) &&
      !g_described.exchange(true, std::memory_order_relaxed)) {
    const uptr output = *reinterpret_cast<const volatile uptr*>(group + GROUP_OUTPUT);
    const u32 sends = *reinterpret_cast<const volatile u32*>(group + GROUP_SENDS);
    LARP_LOG(Info, "hle.haptics", "first PadHaptics frame", ::larp::log_arg("group", group),
             ::larp::log_arg("channels", channels), ::larp::log_arg("output", output),
             ::larp::log_arg("sends", sends));
  }
  if (channels == 0) return;
  const float* left = buffers[0];
  const float* right = channels >= 2 ? buffers[1] : left;
  if (left == nullptr || right == nullptr) return;
  std::lock_guard<std::mutex> guard(g_ring_mu);
  if (g_ring.has_value()) {
    g_ring->push(std::span<const float>(left, FRAME), std::span<const float>(right, FRAME));
  }
}

using OutputStepFn = usize(__stdcall*)(usize group);

usize __stdcall output_step_hook(usize group) noexcept {
  if (g_active.load(std::memory_order_relaxed)) {
    const uptr base = g_image.load(std::memory_order_relaxed);
    if (const auto target = pad_haptics_group(base); target.has_value() && *target == group) {
      take(group);
    }
  }
  const auto original = reinterpret_cast<OutputStepFn>(g_trampoline.load(std::memory_order_relaxed));
  return original(group);
}

[[nodiscard]] std::expected<std::optional<std::pair<ComPtr<IMMDevice>, std::string>>, HRESULT>
find_endpoint() {
  ComPtr<IMMDeviceEnumerator> enumerator;
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.put()));
  if (FAILED(hr)) return std::unexpected(hr);

  ComPtr<IMMDeviceCollection> list;
  hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, list.put());
  if (FAILED(hr)) return std::unexpected(hr);

  UINT count = 0;
  hr = list->GetCount(&count);
  if (FAILED(hr)) return std::unexpected(hr);

  std::vector<std::pair<ComPtr<IMMDevice>, std::string>> candidates;
  candidates.reserve(count);
  for (UINT i = 0; i < count; ++i) {
    ComPtr<IMMDevice> device;
    if (FAILED(list->Item(i, device.put()))) continue;
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.put()))) continue;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (FAILED(store->GetValue(kFriendlyNameKey, &value))) continue;
    std::string name;
    if (value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
      name = wide_to_utf8(value.pwszVal);
    }
    PropVariantClear(&value);
    candidates.emplace_back(std::move(device), std::move(name));
  }

  return select_endpoint(
      std::move(candidates),
      [](const ComPtr<IMMDevice>& device, std::string_view) -> std::expected<u16, HRESULT> {
        ComPtr<IAudioClient> client;
        HRESULT hr_act = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(client.put()));
        if (FAILED(hr_act)) return std::unexpected(hr_act);
        WAVEFORMATEX* fmt = nullptr;
        HRESULT hr_fmt = client->GetMixFormat(&fmt);
        if (FAILED(hr_fmt)) return std::unexpected(hr_fmt);
        if (fmt == nullptr) return u16{0};
        const u16 channels = fmt->nChannels;
        CoTaskMemFree(fmt);
        return channels;
      });
}

HRESULT play_on_endpoint(IMMDevice* device, std::string_view name) {
  ComPtr<IAudioClient> client;
  HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(client.put()));
  if (FAILED(hr)) return hr;

  WAVEFORMATEX* format = nullptr;
  hr = client->GetMixFormat(&format);
  if (FAILED(hr)) return hr;
  if (format == nullptr) {
    LARP_LOG(Warn, "hle.haptics", "controller returned null mix format; retrying",
             ::larp::log_arg("name", name));
    return S_OK;
  }

  const WAVEFORMATEX f = *format;
  bool is_float = (f.wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
  if (!is_float && f.wFormatTag == WAVE_FORMAT_EXTENSIBLE && f.cbSize >= 22) {
    GUID sub{};
    std::memcpy(&sub, reinterpret_cast<const u8*>(format) + 24, sizeof(GUID));
    is_float = (std::memcmp(&sub, &kFloatSubtype, sizeof(GUID)) == 0);
  }
  const usize channels = f.nChannels;
  const u32 rate = f.nSamplesPerSec;
  const u16 bits = f.wBitsPerSample;

  hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, BUFFER_HNS, 0, format, nullptr);
  CoTaskMemFree(format);
  if (FAILED(hr)) return hr;

  if (!((is_float && bits == 32) || (!is_float && bits == 16))) {
    LARP_LOG(Warn, "hle.haptics",
             "controller mix format is not 32-bit float or 16-bit PCM; not played",
             ::larp::log_arg("bits", bits), ::larp::log_arg("float", is_float));
    return S_OK;
  }
  if (rate != RATE) {
    LARP_LOG(Warn, "hle.haptics", "controller rate is not 48 kHz; haptics will play off pitch",
             ::larp::log_arg("rate", rate));
  }

  UINT32 buffer_size = 0;
  hr = client->GetBufferSize(&buffer_size);
  if (FAILED(hr)) return hr;

  ComPtr<IAudioRenderClient> render;
  hr = client->GetService(__uuidof(IAudioRenderClient),
                          reinterpret_cast<void**>(render.put()));
  if (FAILED(hr)) return hr;

  hr = client->Start();
  if (FAILED(hr)) return hr;

  LARP_LOG(Info, "hle.haptics", "playing on controller channels 3 and 4",
           ::larp::log_arg("name", name), ::larp::log_arg("channels", channels),
           ::larp::log_arg("rate", rate), ::larp::log_arg("bits", bits),
           ::larp::log_arg("buffer", buffer_size));

  const u32 target = std::min(TARGET_FRAMES, buffer_size);
  std::vector<std::array<float, 2>> frames(buffer_size, {0.0f, 0.0f});
  std::vector<float> mixed(static_cast<usize>(buffer_size) * channels, 0.0f);
  auto logged = std::chrono::steady_clock::now();
  u64 played = 0;
  u64 starved = 0;

  while (!g_stopping.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    if (g_stopping.load(std::memory_order_acquire)) break;

    UINT32 padding = 0;
    hr = client->GetCurrentPadding(&padding);
    if (FAILED(hr)) break;
    if (padding >= target) continue;

    const usize want = static_cast<usize>(target - padding);
    usize got = 0;
    u64 stat_frames = 0;
    u64 stat_dropped = 0;
    float stat_peak = 0.0f;
    const auto now = std::chrono::steady_clock::now();
    const bool log_due =
        g_log.load(std::memory_order_relaxed) && (now - logged) >= std::chrono::seconds(5);
    {
      std::lock_guard<std::mutex> guard(g_ring_mu);
      if (!g_ring.has_value()) {
        client->Stop();
        return S_OK;
      }
      g_ring->trim(BACKLOG);
      got = g_ring->pop_into(std::span<std::array<float, 2>>(frames.data(), want));
      stat_frames = g_ring->frames;
      stat_dropped = g_ring->dropped;
      stat_peak = g_ring->peak;
      if (log_due) {
        g_ring->frames = 0;
        g_ring->dropped = 0;
        g_ring->peak = 0.0f;
      }
    }

    if (got > 0) {
      BYTE* data = nullptr;
      hr = render->GetBuffer(static_cast<UINT32>(got), &data);
      if (FAILED(hr)) break;
      const float gain = gain_linear();
      const usize sample_count = got * channels;
      interleave(std::span<const std::array<float, 2>>(frames.data(), got), gain, channels,
                 std::span<float>(mixed.data(), sample_count));
      if (is_float) {
        std::memcpy(data, mixed.data(), sample_count * sizeof(float));
      } else {
        auto* dst = reinterpret_cast<i16*>(data);
        for (usize i = 0; i < sample_count; ++i) {
          dst[i] = static_cast<i16>(mixed[i] * 32767.0f);
        }
      }
      hr = render->ReleaseBuffer(static_cast<UINT32>(got), 0);
      if (FAILED(hr)) break;
      played += got;
    } else if (padding == 0) {
      ++starved;
    }

    if (log_due) {
      const float secs =
          std::chrono::duration_cast<std::chrono::duration<float>>(now - logged).count();
      const float peak_db = 20.0f * std::log10(std::max(stat_peak, 1e-9f));
      LARP_LOG(Info, "hle.haptics", "levels",
               ::larp::log_arg("mixer_frames_per_s", static_cast<float>(stat_frames) / secs),
               ::larp::log_arg("dropped", stat_dropped), ::larp::log_arg("peak_db", peak_db),
               ::larp::log_arg("played_per_s", static_cast<float>(played) / secs),
               ::larp::log_arg("starved", starved));
      logged = now;
      played = 0;
      starved = 0;
    }
  }

  client->Stop();
  return hr;
}

void player_thread_main() {
  const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(hr_com)) {
    LARP_LOG(Warn, "hle.haptics", "no COM; not played",
             ::larp::log_arg("hr", static_cast<u32>(hr_com)));
    return;
  }

  bool announced = false;
  while (!g_stopping.load(std::memory_order_acquire)) {
    const u64 before_probe = wake_seq();
    auto found = find_endpoint();
    if (found.has_value() && found->has_value()) {
      announced = false;
      auto& [device, name] = **found;
      const HRESULT hr_play = play_on_endpoint(device.get(), name);
      if (FAILED(hr_play) && !g_stopping.load(std::memory_order_acquire)) {
        LARP_LOG(Warn, "hle.haptics", "playback stopped; looking for controller again",
                 ::larp::log_arg("hr", static_cast<u32>(hr_play)));
      }
    } else if (found.has_value()) {
      if (!announced) {
        LARP_LOG(Warn, "hle.haptics",
                 "no 4-channel DualSense audio endpoint (connect it by USB); looking again every few seconds");
        announced = true;
      }
    } else {
      LARP_LOG(Warn, "hle.haptics", "could not list audio endpoints",
               ::larp::log_arg("hr", static_cast<u32>(found.error())));
    }

    {
      std::lock_guard<std::mutex> guard(g_ring_mu);
      if (g_ring.has_value()) g_ring->clear();
    }
    if (g_stopping.load(std::memory_order_acquire)) break;
    wait_for_retry(before_probe, std::chrono::seconds(3));
  }

  CoUninitialize();
}

void start_player() noexcept {
  if (g_stopping.load(std::memory_order_acquire) ||
      g_player_started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard<std::mutex> guard(g_ring_mu);
    g_ring.emplace(RING_CAPACITY);
  }
  g_active.store(true, std::memory_order_release);
  try {
    std::thread(player_thread_main).detach();
  } catch (...) {
    g_active.store(false, std::memory_order_release);
    g_player_started.store(false, std::memory_order_release);
    LARP_LOG(Warn, "hle.haptics", "the player thread did not start");
    return;
  }
  const float db = 20.0f * std::log10(std::max(gain_linear(), 1e-9f));
  LARP_LOG(Info, "hle.haptics",
           "the PadHaptics submix goes to the DualSense's actuators",
           ::larp::log_arg("gain_db", db),
           ::larp::log_arg("log", g_log.load(std::memory_order_relaxed)));
}

std::array<u8, 14> make_abs_jump(uptr to) noexcept {
  std::array<u8, 14> j = {0xff, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  const u64 addr = static_cast<u64>(to);
  std::memcpy(j.data() + 6, &addr, sizeof(addr));
  return j;
}

}  // namespace

HapticsSetting parse_haptics_setting(std::optional<std::string_view> raw) noexcept {
  if (!raw.has_value()) return HapticsSetting::Auto;
  const std::string_view val = trim_ascii(*raw);
  if (val.empty()) return HapticsSetting::Auto;
  if (val == "0" || eq_ignore_ascii_case(val, "off") || eq_ignore_ascii_case(val, "false") ||
      eq_ignore_ascii_case(val, "no")) {
    return HapticsSetting::Off;
  }
  if (val == "1" || eq_ignore_ascii_case(val, "on") || eq_ignore_ascii_case(val, "true") ||
      eq_ignore_ascii_case(val, "yes")) {
    return HapticsSetting::ForceOn;
  }
  return HapticsSetting::Auto;
}

void Ring::push(std::span<const float> left, std::span<const float> right) noexcept {
  const usize cap = data.size();
  if (cap == 0) return;
  const usize n = std::min(left.size(), right.size());
  for (usize i = 0; i < n; ++i) {
    const float l = left[i];
    const float r = right[i];
    if (len == cap) {
      start = (start + 1) % cap;
      --len;
      ++dropped;
    }
    data[(start + len) % cap] = {l, r};
    ++len;
    peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
  }
  ++frames;
}

usize Ring::pop_into(std::span<std::array<float, 2>> out) noexcept {
  const usize cap = data.size();
  if (cap == 0) return 0;
  const usize n = std::min(out.size(), len);
  for (usize i = 0; i < n; ++i) {
    out[i] = data[(start + i) % cap];
  }
  start = (start + n) % cap;
  len -= n;
  return n;
}

void Ring::trim(usize max) noexcept {
  const usize cap = data.size();
  if (cap == 0) return;
  if (len > max) {
    const usize extra = len - max;
    start = (start + extra) % cap;
    len = max;
    dropped += extra;
  }
}

void interleave(std::span<const std::array<float, 2>> frames, float gain, usize channels,
                std::span<float> out) noexcept {
  std::fill(out.begin(), out.end(), 0.0f);
  if (channels < 4) return;
  const usize max_frames = std::min(frames.size(), out.size() / channels);
  for (usize i = 0; i < max_frames; ++i) {
    float* dst = out.data() + i * channels;
    dst[2] = std::clamp(frames[i][0] * gain, -1.0f, 1.0f);
    dst[3] = std::clamp(frames[i][1] * gain, -1.0f, 1.0f);
  }
}

bool is_dualsense_endpoint(std::string_view name) noexcept {
  return name.find("DualSense") != std::string_view::npos ||
         name.find("Wireless Controller") != std::string_view::npos;
}

void set_gain_db(float db) noexcept {
  if (!std::isfinite(db)) return;
  const float linear = std::pow(10.0f, std::clamp(db, -24.0f, 24.0f) / 20.0f);
  g_gain_bits.store(std::bit_cast<u32>(linear), std::memory_order_relaxed);
}

float gain_linear() noexcept {
  return std::bit_cast<float>(g_gain_bits.load(std::memory_order_relaxed));
}

bool is_hooked() noexcept { return g_hooked.load(std::memory_order_acquire); }

u64 wake_seq() noexcept {
  std::lock_guard<std::mutex> guard(g_wake_mu);
  return g_wake_seq;
}

void wake_player() noexcept {
  {
    std::lock_guard<std::mutex> guard(g_wake_mu);
    ++g_wake_seq;
  }
  g_wake_cv.notify_all();
}

void wait_for_retry(u64 since_seq, std::chrono::milliseconds timeout) noexcept {
  std::unique_lock<std::mutex> lock(g_wake_mu);
  g_wake_cv.wait_for(lock, timeout, [&]() {
    return g_wake_seq != since_seq || g_stopping.load(std::memory_order_acquire);
  });
}

void on_playstation_connected() noexcept {
  if (g_hooked.load(std::memory_order_acquire) && !g_stopping.load(std::memory_order_acquire) &&
      !g_live_disabled.load(std::memory_order_acquire)) {
    start_player();
    wake_player();
  }
}

bool set_live_mode(std::string_view mode, bool playstation_present) noexcept {
  if (!g_hooked.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
    return false;
  }
  switch (parse_haptics_setting(mode)) {
    case HapticsSetting::Off: {
      g_live_disabled.store(true, std::memory_order_release);
      g_active.store(false, std::memory_order_release);
      std::lock_guard<std::mutex> guard(g_ring_mu);
      if (g_ring.has_value()) g_ring->clear();
      break;
    }
    case HapticsSetting::ForceOn: {
      g_live_disabled.store(false, std::memory_order_release);
      if (g_player_started.load(std::memory_order_acquire)) {
        g_active.store(true, std::memory_order_release);
      } else {
        start_player();
      }
      break;
    }
    case HapticsSetting::Auto: {
      g_live_disabled.store(false, std::memory_order_release);
      if (playstation_present) {
        if (g_player_started.load(std::memory_order_acquire)) {
          g_active.store(true, std::memory_order_release);
        } else {
          start_player();
        }
      } else {
        g_active.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> guard(g_ring_mu);
        if (g_ring.has_value()) g_ring->clear();
      }
      break;
    }
  }
  return true;
}

void stop() noexcept {
  g_stopping.store(true, std::memory_order_release);
  g_active.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> guard(g_ring_mu);
    if (g_ring.has_value()) g_ring->clear();
  }
  wake_player();
}

void apply_asked(uptr base, usize size, bool playstation_present) noexcept {
  const auto env_val = read_env("LARP_DS_HAPTICS");
  const HapticsSetting setting =
      parse_haptics_setting(env_val.has_value() ? std::optional<std::string_view>(*env_val)
                                                : std::nullopt);
  if (setting == HapticsSetting::Off) {
    LARP_LOG(Debug, "hle.haptics", "disabled by LARP_DS_HAPTICS=0");
    return;
  }
  if (setting == HapticsSetting::Auto && dualsense_disabled_by_env()) {
    LARP_LOG(Debug, "hle.haptics", "skipped because LARP_DUALSENSE=0");
    return;
  }
  g_log.store(env_flag("LARP_HAPTICS_LOG"), std::memory_order_relaxed);
  if (OUTPUT_STEP + OUTPUT_PROLOGUE.size() > size) return;

  const uptr at = base + OUTPUT_STEP;
  if (std::memcmp(reinterpret_cast<const void*>(at), OUTPUT_PROLOGUE.data(),
                  OUTPUT_PROLOGUE.size()) != 0) {
    LARP_LOG(Warn, "hle.haptics", "not hooked, the mixer's output step is not the expected code");
    return;
  }

  auto* trampoline = static_cast<u8*>(
      VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (trampoline == nullptr) return;

  std::memcpy(trampoline, OUTPUT_PROLOGUE.data(), OUTPUT_PROLOGUE.size());
  const auto back = make_abs_jump(at + OUTPUT_PROLOGUE.size());
  std::memcpy(trampoline + OUTPUT_PROLOGUE.size(), back.data(), back.size());

  g_gain_bits.store(std::bit_cast<u32>(gain_from_env()), std::memory_order_relaxed);
  g_trampoline.store(reinterpret_cast<uptr>(trampoline), std::memory_order_relaxed);
  g_image.store(base, std::memory_order_relaxed);

  std::array<u8, OUTPUT_PROLOGUE.size()> patch{};
  patch.fill(0x90u);
  const auto jump_to_hook = make_abs_jump(reinterpret_cast<uptr>(&output_step_hook));
  std::memcpy(patch.data(), jump_to_hook.data(), jump_to_hook.size());

  DWORD old_prot = 0;
  if (!VirtualProtect(reinterpret_cast<void*>(at), patch.size(), PAGE_EXECUTE_READWRITE,
                      &old_prot)) {
    LARP_LOG(Warn, "hle.haptics", "not hooked, the mixer's code would not become writable");
    return;
  }
  std::memcpy(reinterpret_cast<void*>(at), patch.data(), patch.size());
  DWORD unused_prot = 0;
  VirtualProtect(reinterpret_cast<void*>(at), patch.size(), old_prot, &unused_prot);

  g_hooked.store(true, std::memory_order_release);
  if (setting == HapticsSetting::ForceOn || playstation_present) {
    start_player();
  } else {
    LARP_LOG(Info, "hle.haptics",
             "mixer hook ready in standby (will start automatically when a PlayStation pad connects; LARP_DS_HAPTICS=0 disables)");
  }
}

void install(bool playstation_present) noexcept {
  static std::atomic<bool> installed{false};
  if (installed.exchange(true, std::memory_order_acq_rel)) return;
  const auto base = runtime::main_image();
  if (!base.has_value()) return;
  apply_asked(*base, runtime::image_size(*base), playstation_present);
}

}  // namespace larp::hle::gameinput::haptics

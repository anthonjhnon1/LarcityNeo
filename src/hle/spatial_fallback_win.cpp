// Diagnostic and fallback detour for the title's spatial audio endpoint
// initializer (port of larp-hle spatial_fallback.rs, synced to 06c7b857).
#include "larp/hle/spatial_fallback.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <spatialaudioclient.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "larp/core/log.h"

namespace larp::hle::spatial_fallback {

namespace {

std::atomic<uptr> g_original{0};
std::atomic<uptr> g_force_stereo_addr{0};

constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14,
};

constexpr PROPERTYKEY kPkeyAudioEndpointFormFactor = {
    {0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}},
    0,
};

bool eq_ascii_ci(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + ('a' - 'A')) : ca;
    const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + ('a' - 'A')) : cb;
    if (la != lb) return false;
  }
  return true;
}

std::string wide_to_utf8(const wchar_t* ws) {
  if (ws == nullptr || *ws == L'\0') return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return {};
  std::string out(static_cast<usize>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
  return out;
}

struct MixFormatInfo {
  u16 channels = 0;
  u32 sample_rate = 0;
  u16 bits_per_sample = 0;
  u16 format_tag = 0;
};

struct DeviceProbe {
  std::optional<std::string> id;
  std::optional<std::string> friendly_name;
  std::optional<u32> form_factor;
  std::optional<MixFormatInfo> mix_format;
  detail::SpatialStep spatial{};
};

DeviceProbe probe_device(IMMDevice* device) {
  DeviceProbe out;
  if (device == nullptr) return out;

  LPWSTR raw_id = nullptr;
  if (SUCCEEDED(device->GetId(&raw_id)) && raw_id != nullptr) {
    out.id = wide_to_utf8(raw_id);
    CoTaskMemFree(raw_id);
  }

  IPropertyStore* store = nullptr;
  if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store != nullptr) {
    PROPVARIANT val;
    PropVariantInit(&val);
    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &val))) {
      if (val.vt == VT_LPWSTR && val.pwszVal != nullptr) {
        out.friendly_name = wide_to_utf8(val.pwszVal);
      }
      PropVariantClear(&val);
    }
    PropVariantInit(&val);
    if (SUCCEEDED(store->GetValue(kPkeyAudioEndpointFormFactor, &val))) {
      if (val.vt == VT_UI4) {
        out.form_factor = val.ulVal;
      }
      PropVariantClear(&val);
    }
    store->Release();
  }

  IAudioClient* audio_client = nullptr;
  if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&audio_client))) &&
      audio_client != nullptr) {
    WAVEFORMATEX* fmt = nullptr;
    if (SUCCEEDED(audio_client->GetMixFormat(&fmt)) && fmt != nullptr) {
      out.mix_format = MixFormatInfo{
          .channels = fmt->nChannels,
          .sample_rate = fmt->nSamplesPerSec,
          .bits_per_sample = fmt->wBitsPerSample,
          .format_tag = fmt->wFormatTag,
      };
      CoTaskMemFree(fmt);
    }
    audio_client->Release();
  }

  ISpatialAudioClient* spatial_client = nullptr;
  const HRESULT act_hr = device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(&spatial_client));
  if (FAILED(act_hr) || spatial_client == nullptr) {
    out.spatial = detail::SpatialStep{detail::SpatialStepKind::ActivateFailed, static_cast<u32>(act_hr), 0};
    return out;
  }

  IAudioFormatEnumerator* enumerator = nullptr;
  const HRESULT enum_hr = spatial_client->GetSupportedAudioObjectFormatEnumerator(&enumerator);
  if (FAILED(enum_hr) || enumerator == nullptr) {
    out.spatial = detail::SpatialStep{detail::SpatialStepKind::EnumeratorFailed, static_cast<u32>(enum_hr), 0};
    spatial_client->Release();
    return out;
  }

  UINT32 count = 0;
  const HRESULT count_hr = enumerator->GetCount(&count);
  if (FAILED(count_hr)) {
    out.spatial = detail::SpatialStep{detail::SpatialStepKind::GetCountFailed, static_cast<u32>(count_hr), 0};
  } else if (count == 0) {
    out.spatial = detail::SpatialStep{detail::SpatialStepKind::EmptyFormats, 0, 0};
  } else {
    WAVEFORMATEX* fmt = nullptr;
    const HRESULT fmt_hr = enumerator->GetFormat(0, &fmt);
    if (FAILED(fmt_hr)) {
      out.spatial = detail::SpatialStep{detail::SpatialStepKind::GetFormatFailed, static_cast<u32>(fmt_hr), 0};
    } else if (fmt == nullptr) {
      out.spatial = detail::SpatialStep{detail::SpatialStepKind::FormatUnsupported,
                                        static_cast<u32>(E_POINTER), 0};
    } else {
      // `GetFormat` returns a pointer owned by `enumerator` (do not CoTaskMemFree).
      const HRESULT sup_hr = spatial_client->IsAudioObjectFormatSupported(fmt);
      if (FAILED(sup_hr)) {
        out.spatial = detail::SpatialStep{detail::SpatialStepKind::FormatUnsupported, static_cast<u32>(sup_hr), 0};
      } else {
        out.spatial = detail::SpatialStep{detail::SpatialStepKind::PostFormatStage, 0, count};
      }
    }
  }

  enumerator->Release();
  spatial_client->Release();
  return out;
}

u32 recover_spatial_init(SpatialInitFn orig, void* self, void* device, u32 headphones, u32 device_changed,
                         const void* config) {
  auto* const force_stereo_ptr = reinterpret_cast<u8*>(g_force_stereo_addr.load(std::memory_order_acquire));
  std::optional<std::string> failed_id;

  // (a) Probe the failed device without altering the title's COM refcount.
  if (device != nullptr) {
    const DeviceProbe probe = probe_device(static_cast<IMMDevice*>(device));
    const std::string mix_desc = probe.mix_format
                                     ? std::format("{}ch {}Hz {}bit tag={:#06x}", probe.mix_format->channels,
                                                   probe.mix_format->sample_rate, probe.mix_format->bits_per_sample,
                                                   probe.mix_format->format_tag)
                                     : std::string("unavailable");
    const std::optional<u32> hr = probe.spatial.hresult();
    const std::string hr_desc = hr ? std::format("{:#010x}", *hr) : std::string("unavailable");
    const std::string ff_desc = probe.form_factor ? std::to_string(*probe.form_factor) : std::string("none");
    LARP_LOG(Warn, "larp_hle::spatial_fallback", "audio: spatial init failed on default endpoint",
             log_arg("endpoint", std::string_view(probe.friendly_name ? *probe.friendly_name : "<unknown>")),
             log_arg("endpoint_id", std::string_view(probe.id ? *probe.id : "<unknown>")),
             log_arg("form_factor", std::string_view(ff_desc)), log_arg("mix_format", std::string_view(mix_desc)),
             log_arg("failing_step", probe.spatial.step_name()), log_arg("hresult", std::string_view(hr_desc)),
             log_arg("spatial_formats", probe.spatial.formats()));

    // (b) Same-device stereo retry if ISpatialAudioClient itself works.
    if (probe.spatial.ready()) {
      const u32 ret = retry_with_force_stereo(
          force_stereo_ptr, [&] { return orig(self, device, headphones, device_changed, config); });
      if ((ret & 0xFFu) != 0) {
        LARP_LOG(Info, "larp_hle::spatial_fallback",
                 "audio: recovered spatial audio on default endpoint with force_stereo=1",
                 log_arg("endpoint", std::string_view(probe.friendly_name ? *probe.friendly_name : "<unknown>")));
        return ret;
      }
    }
    failed_id = probe.id;
  } else {
    LARP_LOG(Warn, "larp_hle::spatial_fallback", "audio: spatial init failed with null IMMDevice");
  }

  // (c) Enumerate active render endpoints and try viable spatial fallbacks.
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      enumerator == nullptr) {
    LARP_LOG(Warn, "larp_hle::spatial_fallback", "audio: spatial fallback could not create IMMDeviceEnumerator");
    return 0;
  }

  IMMDeviceCollection* collection = nullptr;
  if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) || collection == nullptr) {
    LARP_LOG(Warn, "larp_hle::spatial_fallback", "audio: spatial fallback could not enumerate active render endpoints");
    enumerator->Release();
    return 0;
  }

  UINT count = 0;
  if (FAILED(collection->GetCount(&count)) || count == 0) {
    collection->Release();
    enumerator->Release();
    return 0;
  }

  std::vector<IMMDevice*> devices;
  std::vector<CandidateInfo> candidates;
  devices.reserve(count);
  candidates.reserve(count);

  for (UINT i = 0; i < count; ++i) {
    IMMDevice* dev = nullptr;
    if (FAILED(collection->Item(i, &dev)) || dev == nullptr) {
      devices.push_back(nullptr);
      continue;
    }
    const DeviceProbe probe = probe_device(dev);
    const usize idx = devices.size();
    candidates.push_back(CandidateInfo{
        .index = idx,
        .id = probe.id,
        .friendly_name = probe.friendly_name,
        .form_factor = probe.form_factor,
        .spatial_ok = probe.spatial.ready(),
        .format_count = probe.spatial.formats(),
    });
    devices.push_back(dev);
  }

  u32 recovered = 0;
  const std::vector<usize> order =
      rank_fallback_candidates(candidates, failed_id ? std::optional<std::string_view>(*failed_id) : std::nullopt);
  for (const usize idx : order) {
    if (idx >= devices.size() || devices[idx] == nullptr) continue;
    const auto it = std::find_if(candidates.begin(), candidates.end(),
                                 [idx](const CandidateInfo& c) { return c.index == idx; });
    if (it == candidates.end()) continue;

    const u32 fallback_headphones = headphones_flag_for_form_factor(it->form_factor, headphones);
    void* const raw = devices[idx];
    const u32 ret = orig(self, raw, fallback_headphones, device_changed, config);
    if ((ret & 0xFFu) != 0) {
      LARP_LOG(Info, "larp_hle::spatial_fallback", "audio: recovered spatial audio using fallback endpoint",
               log_arg("endpoint", std::string_view(it->friendly_name ? *it->friendly_name : "<unknown>")),
               log_arg("endpoint_id", std::string_view(it->id ? *it->id : "<unknown>")),
               log_arg("headphones", fallback_headphones));
      recovered = ret;
      break;
    }
    const u32 stereo_ret = retry_with_force_stereo(
        force_stereo_ptr, [&] { return orig(self, raw, fallback_headphones, device_changed, config); });
    if ((stereo_ret & 0xFFu) != 0) {
      LARP_LOG(Info, "larp_hle::spatial_fallback",
               "audio: recovered spatial audio using fallback endpoint with force_stereo=1",
               log_arg("endpoint", std::string_view(it->friendly_name ? *it->friendly_name : "<unknown>")),
               log_arg("endpoint_id", std::string_view(it->id ? *it->id : "<unknown>")),
               log_arg("headphones", fallback_headphones));
      recovered = stereo_ret;
      break;
    }
  }

  for (IMMDevice* dev : devices) {
    if (dev != nullptr) dev->Release();
  }
  collection->Release();
  enumerator->Release();
  return recovered;
}

u32 hook_spatial_init(void* self, void* device, u32 headphones, u32 device_changed, const void* config) {
  const uptr orig_addr = g_original.load(std::memory_order_acquire);
  if (orig_addr == 0) return 0;
  const auto orig = reinterpret_cast<SpatialInitFn>(orig_addr);

  // Fast path: run the title's initializer untouched.
  const u32 ret = orig(self, device, headphones, device_changed, config);
  if ((ret & 0xFFu) != 0) return ret;

  return recover_spatial_init(orig, self, device, headphones, device_changed, config);
}

}  // namespace

detour::Res<> install(uptr base, const game::hooks::SpatialAudioInit& spec) noexcept {
  g_force_stereo_addr.store(base + spec.force_stereo_rva, std::memory_order_release);
  return detour::detour(base + spec.init.rva, spec.init.entry, spec.init.rip_relative,
                        reinterpret_cast<uptr>(&hook_spatial_init), g_original);
}

u8 form_factor_rank(std::optional<u32> form_factor) noexcept {
  if (!form_factor) return 3;
  switch (*form_factor) {
    case 3:
    case 5: return 0;
    case 1: return 1;
    case 2:
    case 6:
    case 7:
    case 8:
    case 9: return 2;
    default: return 3;
  }
}

u32 headphones_flag_for_form_factor(std::optional<u32> form_factor, u32 original_headphones) noexcept {
  if (!form_factor) return original_headphones;
  switch (*form_factor) {
    case 3:
    case 5: return 1;
    case 1:
    case 2:
    case 7:
    case 8:
    case 9: return 0;
    default: return original_headphones;
  }
}

std::vector<usize> rank_fallback_candidates(std::span<const CandidateInfo> candidates,
                                            std::optional<std::string_view> failed_id) {
  std::vector<const CandidateInfo*> viable;
  viable.reserve(candidates.size());
  for (const CandidateInfo& c : candidates) {
    if (!c.spatial_ok || c.format_count == 0) continue;
    if (failed_id && c.id && eq_ascii_ci(*c.id, *failed_id)) continue;
    viable.push_back(&c);
  }
  std::sort(viable.begin(), viable.end(), [](const CandidateInfo* a, const CandidateInfo* b) {
    const u8 ra = form_factor_rank(a->form_factor);
    const u8 rb = form_factor_rank(b->form_factor);
    if (ra != rb) return ra < rb;
    if (a->format_count != b->format_count) return a->format_count > b->format_count;
    return a->index < b->index;
  });
  std::vector<usize> order;
  order.reserve(viable.size());
  for (const CandidateInfo* c : viable) order.push_back(c->index);
  return order;
}

u32 retry_with_force_stereo(u8* force_stereo_ptr, const std::function<u32()>& call) {
  if (force_stereo_ptr == nullptr) return 0;
  volatile u8* const vp = force_stereo_ptr;
  const u8 prev = *vp;
  if (prev != 0) return 0;
  *vp = 1;
  const u32 ret = call();
  if ((ret & 0xFFu) == 0) *vp = prev;
  return ret;
}

namespace detail {

std::string_view SpatialStep::step_name() const noexcept {
  switch (kind) {
    case SpatialStepKind::ActivateFailed: return "Activate(ISpatialAudioClient)";
    case SpatialStepKind::EnumeratorFailed: return "GetSupportedAudioObjectFormatEnumerator";
    case SpatialStepKind::GetCountFailed: return "IAudioFormatEnumerator::GetCount";
    case SpatialStepKind::EmptyFormats: return "IAudioFormatEnumerator::GetCount(0)";
    case SpatialStepKind::GetFormatFailed: return "IAudioFormatEnumerator::GetFormat(0)";
    case SpatialStepKind::FormatUnsupported: return "ISpatialAudioClient::IsAudioObjectFormatSupported";
    case SpatialStepKind::PostFormatStage:
      return "ActivateSpatialAudioStream or post-format setup (exact step/HRESULT unavailable)";
  }
  return "unknown";
}

std::optional<u32> SpatialStep::hresult() const noexcept {
  switch (kind) {
    case SpatialStepKind::ActivateFailed:
    case SpatialStepKind::EnumeratorFailed:
    case SpatialStepKind::GetCountFailed:
    case SpatialStepKind::GetFormatFailed:
    case SpatialStepKind::FormatUnsupported: return hr;
    case SpatialStepKind::EmptyFormats:
    case SpatialStepKind::PostFormatStage: return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace detail

}  // namespace larp::hle::spatial_fallback

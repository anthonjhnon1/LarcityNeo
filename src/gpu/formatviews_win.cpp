#include "larp/gpu/formatviews.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>

#include "larp/core/log.h"
#include "larp/gpu/descriptor_host.h"
#include "larp/gpu/formats.h"
#include "larp/gpu/present_hooks.h"
#include "larp/gpu/resource.h"

namespace larp::gpu::formatviews {

namespace {

std::array<std::atomic<u64>, kCounts> g_count{};

std::mutex g_mu;
std::optional<detail::Answer> g_answer;
bool g_said = false;

N of(resource::CastCount n) noexcept {
  switch (n) {
    case resource::CastCount::Made: return N::Made;
    case resource::CastCount::Alive: return N::Alive;
    case resource::CastCount::AliveBytes: return N::AliveBytes;
    case resource::CastCount::AliveViewed: return N::AliveViewed;
    case resource::CastCount::NoCap: return N::NoCap;
    case resource::CastCount::Failed: return N::Failed;
    case resource::CastCount::TitleLists: return N::TitleLists;
  }
  return N::Made;
}

N of(descriptor::host::FormatCount n) noexcept {
  switch (n) {
    case descriptor::host::FormatCount::OtherFamily: return N::OtherFamily;
    case descriptor::host::FormatCount::Views: return N::Views;
    case descriptor::host::FormatCount::LeftShape: return N::LeftShape;
    case descriptor::host::FormatCount::LeftNotCastable: return N::LeftNotCastable;
  }
  return N::OtherFamily;
}

}  // namespace

namespace detail {

Answer ask(ID3D12Device* device) {
  if (device == nullptr) return {};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
  const bool ok = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof options));
  const bool relaxed = ok && options.RelaxedFormatCastingSupported != FALSE;
  ID3D12Device10* device10 = nullptr;
  if (FAILED(device->QueryInterface(__uuidof(ID3D12Device10), reinterpret_cast<void**>(&device10))))
    device10 = nullptr;
  const bool has_device10 = device10 != nullptr;
  if (device10 != nullptr && !relaxed) {
    device10->Release();
    device10 = nullptr;
  }
  return Answer{device10, relaxed, has_device10};
}

void reset() {
  {
    const std::lock_guard lock(g_mu);
    if (g_answer && g_answer->device != nullptr) g_answer->device->Release();
    g_answer.reset();
    g_said = false;
  }
  for (auto& c : g_count) c.store(0, std::memory_order_relaxed);
}

}  // namespace detail

ID3D12Device10* casting() {
  const auto host_device = present::present_hooks().host_device;
  ID3D12Device* const device = host_device != nullptr ? host_device() : nullptr;
  // No host: nothing asked, nothing said.
  if (device == nullptr) return nullptr;
  const std::lock_guard lock(g_mu);
  // Asked once (the Rust's Host::format_casting), kept for the process.
  if (!g_answer) g_answer = detail::ask(device);
  if (!g_said) {
    g_said = true;
    const bool relaxed_format_casting = g_answer->relaxed;
    const bool device10 = g_answer->device10;
    LARP_LOG(Info, "gpu",
             "format views: a texture shaders write in a format the pair table casts is made castable to the format it "
             "is read in, and the views placed at its memory in that format are views of it (without the host's "
             "answer: copied into a texture of their own)",
             LARP_KV(relaxed_format_casting), LARP_KV(device10));
  }
  return g_answer->device;
}

bool pair(u32 written, u32 read) noexcept { return std::ranges::contains(kCasts, std::pair<u32, u32>{written, read}); }

std::vector<u32> casts_for(u32 format, u32 flags, u32 samples, std::span<const u32> title) {
  constexpr u32 kDepth = 0x2;
  constexpr u32 kUnordered = 0x4;
  std::vector<u32> casts;
  if ((flags & kUnordered) != 0 && (flags & kDepth) == 0 && samples <= 1) {
    for (const auto& c : kCasts)
      if (c.first == format) casts.push_back(c.second);
  }
  for (const u32 t : title) {
    const u32 f = formats::pc_format(t);
    if (f != 0 && f != format && !std::ranges::contains(casts, f)) casts.push_back(f);
  }
  return casts;
}

void add(N n, u64 by) noexcept { g_count[static_cast<usize>(n)].fetch_add(by, std::memory_order_relaxed); }
void sub(N n, u64 by) noexcept { g_count[static_cast<usize>(n)].fetch_sub(by, std::memory_order_relaxed); }
u64 count(N n) noexcept { return g_count[static_cast<usize>(n)].load(std::memory_order_relaxed); }

void install() {
  resource::ResourceHooks r = resource::resource_hooks();
  r.formatviews_pair = [](u32 written, u32 read) { return pair(written, read); };
  r.formatviews_casts_for = [](u32 format, u32 flags, u32 samples, std::span<const u32> title) {
    return casts_for(format, flags, samples, title);
  };
  r.formatviews_casting = [] { return casting() != nullptr; };
  r.formatviews_add = [](resource::CastCount n, u64 by) { add(of(n), by); };
  r.formatviews_sub = [](resource::CastCount n, u64 by) { sub(of(n), by); };
  resource::set_resource_hooks(r);
  descriptor::host::HostHooks h = descriptor::host::host_hooks();
  h.formatviews_add = [](descriptor::host::FormatCount n, u64 by) { add(of(n), by); };
  descriptor::host::set_host_hooks(h);
}

}  // namespace larp::gpu::formatviews

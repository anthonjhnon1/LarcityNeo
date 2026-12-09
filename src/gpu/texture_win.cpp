#include "larp/gpu/texture.h"

#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstring>
#include <format>
#include <map>
#include <mutex>

#include "larp/core/log.h"
#include "larp/gpu/list.h"

namespace larp::gpu::texture {

namespace {

// The title memory of textures the host copied into, by address.
std::mutex g_mu;
std::map<u64, detail::Written> g_written_at;
std::atomic<u64> g_said{0};

}  // namespace

void host_written(resource::This resource) {
  const bool fresh = resource::note_host_written(resource);
  // Where its title memory is, for placed views the title reads that memory
  // through (placed_in_host_written).
  if (!fresh) return;
  const auto memory = resource::texture_memory(resource);
  if (!memory) return;
  const auto& [at, desc] = *memory;
  resource::Words words;
  static_assert(sizeof words == sizeof desc);
  std::memcpy(words.data(), &desc, sizeof words);
  const u64 bytes = resource::placed_bytes(words).value_or(0);
  if (at != nullptr && bytes > 0) {
    detail::keep(reinterpret_cast<u64>(at),
                 detail::Written{bytes, words[4], words[6], words[7], words[8], reinterpret_cast<usize>(resource)});
  }
}

void placed_in_host_written(u64 address, const resource::Words& desc) {
  const auto hit = detail::holding(address);
  if (!hit) return;
  const auto& [at, w] = *hit;
  if (g_said.fetch_add(1, std::memory_order_relaxed) >= 200) return;
  LARP_LOG_RATE(Debug, 200, 0, "gpu",
                "placed textures: a view lies in the memory of a texture the host copied into: its own host copy holds "
                "none of what the copy wrote (the first 200)",
                log_arg("view_address", std::format("{:#x}", address)), log_arg("view_offset", address - at),
                log_arg("view_width", desc[4]), log_arg("view_height", desc[6]),
                log_arg("view_layers_levels", std::format("{:#x}", desc[7])), log_arg("view_format", desc[8]),
                log_arg("copied_address", std::format("{:#x}", at)), log_arg("copied_bytes", w.bytes),
                log_arg("copied_width", w.width), log_arg("copied_height", w.height),
                log_arg("copied_layers_levels", std::format("{:#x}", w.layers_levels)), log_arg("copied_format", w.format));
}

bool host_wrote(usize resource) { return resource::host_wrote(reinterpret_cast<resource::This>(resource)); }

void forget(usize resource) {
  // Its memory may be given to other textures now.
  const std::lock_guard lock(g_mu);
  std::erase_if(g_written_at, [&](const auto& e) { return e.second.resource == resource; });
}

bool committed(const u8* at, usize len) noexcept {
  if (len == 0) return true;
  const auto [there, of] = detail::readable(reinterpret_cast<uptr>(at), len, true);
  return there == of;
}

void install() {
  list::ListHooks l = list::list_hooks();
  l.texture_host_written = [](list::This resource) { host_written(resource); };
  l.texture_committed = [](const u8* at, usize len) { return committed(at, len); };
  list::set_list_hooks(l);
  resource::ResourceHooks r = resource::resource_hooks();
  r.texture_forget = [](usize resource) { forget(resource); };
  r.texture_placed_in_host_written = [](u64 address, const resource::Words& desc) {
    placed_in_host_written(address, desc);
  };
  resource::set_resource_hooks(r);
}

namespace detail {

void keep(u64 at, const Written& w) {
  const std::lock_guard lock(g_mu);
  g_written_at.insert_or_assign(at, w);
}

std::optional<std::pair<u64, Written>> holding(u64 address) {
  const std::lock_guard lock(g_mu);
  auto it = g_written_at.upper_bound(address);
  if (it == g_written_at.begin()) return std::nullopt;
  --it;
  if (address >= it->first + it->second.bytes) return std::nullopt;
  return std::pair<u64, Written>(it->first, it->second);
}

// Not put to VirtualQuery, which walks the page tables to the end of a run
// (8.8 ms for one question in the title's 1.1 GB block): one question to the
// kernel for up to 256 pages at once (QueryWorkingSetEx, no walk); a page not
// in the working set may still be there, and a one-byte read through the
// kernel says. A page that is committed and may not be read counts as not
// there.
std::pair<usize, usize> readable(uptr at, usize len, bool all) noexcept {
  constexpr usize kPage = 4096;
  const usize first = at / kPage;
  const usize last = (len - 1 > UINTPTR_MAX - at ? UINTPTR_MAX : at + (len - 1)) / kPage;
  const usize of = last - first + 1;
  usize there = 0;
  PSAPI_WORKING_SET_EX_INFORMATION info[256];
  for (usize page = first; page <= last;) {
    const usize n = std::min<usize>(last - page + 1, 256);
    for (usize i = 0; i < n; ++i) {
      info[i] = {};
      info[i].VirtualAddress = reinterpret_cast<void*>((page + i) * kPage);
    }
    const bool asked =
        K32QueryWorkingSetEx(GetCurrentProcess(), info, static_cast<DWORD>(n * sizeof(PSAPI_WORKING_SET_EX_INFORMATION))) != 0;
    for (usize i = 0; i < n; ++i) {
      // Bit 0 of the answer: the page is in the working set.
      bool valid = asked && (info[i].VirtualAttributes.Flags & 1) != 0;
      if (!valid) {
        u8 byte = 0;
        SIZE_T done = 0;
        valid = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>((page + i) * kPage), &byte, 1, &done) != 0;
      }
      if (valid) {
        ++there;
      } else if (all) {
        return {there, of};
      }
    }
    page += n;
  }
  return {there, of};
}

u64 said() noexcept { return g_said.load(std::memory_order_relaxed); }

void reset() noexcept {
  const std::lock_guard lock(g_mu);
  g_written_at.clear();
  g_said.store(0, std::memory_order_relaxed);
}

}  // namespace detail

}  // namespace larp::gpu::texture

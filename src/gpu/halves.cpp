#include "larp/gpu/halves.h"

#include <algorithm>
#include <format>
#include <string>
#include <variant>

#include "larp/core/log.h"
#include "larp/shader/emit/emit.h"

namespace larp::gpu::halves {

namespace detail {

std::optional<u32> buffer_format(const descriptor::View& view) noexcept {
  std::optional<u32> format;
  if (const auto* s = std::get_if<descriptor::Shader>(&view)) {
    if (s->desc && (*s->desc)[1] == kBuffer) format = (*s->desc)[0];
  } else if (const auto* u = std::get_if<descriptor::Unordered>(&view)) {
    if (u->desc && (*u->desc)[1] == kBuffer) format = (*u->desc)[0];
  } else if (const auto* p = std::get_if<descriptor::Placed>(&view)) {
    if (p->resource[0] == kBuffer && p->desc[1] == kBuffer) format = p->desc[0];
  }
  if (format == 0u) return std::nullopt;
  return format;
}

std::optional<u32> unsigned_twin(u32 format) noexcept {
  switch (format) {
    // R16G16B16A16_FLOAT and _SINT: R16G16B16A16_UINT.
    case 10:
    case 14: return 12;
    // R16G16_FLOAT and _SINT: R16G16_UINT.
    case 34:
    case 38: return 36;
    // R16_FLOAT and _SINT: R16_UINT.
    case 54:
    case 59: return 57;
    default: return std::nullopt;
  }
}

std::string places(const shader::emit::HostShader& host) {
  std::string out = "[";
  for (usize i = 0; i < host.half_views.size(); ++i) {
    if (i > 0) out += ", ";
    out += std::format("({}, {})", host.half_views[i].first, host.half_views[i].second);
  }
  out += "]";
  return out;
}

}  // namespace detail

namespace {

// Said once: a program moves halves through a view the integers do not serve
// as the console's conversion would (`format` 0: not a typed buffer view).
void once(u32 format) {
  LARP_LOG_ONCE(Warn, "gpu",
                "16-bit halves: a program moves them as unsigned integers through a view that is no 16-bit float, "
                "signed or unsigned buffer view (format 0: not a typed buffer view): they are read and written "
                "unconverted, where the console converts them by the view's format",
                LARP_KV(format));
}

}  // namespace

std::optional<descriptor::View> twin(const descriptor::View& view) {
  const std::optional<u32> format = detail::buffer_format(view);
  if (!format) return std::nullopt;
  const std::optional<u32> unsigned_format = detail::unsigned_twin(*format);
  if (!unsigned_format) return std::nullopt;
  descriptor::View out = view;
  if (auto* s = std::get_if<descriptor::Shader>(&out)) {
    (*s->desc)[0] = *unsigned_format;
  } else if (auto* u = std::get_if<descriptor::Unordered>(&out)) {
    (*u->desc)[0] = *unsigned_format;
  } else if (auto* p = std::get_if<descriptor::Placed>(&out)) {
    p->desc[0] = *unsigned_format;
  } else {
    return std::nullopt;
  }
  return out;
}

std::optional<descriptor::View> looked(const descriptor::View* view) {
  const std::optional<u32> format = view != nullptr ? detail::buffer_format(*view) : std::nullopt;
  if (format) {
    if (std::ranges::contains(detail::kUnsigned, *format)) return std::nullopt;
    std::optional<descriptor::View> made = twin(*view);
    if (!made) once(*format);
    return made;
  }
  if (view != nullptr) once(0);
  return std::nullopt;
}

void translated(std::string_view hash, std::string_view stage, const shader::emit::HostShader& host) {
  if (host.half_views.empty()) return;
  const std::string places = detail::places(host);
  const u32 accesses = host.half_accesses;
  LARP_LOG(Debug, "gpu",
           "16-bit halves: the shader moves them through table views as unsigned integers (places: root parameter, "
           "dword)",
           LARP_KV(stage), LARP_KV(hash), LARP_KV(places), LARP_KV(accesses));
}

}  // namespace larp::gpu::halves

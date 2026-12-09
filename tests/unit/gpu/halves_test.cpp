// halves.rs: the unsigned twin of a 16-bit float or signed buffer view, and
// what a half place's view is taken as, over every format and view kind.
#include <array>
#include <optional>
#include <variant>

#include "check.h"
#include "larp/gpu/descriptor.h"
#include "larp/gpu/halves.h"
#include "larp/shader/emit/emit.h"

using namespace larp;
namespace hv = larp::gpu::halves;
namespace ds = larp::gpu::descriptor;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::array<u32, 10> desc10(u32 format, u32 dimension) {
  std::array<u32, 10> d{};
  d[0] = format;
  d[1] = dimension;
  d[2] = 0x40;
  d[5] = 7;
  return d;
}

ds::Placed placed(u32 format, u32 resource_dimension, u32 view_dimension) {
  ds::Placed p;
  p.unordered = true;
  p.resource[0] = resource_dimension;
  p.resource[3] = 0x1000;
  p.desc[0] = format;
  p.desc[1] = view_dimension;
  p.desc[12] = 0xdead;
  return p;
}

// The format the twin carries, from the table in halves.rs.
std::optional<u32> expected_twin(u32 format) {
  if (format == 10 || format == 14) return 12;
  if (format == 34 || format == 38) return 36;
  if (format == 54 || format == 59) return 57;
  return std::nullopt;
}

u32 format_of(const ds::View& v) {
  if (const auto* s = std::get_if<ds::Shader>(&v)) return (*s->desc)[0];
  if (const auto* u = std::get_if<ds::Unordered>(&v)) return (*u->desc)[0];
  return std::get<ds::Placed>(v).desc[0];
}

}  // namespace

TEST(gpu_halves_twins_of_every_format_and_view_kind) {
  bool ok = true;
  for (u32 format = 0; format < 256; ++format) {
    for (u32 dimension : {0u, 1u, 2u, 4u}) {
      const bool buffer = dimension == hv::detail::kBuffer && format != 0;
      const std::optional<u32> want = buffer ? expected_twin(format) : std::nullopt;
      const ds::View views[] = {
          ds::Shader{0x1234, desc10(format, dimension)},
          ds::Unordered{0x1234, 0x99, desc10(format, dimension)},
          placed(format, dimension, dimension),
      };
      for (const ds::View& v : views) {
        ok = ok && hv::detail::buffer_format(v) == (buffer ? std::optional<u32>(format) : std::nullopt);
        const auto t = hv::twin(v);
        ok = ok && t.has_value() == want.has_value();
        if (t) {
          // Only the format word changes.
          ds::View back = *t;
          if (auto* s = std::get_if<ds::Shader>(&back)) (*s->desc)[0] = format;
          if (auto* u = std::get_if<ds::Unordered>(&back)) (*u->desc)[0] = format;
          if (auto* p = std::get_if<ds::Placed>(&back)) p->desc[0] = format;
          ok = ok && format_of(*t) == *want && back == v && t->index() == v.index();
        }
        // looked: the unsigned formats as they are, a twin where there is
        // one, else nothing.
        const auto l = hv::looked(&v);
        ok = ok && l == t;
      }
    }
  }
  CK(ok);
  // A placed view of a texture resource with a buffer view word: no buffer.
  CK(!hv::detail::buffer_format(placed(10, 3, 1)));
  CK(!hv::detail::buffer_format(placed(10, 1, 3)));
  // Views with no description, constants and samplers: none.
  CK(!hv::twin(ds::Shader{1, std::nullopt}) && !hv::twin(ds::Unordered{1, 0, std::nullopt}));
  CK(!hv::twin(ds::Constant{0x1000, 256}) && !hv::twin(ds::Sampler{}) && !hv::twin(ds::ConsoleSampler{}));
  const ds::View constant = ds::Constant{0x1000, 256};
  CK(!hv::looked(&constant) && !hv::looked(nullptr));
  for (u32 u : hv::detail::kUnsigned) {
    const ds::View v = ds::Shader{1, desc10(u, 1)};
    CK(!hv::looked(&v) && !hv::detail::unsigned_twin(u));
  }
}

TEST(gpu_halves_translated_says_the_places) {
  shader::emit::HostShader host;
  CK(hv::detail::places(host) == "[]");
  hv::translated("h", "ps", host);
  host.half_views = {{1, 4}, {2, 0}};
  host.half_accesses = 9;
  CK(hv::detail::places(host) == "[(1, 4), (2, 0)]");
  hv::translated("h", "ps", host);
}

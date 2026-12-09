// refdiff's modes for the larp-gpu modules ported after the first leaves;
// tools/refdiff.cpp dispatches here (`gpu_run`). Each mode draws its cases
// from a splitmix64 stream the Rust harness (refdiff-rs, the file named at
// each mode) draws the same way, and prints the same lines.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/gpu/barriers.h"
#include "larp/gpu/bufobj.h"
#include "larp/gpu/descriptor_stage.h"
#include "larp/gpu/dof.h"
#include "larp/gpu/hdr.h"
#include "larp/gpu/hud_layout.h"
#include "larp/gpu/nvapi.h"
#include "larp/gpu/output_mode.h"
#include "larp/gpu/mips.h"
#include "larp/gpu/shadow.h"
#include "larp/gpu/shadow_back.h"
#include "larp/gpu/shadow_table.h"
#include "larp/gpu/ownedslab.h"
#include "larp/gpu/regions.h"
#include "larp/gpu/tdr.h"
#include "larp/gpu/texevents.h"

using namespace larp;

namespace {

struct Mix {
  u64 s;
  u64 next() {
    u64 z = (s += 0x9e37'79b9'7f4a'7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58'476d'1ce4'e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d0'49bb'1331'11ebull;
    return z ^ (z >> 31);
  }
  u32 below(u32 n) { return static_cast<u32>(next() % n); }
};

unsigned long long ull(u64 v) { return static_cast<unsigned long long>(v); }

void digits(Mix& m, std::string& out, u32 count) {
  for (u32 i = 0; i < count; ++i) out.push_back(static_cast<char>('0' + m.below(10)));
}

// A text that is a number as often as not.
std::string number_text(Mix& m) {
  std::string s;
  if (m.below(2) == 0) {
    if (m.below(4) == 0) s.push_back(' ');
    switch (m.below(4)) {
      case 1: s.push_back('-'); break;
      case 2: s.push_back('+'); break;
      default: break;
    }
    const u32 n = m.below(12);
    digits(m, s, n);
    if (m.below(2) == 0) {
      s.push_back('.');
      const u32 f = m.below(12);
      digits(m, s, f);
    }
    if (m.below(3) == 0) {
      s.push_back(m.below(2) == 0 ? 'e' : 'E');
      if (m.below(4) == 0) {
        static constexpr std::string_view kExp[] = {"38", "39", "-38", "-44", "-45", "-46", "-50", "37"};
        s += kExp[m.below(8)];
      } else {
        switch (m.below(3)) {
          case 1: s.push_back('-'); break;
          case 2: s.push_back('+'); break;
          default: break;
        }
        const u32 e = m.below(4);
        digits(m, s, e);
      }
    }
    if (m.below(8) == 0) s.push_back(' ');
  } else {
    static constexpr std::string_view kTok[] = {"0",   "1",   "5",        "9",   "00",  ".",        "e",   "E",
                                                "+",   "-",   " ",        "\t",  "inf", "nan",      "infinity", "INF",
                                                "NaN", "Infinity", "e-4", "e38", "150", "80",       "500", "1e4"};
    const u32 n = m.below(6);
    for (u32 i = 0; i < n; ++i) s += kTok[m.below(24)];
  }
  return s;
}

std::string word_text(Mix& m) {
  static constexpr std::string_view kTok[] = {"1",  "0",   "on",   "off", "true", "false", "yes", "no",
                                              "ON", "Off", "TRUE", " ",   "\t",   "\r\n",  "x",   "No"};
  std::string s;
  const u32 n = m.below(4);
  for (u32 i = 0; i < n; ++i) s += kTok[m.below(16)];
  return s;
}

f32 some_f32(Mix& m) {
  switch (m.below(8)) {
    case 0: return std::bit_cast<f32>(static_cast<u32>(m.next()));
    case 1: return 0.0f;
    case 2: return std::numeric_limits<f32>::infinity();
    case 3: return std::bit_cast<f32>(0x7fc0'0000u);  // Rust's f32::NAN
    case 4: return 100.0f;
    default: return static_cast<f32>(m.below(200'000)) / 64.0f;
  }
}

std::pair<u32, u32> size(Mix& m) {
  static constexpr u32 kW[] = {0, 1280, 1920, 2560, 3440, 3840, 5120, 16384};
  static constexpr u32 kH[] = {0, 360, 720, 1080, 1200, 1440, 1600, 2160};
  if (m.below(4) == 0) {
    const u32 w = m.below(20000);
    const u32 h = m.below(5000);
    return {w, h};
  }
  const u32 w = kW[m.below(8)];
  const u32 h = kH[m.below(8)];
  return {w, h};
}

std::string opt_bits(std::optional<f32> v) {
  if (!v) return "none";
  char text[16];
  std::snprintf(text, sizeof text, "%08x", std::bit_cast<u32>(*v));
  return text;
}

// `refdiff gpu-leaves <n>` (refdiff-rs gpu_leaves.rs): output_mode.h,
// hdr.h, hud_layout.h, tdr.h, nvapi.h, dof.h and ownedslab.h.
int gpu_leaves_cases(u64 n) {
  namespace om = gpu::output_mode;
  namespace hdr = gpu::hdr;
  namespace hud = gpu::hud_layout;
  namespace nv = gpu::nvapi;
  namespace dof = gpu::dof;
  namespace os = gpu::ownedslab;
  Mix m{2026};
  for (u64 c = 0; c < n; ++c) {
    std::optional<om::Size> selected, cap;
    if (m.below(4) == 0) selected = size(m);
    if (m.below(3) == 0) cap = size(m);
    const om::Size scene = size(m);
    std::vector<om::Size> overlays(m.below(4));
    for (auto& o : overlays) o = size(m);
    const auto [w, h] = om::detail::resolve(selected, cap, scene, overlays);
    std::printf("om %llu %u %u\n", ull(c), w, h);
  }
  for (u64 c = 0; c < n; ++c) {
    const std::string t = number_text(m);
    const auto parsed = hdr::detail::parse_f32(t);
    const std::optional<std::string_view> said = m.below(8) != 0 ? std::optional<std::string_view>(t) : std::nullopt;
    const f32 pw = hdr::detail::paper_white_of(said);
    const f32 a = some_f32(m);
    const f32 b = some_f32(m);
    const f32 d = some_f32(m);
    const auto l = hdr::detail::luminance(a, b, d, said);
    std::printf("f32 %llu %s %08x %08x %08x %08x\n", ull(c), opt_bits(parsed).c_str(), std::bit_cast<u32>(pw),
                std::bit_cast<u32>(l[0]), std::bit_cast<u32>(l[1]), std::bit_cast<u32>(l[2]));
  }
  for (u64 c = 0; c < n; ++c) {
    const std::string t = word_text(m);
    const std::optional<std::string_view> said = m.below(8) != 0 ? std::optional<std::string_view>(t) : std::nullopt;
    const auto b = nv::detail::parse_env_bool(t);
    std::printf("on %llu %d %d %s\n", ull(c), hdr::asked_on(t) ? 1 : 0, hud::detail::virtual_hud_said(said) ? 1 : 0,
                !b ? "none" : *b ? "true" : "false");
  }
  for (u64 c = 0; c < n; ++c) {
    const auto output = size(m);
    const bool edges = m.below(2) == 0;
    f32 scale;
    switch (m.below(8)) {
      case 0: scale = std::bit_cast<f32>(static_cast<u32>(m.next())); break;
      case 1: scale = 1.0f; break;
      case 2: scale = 0.5f; break;
      case 3: scale = 1.5f; break;
      default: scale = 0.4f + static_cast<f32>(m.below(1300)) / 1000.0f; break;
    }
    f64 asked;
    switch (m.below(6)) {
      case 0: asked = std::bit_cast<f64>(m.next()); break;
      case 1: asked = std::numeric_limits<f64>::quiet_NaN(); break;
      case 2: asked = 1.0; break;
      default: asked = static_cast<f64>(m.below(3000)) / 1000.0; break;
    }
    const f32 stored = hud::detail::scale_of(asked);
    const bool minimap = m.below(2) == 0;
    hud::Viewport original;
    original.top_left_x = static_cast<f32>(m.below(4000));
    original.top_left_y = static_cast<f32>(m.below(2200));
    original.width = static_cast<f32>(m.below(4000));
    original.height = static_cast<f32>(m.below(2200));
    original.min_depth = 0.0f;
    original.max_depth = 1.0f;
    const auto vs = hud::virtual_size(output, edges, scale);
    const auto vp = hud::detail::viewport_on(original, minimap, output, edges, stored);
    std::printf("vs %llu ", ull(c));
    if (vs)
      std::printf("%u %u", vs->first, vs->second);
    else
      std::printf("none");
    std::printf(" %08x ", std::bit_cast<u32>(stored));
    if (vp)
      std::printf("%08x %08x %08x %08x %08x %08x\n", std::bit_cast<u32>(vp->top_left_x),
                  std::bit_cast<u32>(vp->top_left_y), std::bit_cast<u32>(vp->width), std::bit_cast<u32>(vp->height),
                  std::bit_cast<u32>(vp->min_depth), std::bit_cast<u32>(vp->max_depth));
    else
      std::printf("none\n");
  }
  for (const std::optional<u32> level :
       {std::optional<u32>(), std::optional<u32>(0u), std::optional<u32>(1u), std::optional<u32>(2u),
        std::optional<u32>(3u), std::optional<u32>(4u), std::optional<u32>(~0u)}) {
    gpu::tdr::Tdr t;
    t.level = level;
    t.delay = 60;
    const char* const warning = t.warning();
    std::printf("tdr %s [%s]\n", gpu::tdr::detail::shown(level).c_str(), warning != nullptr ? warning : "");
  }
  std::printf("nv [%s] [%s] [%s]\n", nv::detail::status_of(std::nullopt, false).c_str(),
              nv::detail::status_of(std::nullopt, true).c_str(),
              nv::detail::status_of(std::string("cvv: 8192 MiB"), true).c_str());
  for (u64 c = 0; c < n; ++c) {
    u64 x;
    switch (m.below(4)) {
      case 0: x = m.next(); break;
      case 1: {
        const u64 v = m.next();
        x = v >> m.below(64);
        break;
      }
      case 2: x = ~u64{0} - m.below(70000); break;
      default: x = m.below(1u << 20); break;
    }
    u64 y;
    switch (m.below(4)) {
      case 0: y = m.next(); break;
      case 1: {
        const u64 v = m.next();
        y = v >> m.below(64);
        break;
      }
      case 2: y = u64{m.below(40)} << 16; break;
      default: y = m.below(1u << 25); break;
    }
    const u64 zv = m.next();
    const u64 z = zv >> m.below(64);
    const auto text = [](std::optional<std::pair<u64, u64>> f) {
      if (!f) return std::string("none");
      return std::to_string(f->first) + ":" + std::to_string(f->second);
    };
    const auto hs = nv::detail::heap_size_bytes(x);
    std::printf("sz %llu %s %d %s %s %d %d\n", ull(c), hs ? std::to_string(*hs).c_str() : "none",
                nv::has_expanded_bar(y) ? 1 : 0, text(os::detail::fit(y, x)).c_str(),
                text(os::detail::fit(y, y >> 3)).c_str(), os::detail::may_grow(x, y, z) ? 1 : 0,
                os::detail::may_grow(y, z, y >> 3) ? 1 : 0);
  }
  const auto programs = dof::programs();
  for (usize i = 0; i < programs.size(); ++i) {
    const auto& p = programs[i];
    std::printf("dof %zu %.*s %.*s %.*s %u\n", i, static_cast<int>(p.hash.size()), p.hash.data(),
                static_cast<int>(p.stage.size()), p.stage.data(), static_cast<int>(p.name.size()), p.name.data(),
                static_cast<u32>(p.role));
  }
  for (u64 c = 0; c < n; ++c) {
    std::string hash;
    if (m.below(3) == 0) {
      for (int i = 0; i < 16; ++i) hash.push_back("0123456789abcdef"[m.below(16)]);
    } else {
      hash = std::string(programs[m.below(static_cast<u32>(programs.size()))].hash);
    }
    switch (m.below(6)) {
      case 0: {
        // Rust evaluates the assigned value before the place it goes to.
        const char digit = "0123456789abcdefABCDEF"[m.below(22)];
        hash[m.below(16)] = digit;
        break;
      }
      case 1: hash.resize(m.below(16)); break;
      case 2:
        for (char& ch : hash)
          if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        break;
      default: break;
    }
    const dof::Program* const found = dof::program(hash);
    if (found != nullptr)
      std::printf("dp %llu %zu\n", ull(c), static_cast<usize>(found - programs.data()));
    else
      std::printf("dp %llu none\n", ull(c));
  }
  // Copies placed and let go: the heap and offset of each, and the counts.
  static os::detail::Counts counts;
  os::detail::Slabs<u32> slabs{&counts, std::nullopt};
  std::map<u64, std::vector<os::Placed>> alive;
  std::vector<os::Placed> forever;
  for (u64 c = 0; c < n * 4; ++c) {
    alive.erase(c);
    u64 bytes;
    switch (m.below(8)) {
      case 0: bytes = u64{m.below(3)} * (os::kLargest + 1) / 2; break;
      case 1: bytes = os::kLargest - m.below(3); break;
      case 2: bytes = 1 + u64{m.below(1u << 20)}; break;
      default: bytes = 1 + u64{m.below(200'000)}; break;
    }
    const bool refuse = m.below(50) == 0;
    std::optional<u64> life;
    switch (m.below(16)) {
      case 0: break;
      case 1: life = 1 + u64{m.below(20'000)}; break;
      default: life = 1 + u64{m.below(400)}; break;
    }
    auto placed = slabs.place(bytes, [&]() -> std::optional<u32> {
      if (refuse) return std::nullopt;
      return static_cast<u32>(c);
    });
    if (placed) {
      std::printf("sl %llu %u %llu", ull(c), placed->heap, ull(placed->at));
      if (life)
        alive[c + *life].push_back(std::move(placed->placed));
      else if (forever.size() < 64)
        forever.push_back(std::move(placed->placed));
      else
        placed.reset();
    } else {
      std::printf("sl %llu none", ull(c));
    }
    placed.reset();
    std::printf(" %llu %llu\n", ull(counts.live.load()), ull(counts.kept.load()));
  }
  alive.clear();
  forever.clear();
  return 0;
}


constexpr u32 kSyncBits[11] = {0x1, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80, 0x200, 0x400, 0x800, 0x1000};
constexpr u32 kAccessBits[14] = {0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x10000};

u32 sync_value(Mix& m) {
  namespace br = gpu::barriers;
  switch (m.below(7)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return kSyncBits[m.below(11)];
    case 3: return static_cast<u32>(m.next()) & br::detail::kSyncImage;
    case 4: return static_cast<u32>(m.next());
    case 5: return 0x800 | kSyncBits[m.below(11)];
    default: {
      const u32 a = kSyncBits[m.below(11)];
      const u32 b = kSyncBits[m.below(11)];
      return a | b;
    }
  }
}

u32 access_value(Mix& m) {
  namespace br = gpu::barriers;
  switch (m.below(8)) {
    case 0: return 0;
    case 1: return br::kAccessNoAccess;
    case 2: return kAccessBits[m.below(14)];
    case 3: return static_cast<u32>(m.next()) & br::detail::kAccessImage;
    case 4: return static_cast<u32>(m.next());
    case 5: return 0x200 | kAccessBits[m.below(14)];
    case 6: return br::kAccessNoAccess | kAccessBits[m.below(14)];
    default: {
      const u32 a = kAccessBits[m.below(14)];
      const u32 b = kAccessBits[m.below(14)];
      return a | b;
    }
  }
}

u32 layout_value(Mix& m) {
  static constexpr u32 kSome[24] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 17, 18, 19, 20, 21, 22, 23, 24, 31, 32, ~0u};
  if (m.below(16) == 0) return static_cast<u32>(m.next());
  return kSome[m.below(24)];
}

u32 state_value(Mix& m) {
  static constexpr u32 kSome[16] = {0,     0x4,   0x8,    0x10,   0x20,       0x40,  0x80,  0xc0,
                                    0x400, 0x800, 0x1000, 0x2000, 0x100'0000, 0xac3, 0x8c0, 0xe0};
  switch (m.below(4)) {
    case 0: return 1u << m.below(32);
    case 1: {
      const u32 a = 1u << m.below(32);
      const u32 b = 1u << m.below(32);
      return a | b;
    }
    case 2: return static_cast<u32>(m.next());
    default: return kSome[m.below(16)];
  }
}

void texture_line(const gpu::barriers::Texture& t) {
  std::printf("%x,%x %x,%x %x,%x %llx %x.%x.%x.%x.%x.%x %u", t.sync[0], t.sync[1], t.access[0], t.access[1], t.layout[0],
              t.layout[1], ull(reinterpret_cast<usize>(t.resource)), t.sub[0], t.sub[1], t.sub[2], t.sub[3], t.sub[4],
              t.sub[5], t.flags);
}

// `refdiff gpu-barriers <n>` (refdiff-rs gpu_barriers.rs): barriers.h and
// layouts.h without a host: a side of a title entry, the layouts of states,
// the brackets, the global barriers' tests, the waits, and title calls read
// (buffer groups, texture entries that name no object, what is not read).
int gpu_barriers_cases(u64 n) {
  namespace br = gpu::barriers;
  using br::detail::BufferRecord;
  using br::detail::Group;
  using br::detail::TextureRecord;
  Mix m{1661};
  static constexpr u32 kCopies[4] = {br::kAccessCopyDest, br::kAccessShaderResource, br::kAccessCopySource,
                                     br::kAccessCommon};
  for (u64 c = 0; c < n; ++c) {
    const u32 layout = layout_value(m);
    const u32 access = access_value(m);
    const u32 sync = sync_value(m);
    const bool du = m.below(2) == 0;
    const br::Side s = br::side(layout, access, sync, du);
    const u32 state = state_value(m);
    const u32 copy = kCopies[m.below(4)];
    std::printf("side %llu %x %x %x %x %x %d %d\n", ull(c), s.layout, s.access, s.sync, br::made_in(layout, du),
                br::state_layout(state), br::detail::holds(layout, copy) ? 1 : 0,
                br::detail::written_layout(layout) ? 1 : 0);
  }
  for (u64 c = 0; c < n; ++c) {
    const usize texture = static_cast<usize>(m.next());
    std::array<u32, 6> sub{};
    for (u32& s : sub) s = m.below(4) == 0 ? ~0u : m.below(16);
    const u32 layout = layout_value(m);
    const u32 access = kCopies[m.below(4)];
    const auto both = br::around(reinterpret_cast<ID3D12Resource*>(texture), sub, layout, access);
    std::printf("around %llu ", ull(c));
    texture_line(both[0]);
    std::printf(" | ");
    texture_line(both[1]);
    std::printf("\n");
  }
  for (u64 c = 0; c < n; ++c) {
    br::Global g{};
    g.sync[0] = sync_value(m);
    g.sync[1] = sync_value(m);
    g.access[0] = access_value(m);
    g.access[1] = access_value(m);
    std::printf("global %llu %d %d %d\n", ull(c), g.orders_indirect() ? 1 : 0, g.global_takes() ? 1 : 0,
                g.known() ? 1 : 0);
  }
  int i = 0;
  for (const auto w : {gpu::list::Wait::ClampAfter, gpu::list::Wait::CopyBefore, gpu::list::Wait::CopyBetween,
                       gpu::list::Wait::CopyAfter}) {
    const br::Global g = br::detail::wait_global(w);
    std::printf("wait %d %x,%x %x,%x\n", i++, g.sync[0], g.sync[1], g.access[0], g.access[1]);
  }
  br::detail::Read read_into;
  for (u64 c = 0; c < n; ++c) {
    // The groups of one call: buffer and texture records, and what is not read.
    u32 count;
    switch (m.below(12)) {
      case 0: count = 0; break;
      case 1: count = 300; break;
      default: count = 1 + m.below(5); break;
    }
    const bool null_groups = m.below(24) == 0;
    std::vector<std::vector<BufferRecord>> buffers(count);
    std::vector<std::vector<TextureRecord>> textures(count);
    std::vector<Group> groups(count);
    static constexpr u32 kKinds[6] = {br::detail::kGroupBuffer, br::detail::kGroupBuffer, br::detail::kGroupBuffer,
                                      br::detail::kGroupTexture, 0, 3};
    static const u64 kNothing = 0;
    for (u32 g = 0; g < count; ++g) {
      const u32 kind = kKinds[m.below(6)];
      u32 records;
      switch (m.below(12)) {
        case 0: records = 0; break;
        case 1: records = 2000; break;
        default: records = 1 + m.below(6); break;
      }
      const bool null_records = m.below(16) == 0;
      const u32 made = records < 6 ? records : 6;
      for (u32 r = 0; r < made; ++r) {
        BufferRecord b{};
        b.sync[0] = sync_value(m);
        b.sync[1] = sync_value(m);
        b.access[0] = access_value(m);
        b.access[1] = access_value(m);
        b.resource = 0x1000;
        b.size = ~u64{0};
        TextureRecord t{};
        t.sync = b.sync;
        t.access = b.access;
        t.layout[0] = layout_value(m);
        t.layout[1] = layout_value(m);
        t.sub = br::kWhole;
        buffers[g].push_back(b);
        textures[g].push_back(t);
      }
      const u8* ptr = nullptr;
      if (!null_records) {
        // (A group of no records still names memory: the count refuses it.)
        if (made == 0)
          ptr = reinterpret_cast<const u8*>(&kNothing);
        else if (kind == br::detail::kGroupTexture)
          ptr = reinterpret_cast<const u8*>(textures[g].data());
        else
          ptr = reinterpret_cast<const u8*>(buffers[g].data());
      }
      groups[g] = Group{kind, records, ptr};
    }
    static const Group kNoGroups{};
    const u8* const all =
        null_groups ? nullptr : reinterpret_cast<const u8*>(groups.empty() ? &kNoGroups : groups.data());
    br::detail::read(count, all, read_into);
    read_into.widen();
    read_into.host_access();
    std::printf("read %llu %u %u %d %u %u %u", ull(c), read_into.dropped[0], read_into.dropped[1],
                read_into.orders_indirect ? 1 : 0, read_into.widened, read_into.any_access, read_into.refused);
    for (const br::Global& g : read_into.kept) std::printf(" %x,%x,%x,%x", g.sync[0], g.sync[1], g.access[0], g.access[1]);
    std::printf("\n");
  }
  return 0;
}

// A range of title memory: mostly small ones close together, some large,
// some at the top of the address space.
std::pair<u64, u64> stage_span(Mix& m) {
  const u32 kind = m.below(8);
  u64 from = 0;
  switch (kind) {
    case 0: from = m.next(); break;
    case 1: from = ~u64{0} - m.below(1u << 12); break;
    case 2:
    case 3: {
      const u64 base = m.below(1u << 20);
      from = base << m.below(16);
      break;
    }
    default: from = 0x1'0000'0000ull + m.below(1u << 16); break;
  }
  const u32 bits = m.below(kind < 2 ? 64 : 24);
  u64 len = m.next() >> (63 - bits);
  const u64 least = m.below(3);
  if (len < least) len = least;
  return {from, from + len < from ? ~u64{0} : from + len};
}

std::string stage_opt(const std::optional<u32>& v) { return v ? std::to_string(*v) : std::string("-"); }

// `refdiff gpu-stage <n>` (refdiff-rs gpu_stage.rs): descriptor_stage.h
// without a host: the index of ranges, the words a record carries, the order
// of lists with what ended a number, and the log of changes.
int gpu_stage_cases(u64 n) {
  namespace st = gpu::descriptor::stage;
  using gpu::descriptor::Record;
  using st::detail::Carried;
  using st::detail::Ranged;
  Mix m{2606};
  Ranged<u32, u32> small;
  Ranged<u64, u32> wide;
  st::detail::Order<u32> order;
  std::vector<u64> lives;
  u32 ended = 0;
  for (u64 c = 0; c < n; ++c) {
    std::printf("%llu ", ull(c));
    switch (m.below(9)) {
      case 0: {
        const u32 id = m.below(96);
        const u32 with = m.below(1000);
        const auto [from, to] = stage_span(m);
        const usize cls = Ranged<u32, u32>::class_of(from, to);
        const auto [first, last] = Ranged<u32, u32>::blocks(cls, from, to);
        const auto was = small.insert(id, with, from, to);
        std::printf("ins %u %llx %llx c%llu %llx %llx was %s", id, ull(from), ull(to), ull(cls), ull(first), ull(last),
                    stage_opt(was).c_str());
        break;
      }
      case 1: {
        const u64 low = m.below(96);
        const u64 id = low << m.below(40);
        const u32 with = m.below(1000);
        const auto [from, to] = stage_span(m);
        const auto was = wide.insert(id, with, from, to);
        std::printf("wins %llx %llx %llx was %s", ull(id), ull(from), ull(to), stage_opt(was).c_str());
        break;
      }
      case 2: {
        const u32 id = m.below(96);
        const auto was = small.remove(id);
        const u64 low = m.below(96);
        const u64 wid = low << m.below(40);
        const auto wwas = wide.remove(wid);
        std::printf("rem %u %s %llx %s", id, stage_opt(was).c_str(), ull(wid), stage_opt(wwas).c_str());
        break;
      }
      case 3: {
        auto [start, end] = stage_span(m);
        const u64 least = start + 1 < start ? ~u64{0} : start + 1;
        if (end < least) end = least;
        if (start < end) {
          std::vector<std::pair<u64, u32>> met;
          auto counts = small.meeting(start, end, [&met](u32 id, const u32& with) { met.emplace_back(id, with); });
          std::printf("meet %llx %llx %llu %llu", ull(start), ull(end), ull(counts.first), ull(counts.second));
          for (const auto& [id, with] : met) std::printf(" %llu:%u", ull(id), with);
          met.clear();
          counts = wide.meeting(start, end, [&met](u64 id, const u32& with) { met.emplace_back(id, with); });
          std::printf(" | %llu %llu", ull(counts.first), ull(counts.second));
          for (const auto& [id, with] : met) std::printf(" %llx:%u", ull(id), with);
        } else {
          std::printf("meet none");
        }
        break;
      }
      case 4: {
        const u32 i = static_cast<u32>(m.next());
        const u32 generation = static_cast<u32>(m.next());
        Record r{i, generation, {}};
        const u32 kind = m.below(3);
        const u64 a = m.next();
        const u32 b = static_cast<u32>(m.next());
        const u32 pos = m.below(1u << 15);
        switch (kind) {
          case 0: r.carried = st::detail::carried_words(r, Carried{0, b, a, pos}); break;
          case 1: r.carried = st::detail::entry_words(r, b, static_cast<u32>(a)); break;
          default: r.carried = st::detail::bytes_words(r, a, b); break;
        }
        const auto w = r.carried;
        std::printf("words %u %x %x %x %x %x", kind, w[0], w[1], w[2], w[3], w[4]);
        for (int round = 0; round < 2; ++round) {
          const auto e = st::detail::carried_entry(r);
          const auto y = st::carried_bytes(r);
          std::printf(" e ");
          if (e)
            std::printf("%x/%x", e->first, e->second);
          else
            std::printf("-");
          std::printf(" y ");
          if (y)
            std::printf("%llx/%x", ull(y->first), y->second);
          else
            std::printf("-");
          const u32 which = m.below(6);
          const u32 bit = m.below(32);
          if (which < 5)
            r.carried[which] ^= u32{1} << bit;
          else
            r.i ^= u32{1} << bit;
        }
        const u64 word = m.next();
        const u64 key = word >> m.below(40);
        std::printf(" a %d", st::detail::answers(key, static_cast<u32>(key >> 32) & 0x7fff'ffffu) ? 1 : 0);
        break;
      }
      case 5: {
        order.serial += 1;
        order.live.insert(order.serial);
        lives.push_back(order.serial);
        std::printf("live %llu", ull(order.serial));
        break;
      }
      case 6: {
        if (lives.empty()) {
          std::printf("end none");
          break;
        }
        usize at = m.below(static_cast<u32>(lives.size()));
        if (m.below(3) != 0) at = 0;
        const u64 serial = lives[at];
        lives.erase(lives.begin() + static_cast<std::ptrdiff_t>(at));
        order.live.erase(serial);
        const std::vector<u32> ready = order.ready();
        std::printf("end %llu waiting %llu", ull(serial), ull(order.ended.size()));
        for (const u32 id : ready) std::printf(" %u", id);
        break;
      }
      case 7: {
        const u32 count = 1 + m.below(4);
        const u64 stamp = order.serial;
        for (u32 k = 0; k < count; ++k) order.ended.emplace_back(stamp, ++ended);
        const std::vector<u32> ready = order.ready();
        std::printf("retire %u at %llu waiting %llu", count, ull(stamp), ull(order.ended.size()));
        for (const u32 id : ready) std::printf(" %u", id);
        break;
      }
      default: {
        const u32 burst = m.below(400) == 0 ? 3000 : m.below(3);
        for (u32 k = 0; k < burst; ++k) {
          const auto [start, end] = stage_span(m);
          st::changed(start, end);
        }
        const u64 seq = st::seq();
        const u64 back = m.below(6000);
        const u64 after = seq > back ? seq - back : 0;
        const u64 upto = after + m.below(64);
        const auto within = st::changes_in(after, upto);
        std::printf("log %llu %llu %llu ", ull(seq), ull(after), ull(upto));
        if (!within) {
          std::printf("lost");
        } else {
          u64 sum = 0;
          for (const auto& [start, end] : *within) sum = sum * 31 + (start ^ std::rotl(end, 17));
          std::printf("%llu %llx", ull(within->size()), ull(sum));
        }
        const auto range = stage_span(m);
        const u64 stamp_back = m.below(5000);
        const u64 stamp = seq > stamp_back ? seq - stamp_back : 0;
        std::printf(" met %d", st::met_since(stamp, range) ? 1 : 0);
        break;
      }
    }
    std::printf("\n");
  }
  return 0;
}

u32 tx_extent(Mix& m) {
  if (m.below(4) == 0) return 1 + m.below(300);
  const u32 p = u32{1} << m.below(12);
  const u32 adj = m.below(3);
  const u32 v = p + adj;
  return v > 1 ? v - 1 : 1;
}

tex::Desc tx_desc(Mix& m) {
  static constexpr u32 kSwizzles[16] = {0, 1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 23, 24, 25, 26, 27};
  static constexpr u32 kElements[5] = {1, 2, 4, 8, 16};
  tex::Desc d;
  switch (m.below(6)) {
    case 0: d.dimension = tex::Dimension::Tex1d; break;
    case 1: d.dimension = tex::Dimension::Tex3d; break;
    default: d.dimension = tex::Dimension::Tex2d; break;
  }
  d.width = tx_extent(m);
  d.height = d.dimension == tex::Dimension::Tex1d ? 1 : tx_extent(m);
  d.depth = m.below(3) == 0 ? 1 + m.below(8) : 1;
  const u32 most = static_cast<u32>(std::bit_width(d.width > d.height ? d.width : d.height));
  d.mips = m.below(8) == 0 ? m.below(18) : 1 + m.below(most);
  d.element_bytes = kElements[m.below(5)];
  d.block = m.below(3) == 0 ? 4 : 1;
  d.samples = m.below(12) == 0 ? u32{1} << m.below(4) : 1;
  const u32 range = m.below(6) == 0 ? 16 : 7;
  d.swizzle = tex::Swizzle{kSwizzles[m.below(range)]};
  return d;
}

u32 tx_view_dimension(Mix& m) {
  static constexpr u32 kDims[8] = {4, 4, 5, 8, 9, 10, 2, 3};
  if (m.below(10) == 0) return m.below(12);
  return kDims[m.below(8)];
}

gpu::resource::Words tx_key(Mix& m) {
  static constexpr u32 kAlign[2] = {0, 0x10000};
  static constexpr u32 kFormats[3] = {28, 71, 77};
  gpu::resource::Words k{};
  k[0] = 3;
  k[2] = kAlign[m.below(2)];
  k[4] = u32{1} << m.below(13);
  k[5] = m.below(40) == 0 ? 1 : 0;
  k[6] = u32{1} << m.below(13);
  const u32 levels = 1 + m.below(13);
  k[7] = levels << 16 | (1 + m.below(3));
  k[8] = kFormats[m.below(3)];
  k[9] = 1;
  return k;
}

u32 tx_bits(f32 v) {
  u32 bits = 0;
  std::memcpy(&bits, &v, 4);
  return bits;
}

// `refdiff gpu-texevents <n>` (refdiff-rs gpu_texevents.rs): texevents.h
// without a host or a registry: the runs of a layout from a first level and
// what a shape holds, runs joined and hashed, whole pages and size classes,
// a view's levels moved, and the comparisons of two views.
int gpu_texevents_cases(u64 n) {
  namespace tx = gpu::texevents;
  Mix m{4910};
  for (u64 c = 0; c < n; ++c) {
    std::printf("%llu ", ull(c));
    const tex::Desc d = tx_desc(m);
    const u32 first = m.below(m.below(6) == 0 ? 20 : 6);
    const bool handle = m.below(4) == 0;
    const bool unaligned = m.below(2) == 0;
    const auto layout = tex::Layout::make(d);
    if (!layout) {
      std::printf("layout x");
    } else {
      std::printf("layout %llu %u %llu %u", ull(layout->size), layout->slices, ull(layout->slice_size), first);
      if (const auto r = tx::detail::runs(*layout, first)) {
        std::printf(" runs %llu", ull(r->size()));
        for (usize i = 0; i < r->size() && i < 3; ++i) std::printf(" %llu+%llu", ull((*r)[i].first), ull((*r)[i].second));
      } else {
        std::printf(" runs -");
      }
      if (const auto h = tx::detail::held_levels(*layout, first, handle, unaligned))
        std::printf(" held %u %u %llu", h->base, h->held, ull(h->size));
      else
        std::printf(" held -");
    }
    const u32 count = m.below(6);
    std::vector<std::pair<u64, u64>> all;
    for (u32 i = 0; i < count; ++i) {
      const u64 at = m.below(4096);
      const u64 len = m.below(700);
      all.emplace_back(at, len);
    }
    const auto joined = tx::detail::union_runs(all);
    std::vector<u8> bytes(4800);
    const u64 seed = m.next();
    for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>(static_cast<u8>(seed >> (i % 57)) ^ static_cast<u8>(i));
    const bool whole = m.below(3) == 0;
    std::vector<std::pair<u64, u64>> hashed = joined;
    if (whole) hashed = {{0, m.below(4800)}};
    const auto hash = tx::detail::hash_runs(bytes, hashed);
    std::printf(" | union %llu", ull(joined.size()));
    for (const auto& [at, len] : joined) std::printf(" %llu+%llu", ull(at), ull(len));
    std::printf(" %02x%02x%02x%02x", hash[0], hash[1], hash[2], hash[3]);
    const u64 word = m.next();
    u64 start = word >> m.below(50);
    const u64 word2 = m.next();
    const u64 add = word2 >> (20 + m.below(40));
    u64 end = start + add < start ? ~u64{0} : start + add;
    if (end > ~u64{0} - 0x1000) end = ~u64{0} - 0x1000;
    if (start > ~u64{0} - 0x2000) start = ~u64{0} - 0x2000;
    const u64 word3 = m.next();
    const u64 size = word3 >> (30 + m.below(30));
    std::printf(" pages %llu class %llu", ull(tx::detail::whole_pages(start, end)), ull(tx::detail::size_class(size)));

    std::array<u32, 10> w{};
    w[0] = 28;
    w[1] = tx_view_dimension(m);
    w[4] = m.below(8) == 0 ? static_cast<u32>(m.next()) : m.below(14);
    switch (m.below(6)) {
      case 0: w[5] = ~u32{0}; break;
      case 1: w[5] = static_cast<u32>(m.next()); break;
      default: w[5] = m.below(14); break;
    }
    for (usize at = 6; at < 10; ++at) {
      static constexpr u32 kOdd[6] = {0x8000'0000, 0x7fc0'0000, 0xff80'0000, 0x7f80'0000, 0xffc0'0000, 0xbf80'0000};
      switch (m.below(5)) {
        case 0: w[at] = tx_bits(static_cast<f32>(m.below(14))); break;
        case 1: w[at] = tx_bits(static_cast<f32>(m.below(1400)) / 100.0f); break;
        case 2: w[at] = kOdd[m.below(6)]; break;
        case 3: w[at] = 0; break;
        default: w[at] = static_cast<u32>(m.next()); break;
      }
    }
    const u32 base = m.below(m.below(10) == 0 ? 40 : 8);
    const u32 held = base + m.below(4);
    const u32 levels = m.below(15);
    const bool moved = tx::detail::from_level(w, base, held, levels);
    std::printf(" | level %d %x %x %x %x %x %x", moved ? 1 : 0, w[4], w[5], w[6], w[7], w[8], w[9]);

    const gpu::resource::Words old_key = tx_key(m);
    gpu::resource::Words new_key = old_key;
    if (m.below(4) == 0) new_key = tx_key(m);
    if (m.below(2) == 0) {
      const u32 shift = m.below(5);
      u32 key_levels = new_key[7] >> 16;
      key_levels = key_levels > shift ? key_levels - shift : 0;
      const u32 least = m.below(8) == 0 ? 0 : 1;
      if (key_levels < least) key_levels = least;
      new_key[7] = key_levels << 16 | (new_key[7] & 0xFFFF);
      new_key[4] = (new_key[4] >> shift) > 1 ? new_key[4] >> shift : 1;
      const u32 least_height = m.below(8) != 0 ? 1 : 0;
      new_key[6] = (new_key[6] >> shift) > least_height ? new_key[6] >> shift : least_height;
    }
    if (m.below(12) == 0) {
      const u32 at = m.below(14);
      new_key[at] ^= u32{1} << m.below(32);
    }
    std::array<u32, 10> old{};
    old[0] = 28;
    old[1] = tx_view_dimension(m);
    old[4] = m.below(m.below(8) == 0 ? 40 : 6);
    old[6] = m.below(3);
    old[7] = 1 + m.below(3);
    std::array<u32, 16> fresh{};
    std::copy(old.begin(), old.end(), fresh.begin());
    if (m.below(3) == 0) fresh[4] = m.below(m.below(8) == 0 ? 40 : 6);
    if (m.below(6) == 0) {
      const u32 at = m.below(10);
      fresh[at] += 1 + m.below(3);
    }
    std::printf(" | same %d %d\n", tx::detail::same_texture(old_key, old, new_key, fresh) ? 1 : 0,
                tx::detail::same_but_place(old_key, old, new_key, fresh) ? 1 : 0);
  }
  return 0;
}

void sh_ranges(const std::vector<gpu::shadow::Range>& ranges) {
  std::printf(" %llu", ull(ranges.size()));
  for (const auto& [a, b] : ranges) std::printf(" %llu:%llu", ull(a), ull(b));
}

u32 sh_fold(const std::vector<u8>& bytes) {
  u32 h = 0x811c9dc5u;
  for (const u8 b : bytes) h = (h ^ b) * 0x01000193u;
  return h;
}

// `refdiff gpu-shadow <n>` (refdiff-rs gpu_shadow.rs): shadow.h's helpers with
// no host: the element grid, the pieces of a copy, ranges joined and cut out,
// windows, what the card changed and its merge, pending ranges and flights.
int gpu_shadow_cases(u64 n) {
  namespace sh = gpu::shadow;
  namespace sd = gpu::shadow::detail;
  static constexpr u64 kElements[11] = {0, 1, 4, 8, 12, 16, 24, 32, 36, 48, 64};
  static constexpr u64 kLeads[4] = {0, sh::kLead, u64{1} << 16, u64{3} << 16};
  Mix m{5226};
  for (u64 c = 0; c < n; ++c) {
    std::printf("%llu ", ull(c));
    const u64 offset = m.below(200'000);
    const u64 element = kElements[m.below(11)];
    const u64 lead = kLeads[m.below(4)];
    if (const auto from = sd::grid_start(offset, element, lead))
      std::printf("grid %llu", ull(*from));
    else
      std::printf("grid -");

    const u32 shift = m.below(40);
    const usize start = static_cast<usize>((m.next() >> 24) >> shift);
    const usize len = 1 + m.below(1 << 20);
    const usize from = m.below(static_cast<u32>(len));
    const usize to = from + 1 + m.below(static_cast<u32>(len - from));
    const sh::CardSpan span = sd::card_span_of(start, from, to);
    const sh::Range first = sd::card_piece_of(start, len, span, 0);
    const sh::Range last = sd::card_piece_of(start, len, span, span.pieces - 1);
    const sh::Range any = sd::piece_at(start, len, m.below(20));
    std::printf(" | span %u %u %u %u %u %llu:%llu %llu:%llu %llu:%llu", span.from, span.to, span.first, span.pieces,
                span.skew, ull(first.first), ull(first.second), ull(last.first), ull(last.second), ull(any.first),
                ull(any.second));

    const u32 count = m.below(7);
    std::vector<sh::Range> ranges;
    for (u32 i = 0; i < count; ++i) {
      const usize a = m.below(5000);
      const usize b = a + m.below(600);
      ranges.emplace_back(a, b);
    }
    const usize lo = m.below(3000);
    const usize hi = lo + m.below(3000);
    std::printf(" | joined");
    sh_ranges(sh::joined(ranges));
    std::printf(" outside");
    sh_ranges(sh::outside(lo, hi, ranges));

    const u64 grid = u64{1} << (12 + m.below(12));
    const u64 word = m.next();
    const u64 address = word >> (16 + m.below(30));
    const u64 end = address + m.below(1 << 23);
    const auto window = sd::window_of(address, end, grid);
    const bool unsized_ask = m.below(3) == 0;
    const auto reach = sd::window_reach(address, end, window.first + window.second, unsized_ask);
    std::vector<std::pair<u64, u64>> windows;
    u64 at = m.below(1000);
    const u32 window_count = m.below(6);
    for (u32 i = 0; i < window_count; ++i) {
      const u64 bytes = m.below(900);
      windows.emplace_back(at, bytes);
      at += m.below(700);
    }
    std::printf(" | window %llu %llu reach %llu %llu cover %llu", ull(window.first), ull(window.second), ull(reach.first),
                ull(reach.second), ull(sd::cover(windows)));

    const usize bytes_len = m.below(260);
    std::vector<u8> was(bytes_len);
    const u64 seed = m.next();
    for (usize i = 0; i < bytes_len; ++i)
      was[i] = static_cast<u8>(static_cast<u8>(seed >> (i % 53)) ^ static_cast<u8>(static_cast<u8>(i) * 7));
    std::vector<u8> now = was, title = was;
    if (bytes_len > 0) {
      const u32 flips = m.below(6);
      for (u32 f = 0; f < flips; ++f) {
        const usize flip_at = m.below(static_cast<u32>(bytes_len));
        const usize run = std::min<usize>(1 + m.below(40), bytes_len - flip_at);
        const usize step = 1 + m.below(3);
        for (usize j = flip_at; j < flip_at + run; j += step) now[j] ^= 0x41;
      }
      const u32 writes = m.below(3);
      for (u32 w = 0; w < writes; ++w) title[m.below(static_cast<u32>(bytes_len))] ^= 0x41;
    }
    const usize cut = m.below(5) == 0 ? m.below(static_cast<u32>(bytes_len) + 1) : bytes_len;
    const std::span<const u8> now_cut(now.data(), cut);
    const auto runs = sd::changed_runs(now_cut, was);
    const bool same = runs == sd::changed_runs_scalar(now_cut, was);
    const auto fd = sd::first_difference(now_cut, was);
    const auto ld = sd::last_difference(now_cut, was);
    const usize merge_at = m.below(100'000);
    std::vector<sh::Range> merged;
    sd::merge_piece(now, was, title, merge_at, merged);
    std::printf(" | diff %lld %lld %d", fd ? static_cast<long long>(*fd) : -1LL, ld ? static_cast<long long>(*ld) : -1LL,
                same ? 1 : 0);
    sh_ranges(runs);
    std::printf(" merge %08x", sh_fold(title));
    sh_ranges(merged);

    sd::Pending pending;
    sd::Flights flights;
    std::printf(" |");
    const u32 ops = m.below(14);
    for (u32 o = 0; o < ops; ++o) {
      const usize range_at = usize{m.below(4)} * 64;
      const sh::Range range{range_at, 64 + usize{m.below(3)} * 64};
      switch (m.below(6)) {
        case 0:
        case 1:
          pending.push(range);
          flights.declare(range, m.below(3));
          break;
        case 2:
          pending.push(range);
          pending.close(range);
          break;
        case 3: {
          const usize drop = usize{m.below(4)} * 64;
          pending.retain([drop](const sh::Range& r) { return r.first != drop; });
          break;
        }
        case 4: {
          const sh::Range both[2] = {range, {range.first, 64}};
          std::printf(" done");
          sh_ranges(flights.done(both));
          break;
        }
        default:
          std::printf(" has %d%d", pending.contains(range) ? 1 : 0, pending.closed(range) ? 1 : 0);
          break;
      }
    }
    std::printf(" pending");
    sh_ranges(pending.list());
    std::printf(" flights %llu\n", ull(flights.size()));
  }
  return 0;
}

// `refdiff gpu-mips <n>` (refdiff-rs gpu_mips.rs): mips.h's helpers with no
// host: bytes landing in a buffer, the kept side's ceiling, a description
// shifted to a level, and the pieces of a read that lie whole in its buffer.
int gpu_mips_cases(u64 n) {
  namespace md = gpu::mips::detail;
  static constexpr std::string_view kCaps[10] = {"",  "lots", "-1", " 512 ", "0", "18446744073709551615",
                                                 "18446744073709551616", "+7", "1048577", "12 3"};
  Mix m{2809};
  for (u64 c = 0; c < n; ++c) {
    std::printf("%llu cover", ull(c));
    std::map<usize, usize> landed;
    const u32 count = m.below(9);
    for (u32 i = 0; i < count; ++i) {
      const usize a = m.below(200);
      const usize b = a + 1 + m.below(60);
      const auto [added, twice] = md::cover(landed, a, b);
      std::printf(" %llu%s", ull(added), twice ? "t" : "");
    }
    std::printf(" =%llu", ull(landed.size()));
    for (const auto& [s, e] : landed) std::printf(" %llu:%llu", ull(s), ull(e));

    const u32 t = m.below(3);
    const u64 tv = m.next() >> 20;
    const u32 cs = m.below(3);
    const u64 cv = u64{m.below(4096)} << 20;
    const u64 limit = md::kept_limit(t != 0 ? std::optional<u64>(tv) : std::nullopt,
                                     cs != 0 ? std::optional<u64>(cv) : std::nullopt);
    const u32 which = m.below(11);
    const auto cap = md::parse_kept_cap(which != 10 ? std::optional<std::string_view>(kCaps[which]) : std::nullopt);
    std::printf(" | limit %llu cap ", ull(limit));
    if (cap)
      std::printf("%llu", ull(*cap));
    else
      std::printf("-");

    gpu::resource::Words key{};
    for (usize i = 4; i < 8; ++i) key[i] = static_cast<u32>(m.next());
    const u32 first = m.below(70);
    const gpu::resource::Words k = md::shifted_key(key, first);
    std::printf(" | key %x %x %x %x", k[4], k[5], k[6], k[7]);

    const tex::Desc d = tx_desc(m);
    const auto made = tex::Layout::make(d);
    if (!made || made->mips.empty()) {
      std::printf(" | pieces -\n");
      continue;
    }
    const tex::Layout& layout = *made;
    const u32 shift = m.below(4) == 0 ? m.below(3) : 0;
    const u32 mips = layout.desc.mips;
    const u32 a = m.below(mips + shift + 2);
    const u32 b = a + m.below(mips + 2);
    const u32 slices = layout.slices > 1 ? layout.slices : 1;
    const u32 levels = static_cast<u32>(layout.mips.size());
    const u32 mode = m.below(3);
    const u32 la = m.below(levels);
    const u32 sa = m.below(slices);
    const u32 lb = m.below(levels);
    const u32 sb = m.below(slices);
    const u64 extra = m.below(64);
    u64 offset = 0, len = 0;
    if (mode == 0) {
      len = layout.size + extra / 32 * 16;
    } else {
      const u64 start = md::place(layout, la, sa).first;
      const u64 end = md::place(layout, lb, sb).second;
      offset = start;
      len = end > start ? end - start : (layout.alignment > 1 ? layout.alignment : 1);
      if (mode == 2) len += extra;
    }
    const md::Pieces pieces = md::pieces_in(layout, shift, {a, b}, offset, len);
    u32 fold = 0x811c9dc5u;
    for (const auto& [level, slice] : pieces.pieces) fold = (fold ^ (level << 16 | slice)) * 0x01000193u;
    std::printf(" | pieces %llu+%llu %u..%u s%u %llu %d%d %08x", ull(offset), ull(len), a, b, shift,
                ull(pieces.pieces.size()), pieces.whole ? 1 : 0, pieces.misplaced ? 1 : 0, fold);
    if (!pieces.whole && !pieces.pieces.empty()) {
      const tex::Layout r = md::relocated(layout, pieces.pieces[0].second, offset, len, pieces.pieces, shift);
      u64 h = 0xcbf29ce484222325ULL;
      for (const tex::Mip& mip : r.mips) h = (h ^ mip.offset) * 0x100000001b3ULL;
      std::printf(" moved %u %llu %016llx", r.slices, ull(r.size), ull(h));
    }
    std::printf("\n");
  }
  return 0;
}

// `refdiff gpu-regions <n>` (refdiff-rs gpu_regions.rs: regions.rs itself with
// the cases after it): reservations told with the labels of the pool, the
// heaps and the graphics heap, buffers taken and given back, counts, and then
// what the table says of ten ranges, its counts and a protection in words.
void rg_counts(const std::array<u64, gpu::regions::detail::kCounts>& counts) {
  for (usize i = 0; i < counts.size(); ++i)
    if (counts[i] != 0) std::printf("%llu=%llu,", ull(i), ull(counts[i]));
}

int gpu_regions_cases(u64 n) {
  namespace rg = gpu::regions;
  struct Label {
    u32 kind;
    u64 flags;
    u32 protect;
  };
  static constexpr usize kU = 0x1000;
  static constexpr Label kPool{0x2040'2000, 0x23, 0x2404};
  static constexpr Label kLabels[6] = {{0x2000'3000, 0x283, 0x2404}, {0x2000'3000, 0x183, 0x22004}, {0x2000, 0x183, 0x22004},
                                       {0x2000, 0x27, 0x2404},       {0x2000, 0x27, 0x8404},        {0x1000, 0x23, 0x2004}};
  static constexpr rg::Why kWhys[5] = {rg::Why::First, rg::Why::Written, rg::Why::Unwatched, rg::Why::BySize, rg::Why::Final};
  Mix m{2554};
  for (u64 c = 0; c < n; ++c) {
    rg::detail::reset();
    std::printf("%llu", ull(c));
    std::vector<rg::Range> told;
    const u32 ops = 4 + m.below(16);
    for (u32 op = 0; op < ops; ++op) {
      const u32 k = m.below(10);
      if (k <= 4) {
        const Label label = k <= 1 ? kPool : kLabels[m.below(6)];
        const usize base = (1 + usize{m.below(40)}) * kU;
        const usize len = (1 + usize{m.below(12)}) * kU;
        const bool placed = k <= 1 ? m.below(4) == 0 : m.below(2) == 0;
        rg::reserved(base, len, label.kind, label.flags, label.protect, placed);
        if (std::find(told.begin(), told.end(), rg::Range{base, len}) == told.end()) told.emplace_back(base, len);
      } else if (k <= 6) {
        const usize start_page = 1 + usize{m.below(40)};
        const usize start = start_page * kU + usize{m.below(2)} * 0x800;
        const usize len = usize{m.below(4)} * 0x800;
        std::printf(" t%d", rg::take(start, len) ? 1 : 0);
      } else if (k == 7) {
        const usize start_page = 1 + usize{m.below(40)};
        const usize start = start_page * kU + usize{m.below(2)} * 0x800;
        std::printf(" u%d", rg::untake(start) ? 1 : 0);
      } else if (k == 8) {
        const usize from_page = m.below(56);
        const usize from = from_page * kU + usize{m.below(2)} * 0x10;
        const usize len = usize{m.below(6)} * 0x800;
        const rg::Why w = kWhys[m.below(5)];
        rg::read(from, from + len);
        rg::why(from, from + len, w);
        rg::read_any(from, len);
      } else {
        const usize from_page = m.below(56);
        const usize from = from_page * kU + usize{m.below(2)} * 0x10;
        const usize len = usize{m.below(6)} * 0x800;
        switch (m.below(6)) {
          case 0: rg::refreshed(from, len, m.below(100)); break;
          case 1: rg::asked(from, m.below(100)); break;
          case 2: rg::compared(from, len, m.below(64)); break;
          case 3:
            rg::kept(from, len);
            rg::unbacked(from, len);
            break;
          case 4: {
            const usize src = usize{m.below(56)} * kU;
            rg::on_card(from, src, len);
            break;
          }
          default: rg::into(from, len); break;
        }
      }
    }
    const auto now = rg::taken_now();
    std::printf(" | p%llu n%llu tk%llu:%llx pools", ull(rg::pool_placements()), ull(rg::told()), ull(now[0]), ull(now[1]));
    for (const auto& [s, e] : rg::pool_ranges()) std::printf(" %llx-%llx", ull(s), ull(e));
    std::printf(" gh");
    for (const auto& [s, e] : rg::graphics_heap()) std::printf(" %llx-%llx", ull(s), ull(e));
    std::printf(" wf%llu", ull(rg::with_flags(0x27).size()));
    for (u32 probe = 0; probe < 10; ++probe) {
      const usize at_page = m.below(56);
      const usize at = at_page * kU + usize{m.below(3)} * 0x7ff;
      const usize len_halves = m.below(5);
      const usize len = len_halves * 0x800 + usize{m.below(2)};
      const bool said[10] = {rg::owned(at, len),      rg::touches_owned(at, len), rg::touches_taken(at, len),
                             rg::in_taken(at, len),   rg::in_wc_heap(at, len),    rg::meets_wc_heap(at, len),
                             rg::in_coherent(at, len), rg::in_committed_heap(at, len), rg::in_execute_read(at, len),
                             rg::in_graphics_heap(at, at + len)};
      u32 bits = 0;
      for (u32 i = 0; i < 10; ++i) bits |= (said[i] ? 1u : 0u) << i;
      std::printf(" %llx+%llx=%03x", ull(at), ull(len), bits);
      for (const usize start : rg::taken_meeting(at, len)) std::printf(",%llx", ull(start));
      if (const auto pool = rg::pool_range_of(at)) std::printf("@%llx", ull(pool->first));
      std::printf(" [%s]", rg::detail::taken_met(at, len).c_str());
    }
    std::printf(" | counts");
    for (const auto& [base, len] : told) {
      std::printf(" %llx+%llx:", ull(base), ull(len));
      rg_counts(rg::detail::counts_of(base, len));
    }
    std::printf(" out:");
    rg_counts(rg::detail::counts_of(0, 0));
    const u64 flags_low = m.below(8);
    const u64 flags = flags_low | u64{m.below(2)} * 0x20;
    const u32 protect = m.below(0x8'0000);
    std::printf(" | %s\n", rg::detail::words(flags, protect).c_str());
  }
  return 0;
}

// `refdiff gpu-bufobj <n>` (refdiff-rs gpu_bufobj.rs: bufobj.rs itself with
// the cases after it): creations by the class's rule in the two heaps, on
// memory of their own and borrowed, releases, leaving the class, write locks
// and the counted events, then what the registry says of eight ranges, each
// object's state and the counts.
int gpu_bufobj_cases(u64 n) {
  namespace bo = gpu::bufobj;
  namespace rg = gpu::regions;
  static constexpr usize kU = 0x100;
  static constexpr usize kBases[2] = {0x1'0000, 0x8'0000};
  static constexpr u16 kBinds[6] = {0x1, 0x1, 0x1, 0x81, 0x104, 0x108};
  static constexpr u16 kMems[4] = {0, 0, 0x10, 0x8};
  static constexpr bo::Leave kWhys[4] = {bo::Leave::ReadLock, bo::Leave::ShaderWrites, bo::Leave::CopyDest,
                                         bo::Leave::LayerWrite};
  const auto place = [](Mix& m) {
    const usize h = m.below(2);
    const usize base = m.below(8) == 0 ? usize{0x7'0000} : kBases[h];
    const usize start = base + usize{m.below(60)} * kU;
    const usize len = usize{m.below(5)} * kU;
    return std::pair<usize, usize>{start, len};
  };
  Mix m{1979};
  std::vector<u8> zeros(64);
  for (u64 c = 0; c < n; ++c) {
    bo::detail::reset();
    rg::detail::reset();
    rg::reserved(kBases[0], 0x4'0000, 0x2000'3000, 0x283, 0x2404, false);
    rg::reserved(kBases[1], 0x4'0000, 0x2000'3000, 0x183, 0x22004, false);
    std::printf("%llu", ull(c));
    std::vector<bo::ObjectRef> made;
    const u32 ops = 6 + m.below(24);
    for (u32 op = 0; op < ops; ++op) {
      const u32 k = m.below(12);
      if (k <= 3) {
        const auto [start, len] = place(m);
        const u16 bind = kBinds[m.below(6)];
        const u16 mem = kMems[m.below(4)];
        const bool by_api = m.below(2) == 0;
        const auto heap = bo::decide(bind, mem, start, len);
        if (!heap && k < 3) {
          bo::left_out(heap.error());
          std::printf(" o%ua%llu", static_cast<unsigned>(heap.error()), ull(bo::allocated_over(start, len).size()));
        } else if (!heap) {
          bo::borrowed_out(heap.error());
          std::printf(" bo%u", static_cast<unsigned>(heap.error()));
        } else if (k < 3) {
          auto object = bo::Object::make(start, len, bind, mem, *heap, by_api, false);
          std::printf(" c%us%llu", static_cast<unsigned>(*heap), ull(bo::created(object).size()));
          made.push_back(std::move(object));
        } else if (bo::meets(start, len)) {
          bo::borrowed_out(bo::Out::Over);
          std::printf(" bv");
        } else {
          auto object = bo::Object::make(start, len, bind, mem, *heap, by_api, true);
          const bool took = bo::created_borrowed(object);
          std::printf(" b%d", took ? 1 : 0);
          if (took) made.push_back(std::move(object));
        }
      } else if (k == 4) {
        const usize start = place(m).first;
        std::printf(" r%d", bo::released(start) ? 1 : 0);
      } else if (k == 5) {
        const usize start = place(m).first;
        std::printf(" rb%d", bo::released_borrowed(start) ? 1 : 0);
      } else if (k == 6) {
        const auto [at, len] = place(m);
        bo::leave_over(at, len, kWhys[m.below(4)]);
      } else if (k <= 9) {
        const usize pick = m.below(64);
        const u32 how = m.below(2);
        const usize bytes = m.below(64);
        if (!made.empty()) {
          const bo::Object& object = *made[pick % made.size()];
          if (k == 7) {
            bo::lock_opened(object);
          } else if (k == 8) {
            std::printf(" k%d", bo::lock_closing(object) ? 1 : 0);
          } else {
            bo::sent(object, how == 0 ? bo::Sent::First : bo::Sent::Close, std::span(zeros.data(), bytes));
            bo::lock_event(object);
            bo::closed(object, how == 0 ? bo::Closed::BeforeUse : bo::Closed::Sent);
          }
        }
      } else if (k == 10) {
        const u64 v = m.below(4096);
        switch (m.below(4)) {
          case 0: bo::sent_at_submission(v); break;
          case 1: bo::no_upload(); break;
          case 2: bo::upload_memory((v & 1) == 0, v); break;
          default: bo::directory_declared(); break;
        }
      } else {
        const auto [at, len] = place(m);
        if (m.below(2) == 0)
          bo::layer_writes(at, len);
        else
          bo::destination(at, len);
      }
    }
    std::printf(" | any%d op%llu", bo::any() ? 1 : 0, ull(bo::opened()));
    for (u32 probe = 0; probe < 8; ++probe) {
      const usize h = m.below(2);
      const usize at_page = m.below(64);
      const usize at = kBases[h] + at_page * kU + usize{m.below(2)} * 0x80;
      const usize len = usize{m.below(4)} * 0x80;
      const bo::ObjectRef held = bo::holding(at);
      const u32 bits = (bo::meets(at, len) ? 1u : 0u) | (bo::in_one(at, len) ? 2u : 0u) | (bo::at(at) ? 4u : 0u) |
                       (held ? 8u : 0u);
      std::printf(" %llx+%llx=%x", ull(at), ull(len), bits);
      if (held) std::printf(",%llx", ull(held->start));
    }
    std::printf(" |");
    for (const bo::ObjectRef& o : made) {
      const auto left = o->left();
      std::printf(" %llx+%llx:%u%d%llu", ull(o->start), ull(o->len), left ? static_cast<unsigned>(*left) : 0u,
                  o->lock_open() ? 1 : 0, ull(o->events()));
    }
    std::printf(" | ");
    const auto counts = bo::detail::counts();
    for (usize i = 0; i < counts.size(); ++i)
      if (counts[i] != 0) std::printf("%llu=%llu,", ull(i), ull(counts[i]));
    std::printf("\n");
  }
  return 0;
}

// `refdiff gpu-shadow-table <n>` (refdiff-rs gpu_shadow_table.rs: shadow.rs's
// table of title buffers as it stands, with stand-ins for the copies, host
// and wcheap): buffers registered mirrored, taken and as buffer objects,
// copies set on entries, releases, the CPU's writes, windows and kept
// answers, each with what the staged views were told and what was asked of
// host and wcheap; then eight asks answered every way, and the table.
std::string g_table_asked;
std::optional<gpu::shadow::Registered> g_table_class;
std::set<std::pair<u64, u64>> g_table_loose;

int gpu_shadow_table_cases(u64 n) {
  namespace sh = gpu::shadow;
  namespace bo = gpu::bufobj;
  namespace rg = gpu::regions;
  namespace st = gpu::descriptor::stage;
  static constexpr u64 kU = 0x100;
  static constexpr u64 kBases[2] = {0x10'0000, 0x80'0000};
  const auto place = [](Mix& m) {
    const u64 base = kBases[m.below(2)];
    const u64 start = base + u64{m.below(24)} * kU;
    const u64 len = u64{m.below(6)} * kU;
    return std::pair<u64, u64>{start, len + u64{m.below(3)} * 4};
  };
  sh::ShadowHooks hooks;
  hooks.registering = [](usize, usize) {
    sh::Registered cls;
    if (g_table_class) cls = std::move(*g_table_class);
    g_table_class.reset();
    return cls;
  };
  hooks.stale_entry = [](bool had) { g_table_asked += had ? " st1" : " st0"; };
  hooks.retire = [](sh::ShadowRef copy) { g_table_asked += " ret" + std::to_string(copy->id); };
  hooks.owned_upload = [](const sh::ShadowRef& copy, sh::Upload why) {
    g_table_asked += " up" + std::to_string(copy->id) + ":" + std::to_string(static_cast<unsigned>(why));
  };
  hooks.windows_over = [](u64 start, u64 end) {
    usize count = 0;
    const u64 low = start > sh::kWindow ? start - sh::kWindow : 0;
    for (auto it = g_table_loose.lower_bound({low, 0}); it != g_table_loose.end() && it->first < end; ++it)
      if (it->first + it->second > start) ++count;
    return count;
  };
  Mix m{5226};
  for (u64 c = 0; c < n; ++c) {
    sh::detail::reset();
    sh::set_shadow_hooks(hooks);
    g_table_loose.clear();
    g_table_asked.clear();
    g_table_class.reset();
    bo::detail::reset();
    rg::detail::reset();
    // The second base is the graphics heap's.
    rg::reserved(static_cast<usize>(kBases[1]), 0x1'0000, 0x2040'2000, 0x27, 0x2404, false);
    const u64 opened0 = sh::detail::opened();
    const u64 refused0 = rg::refused_count(rg::Refused::WindowBefore);
    u64 told_upto = st::seq();
    std::printf("%llu", ull(c));
    std::vector<bo::ObjectRef> objects;
    u64 next_id = 1;
    const u32 ops = 8 + m.below(24);
    for (u32 i = 0; i < ops; ++i) {
      const u32 op = m.below(16);
      const auto [start, len] = place(m);
      const usize resource = usize{m.below(3)} + 1;
      const usize pick = m.below(64);
      const bool flag = m.below(2) == 0;
      if (op <= 3) {
        sh::register_buffer(resource, start, len);
        std::printf(" r");
      } else if (op == 4) {
        g_table_class = sh::Registered{sh::Registered::Kind::Taken, flag, nullptr};
        sh::register_buffer(resource, start, len);
        std::printf(" t");
      } else if (op == 5) {
        auto object =
            bo::Object::make(static_cast<usize>(start), static_cast<usize>(len), 1, 0, bo::Heap::WcHeap, flag, false);
        (void)bo::created(object);
        if (flag) {
          g_table_class = sh::Registered{sh::Registered::Kind::Uploaded, false, object};
          sh::register_buffer(resource, start, len);
        } else {
          sh::register_object(object);
        }
        objects.push_back(std::move(object));
        std::printf(" o");
      } else if (op == 6) {
        sh::unregister(resource, start);
        std::printf(" u");
      } else if (op == 7) {
        // A copy made for the entry of some buffer (as the lookup does).
        const sh::detail::Writing table = sh::detail::buffers_mut();
        if (!table.map.empty()) {
          auto it = table.map.begin();
          std::advance(it, static_cast<std::ptrdiff_t>(pick % table.map.size()));
          sh::detail::Entry& entry = it->second;
          auto copy = std::make_shared<sh::Shadow>();
          copy->id = next_id;
          copy->taken = entry.taken;
          if (entry.object != nullptr && entry.object->in_class()) copy->uploaded = entry.object;
          copy->readback = entry.taken && flag;
          entry.shadow = std::move(copy);
          std::printf(" c%llu", ull(next_id));
          next_id += 1;
        }
      } else if (op == 8) {
        if (!objects.empty()) {
          const bo::ObjectRef& object = objects[pick % objects.size()];
          if (flag) {
            std::printf(" ow%u", static_cast<unsigned>(sh::object_written(object)));
          } else {
            sh::let_go_object(object);
            std::printf(" og");
          }
        }
      } else if (op == 9) {
        const auto went = sh::taken_written(start);
        std::printf(" tw%d", went ? (*went ? 1 : 0) : 2);
      } else if (op == 10) {
        std::printf(" rw%d", sh::readback_written(start) ? 1 : 0);
      } else if (op == 11) {
        std::printf(" tg%d", sh::let_go_taken(start) ? 1 : 0);
      } else if (op == 12) {
        g_table_loose.insert({start & ~u64{0xfff}, 0x1000 + len});
        std::printf(" w");
      } else if (op == 13) {
        if (!objects.empty()) objects[pick % objects.size()]->leave(bo::Leave::CopyDest);
        // (What a leave tells the staged views is bufobj's, not the table's.)
        told_upto = st::seq();
      } else if (op == 14) {
        // An answer kept, as the lookup keeps one.
        const u64 end = start + len;
        std::optional<sh::detail::Kept> answer;
        {
          const sh::detail::Reading table = sh::detail::buffers();
          if (const auto span = sh::detail::holding_span(table.map, start, end)) {
            const sh::detail::Entry& entry = table.map.find(span->key)->second;
            if (entry.shadow != nullptr)
              answer = sh::detail::Kept{sh::detail::opened(), span->from, span->until, entry.end, entry.shadow};
          }
        }
        if (answer) {
          sh::detail::keep(std::move(*answer));
          std::printf(" k");
        }
      } else {
        std::printf(" m%d", sh::meets_registered(static_cast<usize>(start), static_cast<usize>(len)) ? 1 : 0);
      }
      const u64 told_now = st::seq();
      if (told_now != told_upto || !g_table_asked.empty()) {
        std::printf("[");
        if (const auto told = st::changes_in(told_upto, told_now)) {
          for (auto it = told->rbegin(); it != told->rend(); ++it) std::printf(" %llx-%llx", ull(it->first), ull(it->second));
        } else {
          std::printf(" lost");
        }
        std::printf(";%s]", g_table_asked.c_str());
        g_table_asked.clear();
        told_upto = told_now;
      }
    }
    {
      const sh::detail::Reading table = sh::detail::buffers();
      std::printf(" | op%llu n%llu", ull(sh::detail::opened() - opened0), ull(table.map.size()));
    }
    for (u32 probe = 0; probe < 8; ++probe) {
      const auto [address, len] = place(m);
      const u64 end = address + len;
      const u64 sixteens = m.below(8);
      const u64 width = sixteens * 16 + (m.below(4) == 0 ? 4 : 0);
      const u64 read_end = address + u64{m.below(40)} * 4;
      std::printf(" %llx+%llx:", ull(address), ull(len));
      {
        const sh::detail::Reading table = sh::detail::buffers();
        if (const auto key = sh::detail::holding(table.map, address, end)) {
          std::printf("h%llx/%llu", ull(key->first), ull(key->second));
          if (const auto heap = sh::detail::heap_buffer(table.map, *key))
            std::printf("g%llx-%llx", ull(heap->first), ull(heap->second));
          else
            std::printf("-");
        } else {
          std::printf("n");
        }
        if (const auto span = sh::detail::holding_span(table.map, address, end))
          std::printf("s%llx/%llu,%llx,%llx", ull(span->key.first), ull(span->key.second), ull(span->from), ull(span->until));
        else
          std::printf("n");
      }
      const sh::ShadowRef kept = sh::detail::kept(address, end);
      std::printf("k%lluv%llxz%d", ull(kept ? kept->id : 0), ull(sh::view_extent(address, width, read_end)),
                  sh::in_null_page(address) ? 1 : 0);
    }
    std::printf(" |");
    {
      const sh::detail::Reading table = sh::detail::buffers();
      for (const auto& [key, e] : table.map)
        std::printf(" %llx/%llu-%llx:%llu%d%d%d", ull(key.first), ull(key.second), ull(e.end), ull(e.shadow ? e.shadow->id : 0),
                    e.taken ? 1 : 0, e.upload ? 1 : 0, e.object ? 1 : 0);
    }
    std::printf(" | wb%llu ov%llu\n", ull(rg::refused_count(rg::Refused::WindowBefore) - refused0),
                ull(bo::detail::counts()[bo::detail::kOverlaid]));
  }
  sh::detail::reset();
  return 0;
}

// `refdiff gpu-shadow-back <n>` (refdiff-rs gpu_shadow_back.rs): the search for
// shader writes on the CPU: the snapshots' jobs, the compare's cuts and the
// pieces it finds, the merge of a piece.
int gpu_shadow_back_cases(u64 n) {
  namespace sh = gpu::shadow;
  Mix m{3106};
  const auto pick = [&m](u64 below) { return m.next() % below; };
  for (u64 c = 0; c < n; ++c) {
    std::printf("%llu", ull(c));

    // copy_jobs: the groups of copies.
    std::vector<sh::Copy> copies;
    for (u64 k = 1 + pick(6); k > 0; --k) {
      const usize len = static_cast<usize>(pick(4) == 0 ? pick(3 * sh::kWideJob) : pick(200'000));
      const usize src = static_cast<usize>(m.next() >> 20);
      const usize dst = static_cast<usize>(m.next() >> 20);
      copies.push_back(sh::Copy{src, dst, len});
    }
    std::printf(" c");
    for (const auto& group : sh::copy_groups(copies)) {
      std::printf(" [");
      for (const sh::Copy& g : group) std::printf(" %llx>%llx+%llx", ull(g.src), ull(g.dst), ull(g.len));
      std::printf(" ]");
    }

    // find_pieces: the cuts of the scans into jobs.
    std::vector<sh::Scan> scans;
    for (u64 k = 1 + pick(5); k > 0; --k) {
      const usize start = static_cast<usize>(pick(u64{1} << 24));
      const usize len = static_cast<usize>(1 + pick(u64{5} << 20));
      const usize from = static_cast<usize>(pick(len));
      const usize to = from + 1 + static_cast<usize>(pick(len - from));
      scans.push_back(pick(8) == 0 ? sh::Scan{} : sh::Scan{0, 0, start, from, to});
    }
    std::printf(" | j");
    for (const auto& job : sh::find_cuts(scans)) {
      std::printf(" [");
      for (const auto& [which, from, to] : job) std::printf(" %llu:%llx-%llx", ull(which), ull(from), ull(to));
      std::printf(" ]");
    }

    // find_pieces on bytes: a copy, its snapshot with the card's writes.
    {
      const usize len = static_cast<usize>(1 + pick(300'000));
      std::vector<u8> data(len);
      for (u8& b : data) b = static_cast<u8>(m.next());
      std::vector<u8> before = data;
      for (u64 w = pick(6); w > 0; --w) {
        const usize at = static_cast<usize>(pick(len));
        before[at] ^= static_cast<u8>(1 + pick(255));
      }
      const usize start = static_cast<usize>(pick(u64{1} << 20));
      const usize from = static_cast<usize>(pick(len));
      const usize to = from + 1 + static_cast<usize>(pick(len - from));
      const sh::Scan scan{reinterpret_cast<usize>(data.data()), reinterpret_cast<usize>(before.data()), start, from,
                          to};
      std::printf(" | p");
      for (const auto& [at, bytes] : sh::find_pieces({&scan, 1})[0]) std::printf(" %llx+%llx", ull(at), ull(bytes));
    }

    // back_piece: bytes of a small alphabet, so that the card, the title
    // and the snapshot agree here and there.
    {
      const usize len = static_cast<usize>(1 + pick(64));
      std::vector<u8> old(len), host, mem;
      for (u8& b : old) b = static_cast<u8>(pick(4));
      host = old;
      mem = old;
      for (u64 w = pick(8); w > 0; --w) {
        const usize at = static_cast<usize>(pick(len));
        host[at] = static_cast<u8>(pick(4));
      }
      for (u64 w = pick(8); w > 0; --w) {
        const usize at = static_cast<usize>(pick(len));
        mem[at] = static_cast<u8>(pick(4));
      }
      const bool there = pick(10) != 0;
      std::vector<u8> title;
      std::vector<sh::Range> runs;
      const auto first = sh::back_piece(host, old, title, runs, [&](usize at, std::span<u8> into) {
        if (!there) return false;
        std::memcpy(into.data(), mem.data() + at, into.size());
        return true;
      });
      std::printf(" | b");
      if (first) {
        std::printf(" %llu t", ull(*first));
        for (const u8 b : title) std::printf("%u", b);
        std::printf(" r");
        for (const auto& [a, k] : runs) std::printf(" %llu+%llu", ull(a), ull(k));
      } else {
        std::printf(" -");
      }
      std::printf(" h");
      for (const u8 b : host) std::printf("%u", b);
    }
    std::printf("\n");
  }
  return 0;
}

}  // namespace

// The modes of this file; -1 where `argv[1]` is none of them.
// tools/refdiff_gpu_mem.cpp: the memory-management cluster's modes; -1 where the mode is not one of its.
int gpu_mem_run(int argc, char** argv);

int gpu_run(int argc, char** argv) {
  if (const int mem = gpu_mem_run(argc, argv); mem >= 0) return mem;
  if (argc >= 3 && std::strcmp(argv[1], "gpu-leaves") == 0) return gpu_leaves_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-barriers") == 0)
    return gpu_barriers_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-stage") == 0) return gpu_stage_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-texevents") == 0)
    return gpu_texevents_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-shadow") == 0) return gpu_shadow_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-mips") == 0) return gpu_mips_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-bufobj") == 0) return gpu_bufobj_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-shadow-table") == 0)
    return gpu_shadow_table_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-regions") == 0) return gpu_regions_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-shadow-back") == 0)
    return gpu_shadow_back_cases(std::strtoull(argv[2], nullptr, 10));
  return -1;
}

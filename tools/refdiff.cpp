#include <bit>
// refdiff bcpack <cases>: the C++ half of the BCPack differential test.
// Same generator and output format as the Rust half, refdiff-rs
// (tools/refdiff-rs in the design): diff the two outputs; they must be equal.
#include <cstdio>
#include <cstdlib>
#include <array>
#include <cstring>
#include <format>
#include <vector>

#include "larp/gpu/descriptor_record.h"
#include "larp/shader/gfx10.h"
#include "larp/shader/gfx10_fields.h"
#include "larp/shader/gfx10_sp3.h"
#include "larp/shader/dxbc.h"
#include "larp/shader/native.h"
#include "larp/shader/spill.h"
#include "larp/shader/ir.h"
#include "larp/shader/structure.h"
#include "larp/shader/resource.h"
#include <algorithm>
#include <map>
#include <set>
#include "larp/gpu/formats.h"
#include "larp/gpu/primitive.h"
#include "larp/gpu/sampler.h"
#include "larp/core/hash.h"
#include "larp/formats/bcpack.h"
#include "larp/formats/xma.h"
#include "larp/formats/texture.h"
#include "../tests/unit/formats/texture_cases.h"
#include "larp/game/sgd5.h"
#include "larp/loader/relocate.h"
#include "larp/loader/crash.h"
#include "larp/hle/settings_file.h"
#include "larp/formats/deflate.h"
#include "larp/core/crc32.h"
#include <windows.h>
#include <fstream>
#include <sstream>
#include "larp/loader/console_insn.h"
#include "larp/pe/image.h"
#include "larp/core/arena.h"
#include <Zydis/Zydis.h>
#include "larp/game/debug.h"
#include "larp/loader/prepare.h"
#include "larp/core/platform.h"
#include <string>

using namespace larp;

namespace {
struct Rng {
  u64 s;
  u64 next() {
    s += 0x9e3779b97f4a7c15ULL;
    return mix64(s);
  }
};
}  // namespace

// refdiff texture <cases>: formats/texture.h against the Rust texture.rs
// (refdiff-rs src/texcases.rs). The generator is shared with the unit test.
static int texture_run(u64 cases) {
  texcases::texture_cases(cases, [](const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
  });
  return 0;
}

static int xma_cases(u64 cases) {
  Rng rng{0x0a0a};
  for (u64 i = 0; i < cases; ++i) {
    const usize channels = 1 + static_cast<usize>(rng.next() % 2);
    const usize len = static_cast<usize>(rng.next() % 3000);
    std::vector<u8> data(len);
    for (auto& b : data) b = static_cast<u8>(rng.next());
    usize bits = len == 0 ? 0 : static_cast<usize>(rng.next()) % (len * 8 + 1);
    const usize start = len == 0 ? 0 : static_cast<usize>(rng.next()) % (len * 8);
    auto fr = xma::read_frame(data, start);
    std::string frame = "-";
    if (fr) {
      frame = std::to_string(fr->start) + "/" + std::to_string(fr->bits) + "/" +
              (fr->next ? "Some(" + std::to_string(*fr->next) + ")" : std::string("None")) + "/" +
              std::to_string(fr->data.size());
      data = fr->data;
      bits = fr->bits;
    }
    xma::Decoder d(channels, 48000);
    std::vector<i16> out;
    auto r = d.decode(data, bits, out);
    d.flush(out);
    const auto h = to_hex(blake3_128(std::span<const u8>(reinterpret_cast<const u8*>(out.data()), out.size() * 2)));
    std::printf("%llu ch%zu %zu %zu frame=%s %s n=%zu %.32s\n", static_cast<unsigned long long>(i), channels, len,
                bits, frame.c_str(), r ? "ok" : "err", out.size(), h.data());
  }
  return 0;
}

// refdiff xma-stream <cases>: formats/xma.h on buffers of whole packets with
// made headers and chains of frame lengths (packets without frames, the
// 0x7fff sentinel, lengths shorter than their own field, skipped packets, cut
// buffers), which random bytes hardly ever reach: read_frame_into and the
// next-frame rule frame by frame, the decoder over the chain, and
// Decoder::carry / resume in the middle of it (refdiff-rs src/xma_stream.rs).
static int xma_stream_cases(u64 cases) {
  Rng rng{0x0b0b};
  const auto put15 = [](std::vector<u8>& data, usize at, usize v) {
    for (usize k = 0; k < 15; ++k) {
      const usize bit = at + k;
      if (bit / 8 >= data.size()) return;
      const u8 mask = static_cast<u8>(0x80u >> (bit % 8));
      if ((v >> (14 - k)) & 1) data[bit / 8] |= mask;
      else data[bit / 8] &= static_cast<u8>(~mask);
    }
  };
  const auto fnv = [](std::span<const u8> b) {
    u64 h = 0xcbf2'9ce4'8422'2325ull;
    for (const u8 x : b) h = (h ^ x) * 0x100'0000'01b3ull;
    return h;
  };
  for (u64 i = 0; i < cases; ++i) {
    const usize channels = 1 + static_cast<usize>(rng.next() % 2);
    const usize packets = 1 + static_cast<usize>(rng.next() % 4);
    std::vector<u8> data(packets * 2048);
    for (auto& b : data) b = static_cast<u8>(rng.next());
    usize first0 = 0;
    for (usize p = 0; p < packets; ++p) {
      const u64 fa = rng.next() % 64;
      const u64 frames_of[6] = {0, 0, 1, 2, 3, fa};
      const u32 frames = static_cast<u32>(frames_of[rng.next() % 6]);
      const u64 f1 = rng.next() % 200;
      const u64 f2 = rng.next() % 2000;
      const u64 f4 = rng.next() % 0x8000;
      const u64 first_of[5] = {0, f1, f2, 0x7fff, f4};
      const u32 first = static_cast<u32>(first_of[rng.next() % 5]);
      const u64 sa = rng.next() % 256;
      const u64 skip_of[6] = {0, 0, 0, 0, 1, sa};
      const u32 skip = static_cast<u32>(skip_of[rng.next() % 6]);
      const u32 h = frames << 26 | first << 11 | static_cast<u32>(rng.next() % 8) << 8 | skip;
      for (usize k = 0; k < 4; ++k) data[p * 2048 + k] = static_cast<u8>(h >> (24 - 8 * k));
      if (p == 0) first0 = first;
    }
    const usize start = 32 + first0;
    usize at = start;
    for (u64 n = rng.next() % 12; n > 0; --n) {
      const u64 l0 = rng.next() % 700 + 16;
      const u64 l1 = rng.next() % 700 + 16;
      const u64 l2 = rng.next() % 3000 + 16;
      const u64 l4 = rng.next() % 16;
      const u64 l5 = rng.next() % 0x8000;
      const u64 len_of[6] = {l0, l1, l2, 0x7fff, l4, l5};
      const usize len = static_cast<usize>(len_of[rng.next() % 6]);
      put15(data, at, len);
      at += len;
    }
    if (rng.next() % 4 == 0) data.resize(static_cast<usize>(rng.next()) % (data.size() + 1));
    const u64 turn = rng.next() % 6;
    std::string line = std::format("{} ch{} p{} {}", i, channels, packets, data.size());
    std::optional<xma::Decoder> d(std::in_place, channels, 48000u);
    std::vector<i16> out;
    std::vector<u8> buf;
    std::optional<usize> pos = start;
    for (u64 step = 0; step < 24 && pos; ++step) {
      const auto meta = xma::read_frame_into(data, *pos, buf);
      if (!meta) {
        line += " -";
        break;
      }
      line += std::format(" {}/{}/{}/{}:{:x}", meta->start, meta->bits,
                          meta->next ? "Some(" + std::to_string(*meta->next) + ")" : std::string("None"), buf.size(),
                          fnv(buf));
      line += d->decode(buf, meta->bits, out) ? "+" : "!";
      if (step == turn) {
        const xma::Carry c = d->carry();
        const bool took = d.emplace(channels, 48000u).resume(c);
        line += took ? " R" : " r";
        line += std::format("{}.{}", c.block_len[0], c.block_len[1]);
      }
      pos = meta->next;
    }
    // A carry that need not fit.
    xma::Carry c = d->carry();
    static constexpr u16 kLens[5] = {128, 256, 512, 0, 384};
    c.block_len[0] = kLens[rng.next() % 5];
    c.block_len[1] = kLens[rng.next() % 5];
    if (rng.next() % 5 == 0) c.samples.pop_back();
    xma::Decoder other(1 + static_cast<usize>(rng.next() % 2), 48000);
    line += other.resume(c) ? " R" : " r";
    other.flush(out);
    d->flush(out);
    const auto h = to_hex(blake3_128(std::span<const u8>(reinterpret_cast<const u8*>(out.data()), out.size() * 2)));
    std::printf("%s n=%zu %.32s\n", line.c_str(), out.size(), h.data());
  }
  return 0;
}

static int sgd5_cases(const char* corpus_path, u64 cases) {
  std::vector<u8> corpus;
  {
    auto m = MappedFile::open_read(Path(corpus_path));
    if (!m) return 2;
    corpus.assign(m->bytes().begin(), m->bytes().end());
  }
  auto rd = [&](usize o) {
    u32 v;
    std::memcpy(&v, corpus.data() + o, 4);
    return static_cast<usize>(v);
  };
  std::vector<std::pair<u32, std::vector<u8>>> entries;
  usize p = 4;
  for (usize k = 0, cnt = rd(0); k < cnt; ++k) {
    const usize un = rd(p), pl = rd(p + 4);
    entries.emplace_back(static_cast<u32>(un),
                         std::vector<u8>(corpus.begin() + static_cast<std::ptrdiff_t>(p + 8),
                                         corpus.begin() + static_cast<std::ptrdiff_t>(p + 8 + pl)));
    p += 8 + pl;
  }
  auto put32 = [](std::vector<u8>& f, u32 v) {
    for (int k = 0; k < 4; ++k) f.push_back(static_cast<u8>(v >> (8 * k)));
  };
  Rng rng{0x5d5d};
  for (u64 i = 0; i < cases; ++i) {
    std::vector<u8> f;
    if (rng.next() % 4 != 0) f.insert(f.end(), {'S', 'G', 'D', '5'});
    const u64 junk = rng.next() % 64;
    for (u64 k = 0; k < junk; ++k) f.push_back(static_cast<u8>(rng.next()));
    const u64 nrec = 1 + rng.next() % 4;
    for (u64 r = 0; r < nrec; ++r) {
      const usize nlen = 1 + static_cast<usize>(rng.next() % 45);
      std::vector<u8> name(nlen);
      for (auto& c : name) c = static_cast<u8>(0x21 + rng.next() % 94);
      if (rng.next() % 8 == 0) {
        const usize at = static_cast<usize>(rng.next()) % nlen;
        name[at] = static_cast<u8>(rng.next() % 0x21);
      }
      const u8 lenb = rng.next() % 10 == 0 ? static_cast<u8>(rng.next()) : static_cast<u8>(nlen + 1);
      f.push_back(lenb);
      f.insert(f.end(), name.begin(), name.end());
      f.push_back(rng.next() % 12 == 0 ? 1 : 0);
      static constexpr u8 kinds[5] = {0x32, 0x41, 0x3c, 0x40, 0x42};
      f.push_back(kinds[rng.next() % 5]);
      const auto& e = entries[static_cast<usize>(rng.next()) % entries.size()];
      std::vector<u8> packed = e.second;
      u32 un = e.first;
      switch (rng.next() % 10) {
        case 0: {
          const u64 k = 1 + rng.next() % 3;
          for (u64 q = 0; q < k; ++q) {
            if (!packed.empty()) {
              const usize at = static_cast<usize>(rng.next()) % packed.size();
              packed[at] = static_cast<u8>(rng.next());
            }
          }
          break;
        }
        case 1: {
          const usize l = packed.empty() ? 0 : static_cast<usize>(rng.next()) % packed.size();
          packed.resize(l);
          break;
        }
        case 2: un = un + 1; break;
        case 3: un = un == 0 ? 0 : un - 1; break;
        case 4: packed.push_back(static_cast<u8>(rng.next())); break;
        case 5: un = (64u << 20) + static_cast<u32>(rng.next() % 2); break;
        case 6: {
          const usize at = packed.empty() ? 0 : static_cast<usize>(rng.next()) % packed.size();
          const u64 bit = rng.next() % 8;
          if (!packed.empty()) packed[at] ^= static_cast<u8>(1u << bit);
          break;
        }
        default: break;
      }
      u32 n = static_cast<u32>(packed.size()) + 12;
      u32 n2 = n;
      switch (rng.next() % 16) {
        case 0: n = static_cast<u32>(rng.next() % 16); n2 = n; break;
        case 1: n2 = n2 + 1; break;
        case 2: n = n + static_cast<u32>(rng.next() % 64); n2 = n; break;
        default: break;
      }
      put32(f, n);
      put32(f, 0x000DDCE7u);
      put32(f, n2);
      put32(f, un);
      f.insert(f.end(), packed.begin(), packed.end());
      const u64 j2 = rng.next() % 16;
      for (u64 k = 0; k < j2; ++k) f.push_back(static_cast<u8>(rng.next()));
    }
    if (rng.next() % 6 == 0) {
      const usize l = static_cast<usize>(rng.next()) % (f.size() + 1);
      f.resize(l);
    }
    std::printf("%llu %d", static_cast<unsigned long long>(i), sgd5::is_sgd5(f) ? 1 : 0);
    for (const auto& r : sgd5::records(f)) {
      const auto nm = r.name.value_or(std::string_view("-"));
      std::printf(" %zu:%.*s:%02x:", r.offset, static_cast<int>(nm.size()), nm.data(), r.kind);
      if (auto o = r.unpack()) {
        const auto h = to_hex(blake3_128(*o));
        std::printf("%.32s/%zu", h.data(), o->size());
      } else {
        std::printf("none");
      }
    }
    std::printf("\n");
  }
  return 0;
}

static std::string hexs(std::string_view t) {
  static constexpr char d[] = "0123456789abcdef";
  std::string o;
  for (const char ch : t) {
    const u8 b = static_cast<u8>(ch);
    o += d[b >> 4];
    o += d[b & 15];
  }
  return o;
}

static int settings_file_cases(const char* path) {
  namespace sf = hle::settings::file;
  namespace gs = game::settings;
  std::printf("default %s\n", hexs(sf::default_text()).c_str());
  for (usize i = 0; i < gs::SETTINGS.size(); ++i) {
    const auto& st = gs::SETTINGS[i];
    std::printf("setting %zu %.*s [%.*s] [%s] [%s]\n", i, static_cast<int>(st.key.size()), st.key.data(),
                static_cast<int>(sf::section(st.page).size()), sf::section(st.page).data(), sf::values(st).c_str(),
                sf::when(st.when).c_str());
  }
  auto m = MappedFile::open_read(Path(path));
  if (!m) return 2;
  const auto c = m->bytes();
  auto u32at = [&](usize p) { u32 v; std::memcpy(&v, c.data() + p, 4); return v; };
  const u32 n = u32at(0);
  usize p = 4;
  for (u32 i = 0; i < n; ++i) {
    const usize len = u32at(p);
    p += 4;
    const std::string_view text(reinterpret_cast<const char*>(c.data() + p), len);
    p += len;
    auto f = sf::File::parse(text);
    std::string e, st;
    for (const auto& en : f.entries()) {
      if (!e.empty()) e += '|';
      e += std::to_string(en.line) + ":" + std::string(en.key) + "=" + std::string(en.value);
    }
    for (const usize l : f.strays()) {
      if (!st.empty()) st += ',';
      st += std::to_string(l);
    }
    std::printf("case %u entries [%s] strays [%s]\n", i, e.c_str(), st.c_str());
    const usize sets = c[p++];
    for (usize k = 0; k < sets; ++k) {
      const usize idx = (c[p] | (usize{c[p + 1]} << 8)) % gs::SETTINGS.size();
      const usize vl = c[p + 2];
      const std::string_view v(reinterpret_cast<const char*>(c.data() + p + 3), vl);
      p += 3 + vl;
      f.set(gs::SETTINGS[idx].key, v, gs::SETTINGS[idx].page);
    }
    std::printf("case %u text %s\n", i, hexs(f.text()).c_str());
  }
  return 0;
}

static int zlib_cases(const char* path) {
  auto m = MappedFile::open_read(Path(path));
  if (!m) return 2;
  const auto c = m->bytes();
  auto u32at = [&](usize p) { u32 v; std::memcpy(&v, c.data() + p, 4); return v; };
  const u32 n = u32at(0);
  usize p = 4;
  for (u32 i = 0; i < n; ++i) {
    const usize out_len = u32at(p), len = u32at(p + 4);
    const auto src = c.subspan(p + 8, len);
    p += 8 + len;
    std::vector<u8> out(out_len);
    if (const auto w = deflate::zlib_inflate(src, out))
      std::printf("%u ok %zu %08x\n", i, *w, crc32(0, std::span<const u8>(out).first(*w)));
    else
      std::printf("%u fail\n", i);
  }
  return 0;
}

static int crash_pure(const char* path) {
  auto m = MappedFile::open_read(Path(path));
  if (!m) return 2;
  const auto c = m->bytes();
  u32 n;
  std::memcpy(&n, c.data(), 4);
  usize p = 4;
  for (u32 i = 0; i < n; ++i) {
    const usize len = c[p + 8];
    const auto b = c.subspan(p + 9, len);
    p += 9 + len;
    u8 w[15] = {};
    std::memcpy(w, b.data(), std::min<usize>(len, 15));
    const auto l = crash::detail::clwb_len(std::span<const u8, 15>(w));
    const auto lp = crash::detail::clwb_loop(b);
    u64 a, d;
    std::memcpy(&a, w, 8);
    std::memcpy(&d, w + 7, 8);
    std::string ls = l ? std::to_string(*l) : "-";
    std::string lps = lp ? std::to_string(lp->base) + "/" + std::to_string(lp->limit) + "/" + std::to_string(lp->len) : "-";
    std::printf("%u %s %s %u %u\n", i, ls.c_str(), lps.c_str(), crash::detail::cmp_flags(a, d), crash::detail::cmp_flags(a, a));
  }
  return 0;
}

static int reloc_cases(const char* path) {
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string kind, file;
    if (!(ls >> kind >> file)) continue;
    const std::wstring wide(file.begin(), file.end());
    HMODULE h = LoadLibraryExW(wide.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    const std::string name = Path(file).filename().string();
    if (h == nullptr) {
      std::printf("%s load-failed\n", name.c_str());
      continue;
    }
    const uptr base = reinterpret_cast<uptr>(h) & ~uptr{3};
    if (kind == "ends") {
      std::vector<u32> starts;
      u32 v;
      while (ls >> v) starts.push_back(v);
      std::string out = name + " ends";
      for (const auto& e : relocate::function_ends(base, starts)) out += e ? " " + std::to_string(*e) : std::string(" -");
      std::printf("%s\n", out.c_str());
      continue;
    }
    std::string spec;
    ls >> spec;
    std::vector<relocate::Moved> moved;
    std::istringstream ss(spec);
    std::string r;
    while (std::getline(ss, r, ',')) {
      const auto c = r.find(':');
      moved.push_back({static_cast<u32>(std::stoul(r.substr(0, c))), static_cast<u32>(std::stoul(r.substr(c + 1))), 0,
                       0xFFFFFFFFu});
    }
    std::string out = name + " search";
    for (usize k = 0; k <= moved.size(); ++k) {
      auto res = relocate::search(base, moved);
      if (!res && res.error().code == relocate::MoveErrc::Sites && res.error().want == 0xFFFFFFFFu) {
        const auto& e = res.error();
        out += " sites(" + std::to_string(e.range) + "," + std::to_string(e.at) + "," + std::to_string(e.got) + ")";
        moved[e.range].sites = e.got;
        continue;
      }
      if (!res) {
        const auto& e = res.error();
        const auto a2 = [&](const char* n) { return std::string(n) + "(" + std::to_string(e.at) + "," + std::to_string(e.range) + ")"; };
        switch (e.code) {
          case relocate::MoveErrc::Headers: out += " err Headers"; break;
          case relocate::MoveErrc::Sites:
            out += " err Sites(" + std::to_string(e.range) + "," + std::to_string(e.at) + "," + std::to_string(e.got) + "," + std::to_string(e.want) + ")";
            break;
          case relocate::MoveErrc::Pointer: out += " err " + a2("Pointer"); break;
          case relocate::MoveErrc::ImageRelative: out += " err " + a2("ImageRelative"); break;
          case relocate::MoveErrc::Extra: out += " err " + a2("Extra"); break;
          default: out += " err other"; break;
        }
        break;
      }
      u64 hsh = 0xcbf29ce484222325ULL;
      for (const auto& st : res->sites) {
        const u32 vals[2] = {st.field, static_cast<u32>(st.range)};
        for (const u32 vv : vals)
          for (int b = 0; b < 4; ++b) hsh = (hsh ^ ((vv >> (8 * b)) & 0xFF)) * 0x100000001b3ULL;
      }
      char buf[128];
      std::snprintf(buf, sizeof buf, " ok %zu %016llx %u %u %zu", res->sites.size(), static_cast<unsigned long long>(hsh),
                    res->lowest, res->highest, res->code.size());
      out += buf;
      break;
    }
    std::printf("%s\n", out.c_str());
  }
  return 0;
}

static int insn_cases(const char* path) {
  auto m = MappedFile::open_read(Path(path));
  if (!m) return 2;
  const auto c = m->bytes();
  auto rd32 = [&](usize o) { u32 v; std::memcpy(&v, c.data() + o, 4); return v; };
  const u32 n = rd32(0);
  usize p = 4;
  for (u32 i = 0; i < n; ++i) {
    u64 ip;
    std::memcpy(&ip, c.data() + p, 8);
    const usize len = c[p + 8];
    const auto b = c.subspan(p + 9, len);
    p += 9 + len;
    const auto d = console_insn::classify(b, ip);
    if (d.has_op)
      std::printf("%u short=%s %s next=%llu\n", i, d.short_ ? "true" : "false", console_insn::debug(d.op).c_str(),
                  static_cast<unsigned long long>(d.next));
    else
      std::printf("%u short=%s\n", i, d.short_ ? "true" : "false");
  }
  return 0;
}

static int insn_math(u64 n) {
  Rng rng{0x5e4a};
  for (u64 i = 0; i < n; ++i) {
    const u64 a = rng.next(), b = rng.next();
    const u8 len = static_cast<u8>(rng.next()), index = static_cast<u8>(rng.next());
    const u64 r1 = rng.next();
    const u64 rax = r1 >> (rng.next() % 64);
    u64 limit;
    switch (rng.next() % 4) {
      case 0: limit = rng.next(); break;
      case 1: limit = rax + rng.next() % 100000; break;
      case 2: limit = rax - rng.next() % 1000; break;
      default: limit = ~u64{0} - rng.next() % 300; break;
    }
    u64 max;
    switch (rng.next() % 3) {
      case 0: max = 0; break;
      case 1: max = rng.next() % 50; break;
      default: max = rng.next(); break;
    }
    const auto f = console_insn::field_of(a);
    const auto run = console_insn::zero_loop_run(rax, limit, max);
    std::printf("%llu %llu %llu (%u, %u) %u %u Run { iterations: %llu, rax: %llu, flags: %u, more: %s }\n",
                static_cast<unsigned long long>(i),
                static_cast<unsigned long long>(console_insn::extrq(a, len, index)),
                static_cast<unsigned long long>(console_insn::insertq(a, b, len, index)), f.first, f.second,
                console_insn::cmp_flags(a, b), console_insn::cmp_flags(a, a + b % 3),
                static_cast<unsigned long long>(run.iterations), static_cast<unsigned long long>(run.rax), run.flags,
                run.more ? "true" : "false");
  }
  return 0;
}

static int decode_fuzz(u64 n) {
  ZydisDecoder dec;
  if (!ZYAN_SUCCESS(ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) return 2;
  // As iced-x86 by default (and a Zen 2, which has no MPX): 0F 1A/1B are hint NOPs.
  ZydisDecoderEnableMode(&dec, ZYDIS_DECODER_MODE_MPX, ZYAN_FALSE);
  static constexpr u8 kLead[16] = {0x0F, 0x66, 0xF2, 0xF3, 0x48, 0x4C, 0xC4, 0xC5, 0x62, 0x8F, 0x0F, 0x0F, 0x67, 0xF0, 0x2E, 0x41};
  static constexpr u8 kEsc[8] = {0x01, 0x78, 0x79, 0x0D, 0x0F, 0x38, 0x3A, 0xAE};
  Rng rng{0xdec0};
  ZydisDecodedInstruction insn;
  ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
  for (u64 i = 0; i < n; ++i) {
    u8 b[16];
    for (auto& x : b) x = static_cast<u8>(rng.next());
    const usize lead = static_cast<usize>(rng.next() % 4);
    for (usize k = 0; k < lead; ++k) b[k] = kLead[rng.next() % 16];
    if (rng.next() % 3 == 0) {
      b[lead] = 0x0F;
      b[lead + 1] = kEsc[rng.next() % 8];
    }
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, b, sizeof b, &insn, ops))) {
      std::printf("%llu inv\n", static_cast<unsigned long long>(i));
      continue;
    }
    bool rip = false;
    for (u8 k = 0; k < insn.operand_count; ++k)
      if (ops[k].type == ZYDIS_OPERAND_TYPE_MEMORY && (ops[k].mem.base == ZYDIS_REGISTER_RIP || ops[k].mem.base == ZYDIS_REGISTER_EIP)) rip = true;
    const unsigned doff = insn.raw.disp.size ? insn.raw.disp.offset : 0u;
    const unsigned ioff = insn.raw.imm[0].size ? insn.raw.imm[0].offset : 0u;
    std::printf("%llu %u d%u/%u i%u/%u %s\n", static_cast<unsigned long long>(i), static_cast<unsigned>(insn.length), doff,
                static_cast<unsigned>(insn.raw.disp.size / 8), ioff, static_cast<unsigned>(insn.raw.imm[0].size / 8), rip ? "r" : "-");
  }
  return 0;
}

static int decode_cases(int argc, char** argv) {
  ZydisDecoder dec;
  if (!ZYAN_SUCCESS(ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) return 2;
  // As iced-x86 by default (and a Zen 2, which has no MPX): 0F 1A/1B are hint NOPs.
  ZydisDecoderEnableMode(&dec, ZYDIS_DECODER_MODE_MPX, ZYAN_FALSE);
  for (int a = 2; a < argc; ++a) {
    auto mapped = MappedFile::open_read(Path(argv[a]));
    if (!mapped) continue;
    const auto file = mapped->bytes();
    Arena arena;
    auto info = pe::ImageInfo::parse(file, arena);
    if (!info) continue;
    std::span<const u8> code;
    for (const auto& sec : info->sections) {
      if (sec.name != ".text") continue;
      const usize size = std::min<usize>(sec.virtual_size == 0 ? sec.file_size : std::min(sec.virtual_size, sec.file_size), file.size() - std::min<usize>(sec.file_offset, file.size()));
      code = file.subspan(std::min<usize>(sec.file_offset, file.size()), size);
      break;
    }
    if (code.data() == nullptr) continue;
    code = code.first(std::min<usize>(code.size(), usize{2} << 20));
    const std::string name = Path(argv[a]).filename().string();
    std::printf("file %s %zu\n", name.c_str(), code.size());
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    for (usize pos = 0; pos < code.size();) {
      if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + pos, code.size() - pos, &insn, ops))) {
        std::printf("%zx inv\n", pos);
        ++pos;
        continue;
      }
      bool rip = false;
      for (u8 k = 0; k < insn.operand_count; ++k)
        if (ops[k].type == ZYDIS_OPERAND_TYPE_MEMORY && (ops[k].mem.base == ZYDIS_REGISTER_RIP || ops[k].mem.base == ZYDIS_REGISTER_EIP)) rip = true;
      const unsigned doff = insn.raw.disp.size ? insn.raw.disp.offset : 0u;
      const unsigned ioff = insn.raw.imm[0].size ? insn.raw.imm[0].offset : 0u;
      std::printf("%zx %u d%u/%u i%u/%u %s\n", pos, static_cast<unsigned>(insn.length), doff,
                  static_cast<unsigned>(insn.raw.disp.size / 8), ioff,
                  static_cast<unsigned>(insn.raw.imm[0].size / 8), rip ? "r" : "-");
      pos += insn.length;
    }
  }
  return 0;
}

static int prepare_cases(int argc, char** argv) {
  for (int a = 2; a < argc; ++a) {
    auto mapped = MappedFile::open_read(Path(argv[a]));
    if (!mapped || mapped->bytes().empty()) continue;
    const std::vector<u8> orig(mapped->bytes().begin(), mapped->bytes().end());
    const std::string name = Path(argv[a]).filename().string();
    Rng rng{orig.size()};  // same seed as the Rust half (the file length)
    for (u32 v = 0; v < 201; ++v) {
      std::vector<u8> b = orig;
      if (v > 0) {
        for (int k = 0; k < 4; ++k) {
          const bool anywhere = rng.next() % 3 == 0;
          const usize lim = anywhere ? b.size() : (b.size() < 4096 ? b.size() : 4096);
          const usize at = static_cast<usize>(rng.next()) % lim;
          b[at] = static_cast<u8>(rng.next());
        }
      }
      Arena arena;
      auto r = loader::prepare(b, arena);
      if (r) {
        const auto h = to_hex(blake3_128(r->bytes));
        std::printf("%s %u ok %.32s %s\n", name.c_str(), v, h.data(), r->file_name().c_str());
      } else {
        std::printf("%s %u err\n", name.c_str(), v);
        const auto t = errc_text(r.error().code);
        std::fprintf(stderr, "%s %u %.*s\n", name.c_str(), v, static_cast<int>(t.size()), t.data());
      }
    }
  }
  return 0;
}

// `refdiff gpu-leaf <n>`: larp-gpu primitive.rs and sampler.rs on cases
// both harnesses draw from the same splitmix64 stream. Prints hashes per
// block of half conversions, the expanded bytes per rectangle case, and every
// sampler field.
namespace gpu_leaf {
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
u64 fnv(u64 h, u64 x) {
  for (int i = 0; i < 8; ++i) h = (h ^ ((x >> (i * 8)) & 0xff)) * 0x0100'0000'01b3ull;
  return h;
}
}  // namespace gpu_leaf

static int gpu_leaf_cases(u64 n) {
  using namespace gpu_leaf;
  namespace pr = larp::gpu::primitive;
  for (u32 block = 0; block < 16; ++block) {
    u64 h = 0xcbf2'9ce4'8422'2325ull;
    for (u32 i = 0; i < 4096; ++i) h = fnv(h, std::bit_cast<u32>(pr::half_to_f32(static_cast<u16>(block * 4096 + i))));
    std::printf("h2f %u %016llx\n", block, static_cast<unsigned long long>(h));
  }
  Mix m{2020};
  static constexpr u32 kLow[] = {0, 1, 0xfff, 0x1000, 0x1001, 0x1fff, 0x2000, 0x3000, 0x7fffff};
  for (u32 e = 0; e < 256; ++e) {
    u64 h = 0xcbf2'9ce4'8422'2325ull;
    for (u32 k = 0; k < 512; ++k) {
      const u32 man = k < 9 ? kLow[k] : static_cast<u32>(m.next()) & 0x7fffff;
      const u32 bits = (k & 1) << 31 | e << 23 | man;
      h = fnv(h, pr::f32_to_half(std::bit_cast<f32>(bits)));
    }
    std::printf("f2h %u %016llx\n", e, static_cast<unsigned long long>(h));
  }
  static constexpr u32 kFormats[] = {2, 6, 16, 41, 10, 34, 54, 11, 35, 28, 29, 87, 91, 0, 3, 99};
  for (u64 c = 0; c < n; ++c) {
    const usize stride = 1 + m.below(48);
    const usize rects = m.below(4);
    std::vector<pr::Element> el(m.below(5));
    for (auto& x : el) x = {m.below(static_cast<u32>(stride) + 8), kFormats[m.below(16)]};
    std::vector<u8> src(rects * 3 * stride + m.below(3));
    const bool floats = m.below(2) == 0;
    for (usize i = 0; i < src.size(); ++i) src[i] = static_cast<u8>(m.next());
    if (floats)  // mostly ordinary numbers, so the arithmetic is exercised and not only NaNs
      for (usize i = 0; i + 4 <= src.size(); i += 4) {
        const f32 v = static_cast<f32>(static_cast<i32>(m.below(20001)) - 10000) / 997.0f;
        std::memcpy(&src[i], &v, 4);
      }
    std::vector<u8> dst(rects * 6 * stride);
    pr::expand_rects(src, dst, stride, el);
    u64 h = 0xcbf2'9ce4'8422'2325ull;
    for (const u8 b : dst) h = (h ^ b) * 0x0100'0000'01b3ull;
    std::printf("rect %llu %016llx\n", static_cast<unsigned long long>(c), static_cast<unsigned long long>(h));
  }
  for (u64 c = 0; c < n; ++c) {
    std::array<u32, 27> w{};
    for (auto& x : w) x = static_cast<u32>(m.next());
    for (const usize i : {1, 2, 3, 5}) w[i] = m.below(5);
    for (const usize i : {6, 7, 8}) w[i] = m.below(6);
    w[13] = m.below(20);
    w[16] = m.below(10);
    for (const usize i : {9, 10, 11}) w[i] = std::bit_cast<u32>(static_cast<f32>(m.below(64)) / 4.0f);
    const auto d = larp::gpu::sampler::console(w);
    std::printf("smp %llu %d %d %d %d %08x %u %d %08x %08x %08x %08x %08x %08x\n", static_cast<unsigned long long>(c),
                d.filter, d.address_u, d.address_v, d.address_w, std::bit_cast<u32>(d.mip_lod_bias), d.max_anisotropy,
                d.comparison_func, std::bit_cast<u32>(d.border_color[0]), std::bit_cast<u32>(d.border_color[1]),
                std::bit_cast<u32>(d.border_color[2]), std::bit_cast<u32>(d.border_color[3]),
                std::bit_cast<u32>(d.min_lod), std::bit_cast<u32>(d.max_lod));
  }
  return 0;
}

// `refdiff gpu-formats <n>`: larp-gpu resource.rs's format tables for every
// format number, and mip_count on random descriptions (same stream and
// field order as the Rust harness).
static int gpu_formats_cases(u64 n) {
  namespace fm = larp::gpu::formats;
  for (u32 f = 0; f < 300; ++f) {
    const auto e = fm::element(f);
    if (e)
      std::printf("fmt %u %llu/%llu %u %u\n", f, static_cast<unsigned long long>(e->first),
                  static_cast<unsigned long long>(e->second), fm::pc_format(f), fm::family(f));
    else
      std::printf("fmt %u - %u %u\n", f, fm::pc_format(f), fm::family(f));
  }
  gpu_leaf::Mix m{1950};
  for (u64 c = 0; c < n; ++c) {
    const u64 r = m.next();
    fm::ResourceDesc d{};
    d.dimension = static_cast<u32>(m.next() % 5);
    d.width = m.next() >> (r % 64);
    d.height = static_cast<u32>(m.next()) >> (r % 32);
    d.depth_or_array_size = static_cast<u16>(static_cast<u16>(m.next()) >> (r % 16));
    d.mip_levels = (r & 0x100) != 0 ? u16{0} : static_cast<u16>(m.next() % 20);
    std::printf("mip %llu %u\n", static_cast<unsigned long long>(c), fm::mip_count(d));
  }
  return 0;
}

// `refdiff gpu-records <n>`: larp-gpu descriptor.rs's record codecs and
// shape hash (same stream and order as the Rust harness).
static int gpu_records_cases(u64 n) {
  namespace ds = larp::gpu::descriptor;
  gpu_leaf::Mix m{1240};
  static constexpr u32 kSizes[8] = {0, 255, 16383, 16384, 16640, 4u << 20, (4u << 20) - 256, 16385};
  for (u64 c = 0; c < n; ++c) {
    const u64 a0 = m.next();
    const u64 address = a0 >> (m.next() % 24 + 12);
    const u64 r = m.next();
    u32 size;
    if (r % 3 == 0) {
      size = kSizes[(r >> 8) % 8];
    } else {
      const u32 x = static_cast<u32>(m.next());
      size = x >> (r % 32);
    }
    const auto unsigned_c = static_cast<unsigned long long>(c);
    if (const auto w = ds::constant_words(address, size)) {
      const auto v = ds::constant_of((*w)[0], (*w)[1]);
      std::printf("cbv %llu %08x %08x %llx %u\n", unsigned_c, (*w)[0], (*w)[1],
                  static_cast<unsigned long long>(v.address), v.size);
    } else {
      std::printf("cbv %llu none\n", unsigned_c);
    }
    const u32 shape = static_cast<u32>(m.next()) & ((1u << 22) - 1);
    const u64 placed = m.next() & ((u64{1} << 40) - 1);
    const auto w = ds::placed_words(shape, placed);
    const auto b = ds::placed_bits(w[0], w[1]);
    std::printf("pl %llu %08x %08x %u %llx\n", unsigned_c, w[0], w[1], b.shape, static_cast<unsigned long long>(b.bits));
    ds::Shape sh;
    sh.unordered = (m.next() & 1) == 1;
    for (u32& x : sh.resource) x = static_cast<u32>(m.next());
    for (u32& x : sh.rest) x = static_cast<u32>(m.next());
    std::printf("sh %llu %016llx\n", unsigned_c, static_cast<unsigned long long>(ds::shape_hash(sh)));
  }
  return 0;
}

// `refdiff gfx10 <n>`: larp-shader gfx10/mod.rs's decoder on synthetic
// programs (same stream and word shapes as the Rust harness).
namespace gfx10_cases {
std::vector<u8> program(gpu_leaf::Mix& m) {
  const u64 n = 1 + m.next() % 64;
  std::vector<u32> words;
  for (u64 i = 0; i < n; ++i) {
    const u64 k = m.next() % 10;
    u32 w;
    if (k <= 3) {
      w = static_cast<u32>(m.next());
    } else if (k == 4) {
      w = 0xBF81'0000;
    } else if (k == 5) {
      const u32 op = static_cast<u32>(m.next() % 12);
      const u32 back = static_cast<u16>(static_cast<i16>(static_cast<i32>(m.next() % 16) - 8));
      w = 0xBF80'0000 | op << 16 | back;
    } else if (k == 6) {
      w = static_cast<u32>(m.next()) & 0x7FFF'FFFF;
    } else if (k == 7) {
      w = 0x8000'0000 | (static_cast<u32>(m.next()) & 0x3FFF'FFFF);
    } else if (k == 8) {
      w = 0xD400'0000 | (static_cast<u32>(m.next()) & 0x03FF'FFFF);
    } else {
      w = 0xC000'0000 | (static_cast<u32>(m.next()) & 0x3FFF'FFFF);
    }
    words.push_back(w);
  }
  words.push_back(0xBF81'0000);
  std::vector<u8> bytes(words.size() * 4);
  std::memcpy(bytes.data(), words.data(), bytes.size());
  return bytes;
}
}  // namespace gfx10_cases

static int gfx10_cases_run(u64 n) {
  namespace g = larp::shader::gfx10;
  gpu_leaf::Mix m{10};
  for (u64 c = 0; c < n; ++c) {
    const auto code = gfx10_cases::program(m);
    const auto list = g::decode(code);
    const auto cc = static_cast<unsigned long long>(c);
    if (!list) {
      std::printf("%llu err %zx %.*s\n", cc, list.error().offset, static_cast<int>(list.error().reason.size()),
                  list.error().reason.data());
      continue;
    }
    std::printf("%llu ok %zu", cc, list->size());
    for (const auto& i : *list) {
      const auto e = g::encoding_name(i.encoding);
      const auto nm = i.name().value_or("?");
      std::printf(" %zx:%.*s:%x:%zu:%.*s", i.offset, static_cast<int>(e.size()), e.data(), i.opcode, i.words.size(),
                  static_cast<int>(nm.size()), nm.data());
    }
    std::printf("\n");
  }
  return 0;
}

// `refdiff gfx10-fields <n>`: larp-shader gfx10/fields.rs on synthetic
// instructions (same stream and text as the Rust harness).
namespace gfx10_fields_cases {
namespace g = larp::shader::gfx10;
std::string b(bool x) { return x ? "1" : "0"; }
std::string op(const g::Operand& o) {
  char buf[64];
  switch (o.kind) {
    case g::Operand::Scalar: std::snprintf(buf, sizeof buf, "s%ux%u", o.code, o.dwords); break;
    case g::Operand::Vector: std::snprintf(buf, sizeof buf, "v%ux%u", o.code, o.dwords); break;
    case g::Operand::Const: std::snprintf(buf, sizeof buf, "c%u", o.code); break;
    case g::Operand::Literal: std::snprintf(buf, sizeof buf, "l%x", o.literal); break;
    case g::Operand::Attr: std::snprintf(buf, sizeof buf, "a%u.%u.%u", o.code, o.dwords, o.high ? 1u : 0u); break;
  }
  return buf;
}
std::string opt(const std::optional<g::Operand>& o) { return o ? op(*o) : "-"; }
std::string list(const std::vector<g::Operand>& v) {
  std::string s = "[";
  for (usize i = 0; i < v.size(); ++i) s += (i ? "," : "") + op(v[i]);
  return s + "]";
}
std::string cache(const g::Cache& c) { return b(c.glc) + b(c.slc) + b(c.dlc); }
std::string num(i64 v) { return std::to_string(v); }
std::string text(const g::Fields& f) {
  namespace gf = g::fields;
  if (auto* x = std::get_if<gf::Sop>(&f)) return "sop " + opt(x->dst) + " " + list(x->src) + " " + (x->imm ? num(*x->imm) : "-");
  if (auto* x = std::get_if<gf::Sopp>(&f)) return "sopp " + num(x->imm);
  if (auto* x = std::get_if<gf::Smem>(&f))
    return "smem " + opt(x->data) + " " + op(x->base) + " " + num(x->offset) + " " + op(x->soffset) + " " + cache(x->cache);
  if (auto* v = std::get_if<g::Valu>(&f)) {
    std::string sd = "-", dp = "-";
    if (v->sdwa) sd = num(v->sdwa->dst_sel) + "." + num(v->sdwa->dst_unused) + "." + num(v->sdwa->src_sel[0]) + "." +
                      num(v->sdwa->src_sel[1]) + "." + num(v->sdwa->sext);
    if (v->dpp) {
      if (v->dpp->kind == g::Dpp::Row) {
        dp = "r" + num(v->dpp->ctrl) + "." + num(v->dpp->row_mask) + "." + num(v->dpp->bank_mask) + "." +
             b(v->dpp->bound_ctrl) + "." + b(v->dpp->fi);
      } else {
        char buf[16];
        std::snprintf(buf, sizeof buf, "%x", v->dpp->sel);
        dp = std::string("q") + buf + "." + b(v->dpp->fi);
      }
    }
    return "valu " + opt(v->dst) + " " + opt(v->carry) + " " + list(v->src) + " " + num(v->neg) + " " + num(v->abs) +
           " " + num(v->neg_hi) + " " + num(v->opsel) + " " + num(v->opsel_hi) + " " + b(v->clamp) + " " +
           num(v->omod) + " " + sd + " " + dp;
  }
  if (auto* x = std::get_if<gf::Vintrp>(&f)) return "vintrp " + op(x->dst) + " " + op(x->src) + " " + op(x->attr);
  if (auto* x = std::get_if<gf::Ds>(&f))
    return "ds " + opt(x->dst) + " " + opt(x->addr) + " " + list(x->data) + " " + num(x->offset0) + " " +
           num(x->offset1) + " " + b(x->gds);
  if (auto* x = std::get_if<gf::Buffer>(&f))
    return "buf " + opt(x->data) + " " + op(x->addr) + " " + op(x->rsrc) + " " + op(x->soffset) + " " +
           num(x->offset) + " " + b(x->offen) + " " + b(x->idxen) + " " + (x->format ? num(*x->format) : "-") + " " +
           b(x->lds) + " " + b(x->tfe) + " " + cache(x->cache);
  if (auto* x = std::get_if<gf::Image>(&f))
    return "img " + op(x->data) + " " + list(x->addr) + " " + op(x->rsrc) + " " + opt(x->sampler) + " " +
           num(x->dmask) + " " + num(x->dim) + " " + b(x->unorm) + b(x->r128) + b(x->a16) + b(x->d16) + b(x->tfe) +
           b(x->lwe) + " " + cache(x->cache);
  if (auto* x = std::get_if<gf::Flat>(&f))
    return "flat " + opt(x->dst) + " " + opt(x->addr) + " " + opt(x->data) + " " + opt(x->saddr) + " " +
           num(x->offset) + " " + b(x->lds) + " " + cache(x->cache);
  const auto& x = std::get<gf::Exp>(f);
  std::string s = "exp " + num(x.target) + " ";
  for (usize i = 0; i < 4; ++i) s += (i ? "," : "") + opt(x.src[i]);
  return s + " " + b(x.compr) + b(x.done) + b(x.vm);
}
}  // namespace gfx10_fields_cases

static int gfx10_fields_run(u64 n) {
  namespace g = larp::shader::gfx10;
  gpu_leaf::Mix m{11};
  for (u64 c = 0; c < n; ++c) {
    const auto encoding = static_cast<g::Encoding>(m.next() % 20);
    const auto opcode = static_cast<u16>(m.next() % (encoding == g::Encoding::Vop3 ? 0x400 : 0x100));
    const usize len = 1 + static_cast<usize>(m.next() % 5);
    g::Instruction inst;
    inst.encoding = encoding;
    inst.opcode = opcode;
    for (usize i = 0; i < len; ++i) inst.words.push_back(static_cast<u32>(m.next()));
    if ((encoding == g::Encoding::Vop1 || encoding == g::Encoding::Vop2 || encoding == g::Encoding::Vopc) &&
        m.next() % 4 == 0) {
      static constexpr u32 kForms[] = {0xF9, 0xFA, 0xE9, 0xEA};
      inst.words[0] = (inst.words[0] & ~0x1FFu) | kForms[m.next() % 4];
    }
    const bool wave64 = m.next() % 2 == 1;
    const auto f = g::decode_fields(inst, wave64);
    const auto e = g::encoding_name(encoding);
    const auto nm = inst.name().value_or("?");
    std::printf("%llu %.*s %x %.*s %s\n", static_cast<unsigned long long>(c), static_cast<int>(e.size()), e.data(),
                opcode, static_cast<int>(nm.size()), nm.data(), gfx10_fields_cases::text(f).c_str());
  }
  return 0;
}

// `refdiff gfx10-text <n>`: larp-shader gfx10/sp3.rs on synthetic
// instructions (same stream as the Rust harness).
static int gfx10_text_run(u64 n) {
  namespace g = larp::shader::gfx10;
  gpu_leaf::Mix m{12};
  for (u64 c = 0; c < n; ++c) {
    const auto encoding = static_cast<g::Encoding>(m.next() % 20);
    const auto opcode = static_cast<u16>(m.next() % (encoding == g::Encoding::Vop3 ? 0x400 : 0x100));
    const usize len = 1 + static_cast<usize>(m.next() % 5);
    g::Instruction inst;
    inst.encoding = encoding;
    inst.opcode = opcode;
    for (usize i = 0; i < len; ++i) inst.words.push_back(static_cast<u32>(m.next()));
    if ((encoding == g::Encoding::Vop1 || encoding == g::Encoding::Vop2 || encoding == g::Encoding::Vopc) &&
        m.next() % 4 == 0) {
      static constexpr u32 kForms[] = {0xF9, 0xFA, 0xE9, 0xEA};
      inst.words[0] = (inst.words[0] & ~0x1FFu) | kForms[m.next() % 4];
    }
    if (m.next() % 3 == 0) inst.words[0] &= ~0xFFFFu | static_cast<u32>(m.next() % 0x400);
    const bool wave64 = m.next() % 2 == 1;
    inst.offset = 4 * static_cast<usize>(m.next() % 0x1000);
    std::printf("%llu %s\n", static_cast<unsigned long long>(c), g::text(inst, wave64).c_str());
  }
  return 0;
}

// `refdiff dxbc <n>`: larp-shader dxbc.rs and dxil.rs on synthetic
// containers, damaged a half of the time (same stream as the Rust harness).
namespace dxbc_cases {
std::vector<u8> bytes(gpu_leaf::Mix& m, u64 n) {
  std::vector<u8> b;
  for (u64 i = 0; i < n; ++i) b.push_back(static_cast<u8>(m.next()));
  return b;
}
void put(std::vector<u8>& out, const std::vector<u8>& b) { out.insert(out.end(), b.begin(), b.end()); }
void put32(std::vector<u8>& out, u32 v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void put_str(std::vector<u8>& out, const char* s) { out.insert(out.end(), s, s + 4); }
std::vector<u8> program(gpu_leaf::Mix& m) {
  const u32 k = static_cast<u32>(m.next() % 20), major = static_cast<u32>(m.next() % 7),
            minor = static_cast<u32>(m.next() % 10);
  const u32 version = k << 16 | major << 4 | minor;
  std::vector<u8> pre, bc{0x42, 0x43, 0xC0, 0xDE}, trail;
  if (m.next() % 3 == 0) {
    put_str(pre, "XDAT");
    const u64 n = m.next() % 8;
    put(pre, bytes(m, n));
  }
  put(bc, bytes(m, m.next() % 24));
  if (m.next() % 3 == 0) {
    put(trail, bytes(m, m.next() % 4));
    put_str(trail, "xbop");
    put(trail, bytes(m, m.next() % 4));
  }
  while ((24 + pre.size() + bc.size() + trail.size()) % 4 != 0) trail.push_back(0);
  const usize total = 24 + pre.size() + bc.size() + trail.size();
  const u32 dv = static_cast<u32>(m.next());
  std::vector<u8> out;
  put32(out, version);
  put32(out, static_cast<u32>(total / 4));
  put_str(out, "DXIL");
  put32(out, dv);
  put32(out, 16 + static_cast<u32>(pre.size()));
  put32(out, static_cast<u32>(bc.size()));
  put(out, pre);
  put(out, bc);
  put(out, trail);
  return out;
}
std::vector<u8> container(gpu_leaf::Mix& m) {
  const usize n = static_cast<usize>(m.next() % 4);
  std::vector<std::pair<std::array<u8, 4>, std::vector<u8>>> parts;
  for (usize i = 0; i < n; ++i) {
    const u64 kind = m.next() % 4;
    if (kind == 0) {
      parts.push_back({{'D', 'X', 'I', 'L'}, program(m)});
    } else if (kind == 1) {
      parts.push_back({{'S', 'T', 'A', 'T'}, program(m)});
    } else if (kind == 2) {
      const u64 l = m.next() % 20;
      parts.push_back({{'H', 'A', 'S', 'H'}, bytes(m, l)});
    } else {
      const auto f = bytes(m, 4);
      const u64 l = m.next() % 20;
      parts.push_back({{f[0], f[1], f[2], f[3]}, bytes(m, l)});
    }
  }
  std::vector<u8> out;
  put_str(out, "DXBC");
  put(out, bytes(m, 16));
  out.insert(out.end(), {1, 0, 0, 0});
  usize total = 0x20 + 4 * n;
  std::vector<u32> offsets;
  for (const auto& p : parts) {
    offsets.push_back(static_cast<u32>(total));
    total += 8 + p.second.size();
  }
  put32(out, static_cast<u32>(total));
  put32(out, static_cast<u32>(n));
  for (const u32 o : offsets) put32(out, o);
  for (const auto& [f, b] : parts) {
    out.insert(out.end(), f.begin(), f.end());
    put32(out, static_cast<u32>(b.size()));
    put(out, b);
  }
  switch (m.next() % 6) {
    case 0: {
      const usize at = static_cast<usize>(m.next() % out.size());
      out[at] = static_cast<u8>(m.next());
      break;
    }
    case 1: out.resize(static_cast<usize>(m.next() % (out.size() + 1))); break;
    case 2: put(out, bytes(m, m.next() % 8)); break;
    default: break;
  }
  return out;
}
std::string kind_name(larp::shader::ShaderKind k) {
  static constexpr const char* kNames[] = {"Pixel",        "Vertex",   "Geometry",   "Hull",    "Domain",
                                           "Compute",      "Library",  "RayGeneration", "Intersection",
                                           "AnyHit",       "ClosestHit", "Miss",     "Callable", "Mesh",
                                           "Amplification", "Node"};
  const u16 raw = static_cast<u16>(k);
  return raw <= 15 ? kNames[raw] : std::format("Unknown({})", raw);
}
}  // namespace dxbc_cases

static int dxbc_run(u64 n) {
  namespace s = larp::shader;
  gpu_leaf::Mix m{13};
  for (u64 c = 0; c < n; ++c) {
    const auto data = dxbc_cases::container(m);
    std::string line = std::format("{} ", c);
    const auto k = s::Container::parse(data);
    if (!k) {
      line += "err " + k.error().message();
    } else {
      line += std::format("ok {} v{}.{} d{:02x} [", k->size, k->major, k->minor, k->digest[15]);
      for (const auto& p : k->parts) line += std::format(" {}@{}+{}", p.fourcc.text(), p.offset, p.data.size());
      line += " ]";
      for (const auto& p : k->parts) {
        if (p.fourcc != s::fourcc::kDxil && p.fourcc != s::fourcc::kStat) continue;
        const auto d = s::DxilProgram::parse(p.data);
        if (!d) {
          line += std::format(" | {} err {}", p.fourcc.text(), d.error().message());
          continue;
        }
        const auto x = d->xbox_extras();
        line += std::format(" | {} {} sm{}.{} dv{:x} bc{} pre{} tr{} std{} xdat{} xbop{}", p.fourcc.text(),
                            dxbc_cases::kind_name(d->kind), d->sm_major, d->sm_minor, d->dxil_version,
                            d->bitcode.size(), d->prefix.size(), d->trailer.size(), d->is_standard_layout() ? 1 : 0,
                            x.xdat ? 1 : 0, x.xbop ? 1 : 0);
      }
    }
    std::printf("%s\n", line.c_str());
  }
  return 0;
}

// `refdiff native <n>`: larp-shader native.rs on synthetic DXIL part data
// (XDAT -> XBCH zlib stored blocks -> FSSM), damaged at every layer at a low
// rate (same stream and text as the Rust harness).
namespace native_cases {
using Buf = std::vector<u8>;
void put32(Buf& b, usize at, u32 v) { std::memcpy(b.data() + at, &v, 4); }
void put64(Buf& b, usize at, u64 v) { std::memcpy(b.data() + at, &v, 8); }
void push32(Buf& b, u32 v) { b.resize(b.size() + 4); put32(b, b.size() - 4, v); }
void push64(Buf& b, u64 v) { b.resize(b.size() + 8); put64(b, b.size() - 8, v); }
void random(gpu_leaf::Mix& m, Buf& b, usize at, usize n) {
  for (usize i = 0; i < n; ++i) b[at + i] = static_cast<u8>(m.next());
}
void append(gpu_leaf::Mix& m, Buf& b, usize n) {
  for (usize i = 0; i < n; ++i) b.push_back(static_cast<u8>(m.next()));
}
Buf zlib_stored(const Buf& data) {
  Buf out{0x78, 0x01};
  usize at = 0;
  do {
    const usize n = std::min<usize>(65535, data.size() - at);
    const bool last = at + n == data.size();
    out.push_back(last ? 1 : 0);
    const u16 len = static_cast<u16>(n), nlen = static_cast<u16>(~len);
    out.insert(out.end(), {static_cast<u8>(len), static_cast<u8>(len >> 8), static_cast<u8>(nlen), static_cast<u8>(nlen >> 8)});
    out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + n));
    at += n;
  } while (at < data.size());
  u32 a = 1, b = 0;
  for (const u8 x : data) a = (a + x) % 65521, b = (b + a) % 65521;
  const u32 s = b << 16 | a;
  out.insert(out.end(), {static_cast<u8>(s >> 24), static_cast<u8>(s >> 16), static_cast<u8>(s >> 8), static_cast<u8>(s)});
  return out;
}
constexpr usize kSlotAt[8] = {0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x48, 0x60};
constexpr usize kData[8] = {0x10, 0x10, 0x10, 0x10, 0x190, 0xE00, 0x460, 0x40};
Buf fssm(gpu_leaf::Mix& m) {
  Buf p(0x68, 0);
  put64(p, 0, m.next() % 16 == 0 ? 5 : 6);
  for (usize at = 0x08; at < 0x68; at += 8) put64(p, at, 0xDEAD'BEEF'DEAD'BEEF);
  for (usize s = 0; s < 8; ++s) {
    if (m.next() % 3 != 0) continue;
    const usize start = p.size();
    put64(p, kSlotAt[s], start);
    p.resize(start + 0x54 + kData[s], 0);
    const usize code_len = 4 * static_cast<usize>(m.next() % 64);
    const usize code_at = p.size();
    append(m, p, code_len);
    const usize layout_n = static_cast<usize>(m.next() % 4), layout_at = p.size();
    append(m, p, 20 * layout_n);
    const usize used_n = static_cast<usize>(m.next() % 4), used_at = p.size();
    append(m, p, 20 * used_n);
    put64(p, start, code_at);
    put64(p, start + 8, code_len);
    put32(p, start + 0x14, static_cast<u32>(m.next()));
    put64(p, start + 0x28, layout_at);
    put64(p, start + 0x30, used_at);
    put32(p, start + 0x38, static_cast<u32>(layout_n));
    put32(p, start + 0x3c, static_cast<u32>(used_n));
    put32(p, start + 0x4c, static_cast<u32>(m.next()));
    const u32 lo = static_cast<u32>(m.next() % 0x110);
    const u32 hi = static_cast<u32>(m.next() % 256);
    put32(p, start + 0x50, lo | hi << 20);
    const usize e = start + 0x54;
    if (s == 5) {
      const usize n = static_cast<usize>(m.next() % 6);
      put32(p, e + 0x124, m.next() % 20 == 0 ? 40 : static_cast<u32>(n));
      for (usize i = 0; i < n; ++i) random(m, p, e + 0x24 + 8 * i, 8);
      put32(p, e + 0x134, static_cast<u32>(m.next()));
      put32(p, e + 0x138, static_cast<u32>(m.next()));
      const usize psize = static_cast<usize>(m.next() % 12);
      put32(p, e + 0x148, static_cast<u32>(psize));
      for (usize mrt = 0; mrt < 8; ++mrt) {
        const usize at = e + 0x14c + mrt * 404;
        u32 off = 0xFFFF'FFFF;
        if (m.next() % 3 == 0) off = static_cast<u32>(m.next() % (code_len / 4 + 2));
        put32(p, at, off);
        for (usize i = 0; i < psize; ++i) put32(p, at + 4 + 360 + 4 * i, static_cast<u32>(m.next()));
      }
    } else if (s == 4 || s == 6) {
      const usize n = static_cast<usize>(m.next() % 6);
      put32(p, e + 0xc4, m.next() % 20 == 0 ? 40 : static_cast<u32>(n));
      for (usize i = 0; i < n; ++i) random(m, p, e + 0x24 + 5 * i, 5);
      const usize k = static_cast<usize>(m.next() % 6);
      put32(p, e + 0x188, static_cast<u32>(k));
      for (usize i = 0; i < k; ++i) random(m, p, e + 0xc8 + 6 * i, 6);
      if (s == 6) {
        put32(p, e + 0x194, static_cast<u32>(m.next()));
        random(m, p, e + 0x448, 8);
      }
    } else if (s == 7) {
      for (usize k = 0; k < 4; ++k) put32(p, e + 0x24 + 4 * k, static_cast<u32>(m.next()));
    }
  }
  Buf out{'F', 'S', 'S', 'M'};
  push32(out, m.next() % 16 == 0 ? 0x100 : 0x101);
  const u64 extra = m.next() % 16 == 0 ? 1 : 0;
  push64(out, p.size() + extra);
  out.insert(out.end(), p.begin(), p.end());
  if (m.next() % 5 == 0) {
    const usize at = static_cast<usize>(m.next() % out.size());
    out[at] = static_cast<u8>(m.next());
  }
  return out;
}
Buf xbch(gpu_leaf::Mix& m) {
  const Buf f = fssm(m);
  const Buf z = zlib_stored(f);
  Buf out{'X', 'B', 'C', 'H'};
  push32(out, m.next() % 16 == 0 ? 2 : 3);
  push64(out, z.size() + (m.next() % 16 == 0 ? 5 : 0));
  push64(out, f.size() + (m.next() % 16 == 0 ? 1 : 0));
  out.insert(out.end(), z.begin(), z.end());
  if (m.next() % 8 == 0) {
    const usize at = 0x18 + static_cast<usize>(m.next() % z.size());
    out[at] = static_cast<u8>(m.next());
  }
  return out;
}
Buf part(gpu_leaf::Mix& m) {
  Buf out;
  append(m, out, 0x18);
  const char* tag = m.next() % 10 == 0 ? "XDAX" : "XDAT";
  out.insert(out.end(), tag, tag + 4);
  const usize count = 1 + static_cast<usize>(m.next() % 3);
  push32(out, m.next() % 20 == 0 ? 70 : static_cast<u32>(count));
  push32(out, 0x24);
  const usize table = out.size();
  out.resize(table + 12 * count, 0);
  for (usize i = 0; i < count; ++i) {
    u32 kind;
    Buf blob;
    if (m.next() % 3 == 0) {
      append(m, blob, static_cast<usize>(m.next() % 32));
      kind = 7;
    } else {
      blob = xbch(m);
      kind = 0x0d;
    }
    const usize at = out.size();
    const u32 size = static_cast<u32>(blob.size()) + (m.next() % 12 == 0 ? 1000 : 0);
    out.insert(out.end(), blob.begin(), blob.end());
    put32(out, table + 12 * i, kind);
    put32(out, table + 12 * i + 4, static_cast<u32>(at));
    put32(out, table + 12 * i + 8, size);
  }
  return out;
}
namespace s = larp::shader;
std::string usage(s::Usage u) {
  const u8 r = static_cast<u8>(u);
  return r == 6 ? "Generic" : r == 7 ? "ClipDistance" : std::format("Other({})", r);
}
std::string root(s::RootType t) {
  static constexpr const char* kNames[] = {"Constants", "Descriptor", nullptr, "Table", "ImmediateSampler",
                                           "ResourceHeap", "SamplerHeap"};
  const u32 r = static_cast<u32>(t);
  return (r < 7 && kNames[r]) ? kNames[r] : std::format("Other({})", r);
}
std::string resource(s::ResourceType t) {
  static constexpr const char* kNames[] = {"Srv", "Sampler", "Cbv", "Uav"};
  const u8 r = static_cast<u8>(t);
  return r < 4 ? kNames[r] : std::format("Other({})", r);
}
std::string stage(s::HwStage h) {
  static constexpr const char* kNames[] = {"Ls", "Hs", "Es", "Gs", "Vs", "Ps", "Ms", "Cs"};
  return kNames[static_cast<usize>(h)];
}
template <class T, class F>
std::string joined(const std::vector<T>& v, F&& f, const char* sep = ",") {
  std::string out;
  for (usize i = 0; i < v.size(); ++i) out += (i ? sep : "") + f(v[i]);
  return out;
}
std::string outputs(const std::vector<s::VsOutput>& o) {
  return joined(o, [](const s::VsOutput& x) {
    return std::format("{}/{}/{}/{}/{}", usage(x.usage), x.row, x.param, x.fp16 ? 1 : 0, x.pack2 ? 1 : 0);
  });
}
u64 fnv(const std::vector<u8>& b) {
  u64 h = 0xcbf2'9ce4'8422'2325ull;
  for (const u8 x : b) h = (h ^ x) * 0x100'0000'01b3ull;
  return h;
}
std::string opt(std::optional<u8> o) { return o ? std::to_string(*o) : "-"; }
std::string program_text(const s::NativeProgram& p) {
  std::string out = std::format("{} w{} g{} L[", stage(p.stage), p.wave64 ? 1 : 0, p.vgprs);
  out += joined(p.layout, [](const s::RootParam& r) {
    return std::format("{}/{}/{}/{}/{}/{}", root(r.root), r.table_offset_dwords, r.sgprs, r.base_register, r.user_data, r.slot);
  });
  out += "] U[";
  out += joined(p.used, [](const s::UsedResource& u) {
    return std::format("{}/{}/{}/{}/{}/{}/{}/{}", resource(u.kind), root(u.root), u.table_offset_dwords, u.lower_bound,
                       u.stride, u.dwords, u.user_data, u.slot);
  });
  out += "] ";
  if (std::holds_alternative<std::monostate>(p.io)) {
    out += "none";
  } else if (const auto* v = std::get_if<s::VsIo>(&p.io)) {
    out += std::format("vs I[{}] O[{}]", joined(v->inputs, [](const s::VsInput& i) {
      return std::format("{}/{}/{}/{}", usage(i.usage), i.row, i.mask, i.vgpr);
    }), outputs(v->outputs));
  } else if (const auto* ps = std::get_if<s::PsIo>(&p.io)) {
    out += std::format("ps I[{}] a{:x} d{:x} P[{}]", joined(ps->inputs, [](const s::PsInput& i) {
      return std::format("{}/{}/{}/{}/{}/{}/{}/{}", usage(i.usage), i.row, i.mask, i.attr, i.flat ? 1 : 0, i.fp16 ? 1 : 0,
                         i.pack2 ? 1 : 0, i.row2);
    }), ps->input_addr, ps->db_shader_control, joined(ps->patches, [](const s::ExportPatch& q) {
      return std::format("{}@{}:{}", q.mrt, q.offset, joined(q.code, [](u32 w) { return std::format("{:x}", w); }, "."));
    }));
  } else if (const auto* c = std::get_if<s::ComputeIo>(&p.io)) {
    const auto [ids, info] = c->system_sgprs();
    out += std::format("cs {:x} {}x{}x{} u{} s{}.{}.{}.{} i{} t{} l{}", c->rsrc2, c->threads[0], c->threads[1],
                       c->threads[2], c->user_sgprs(), opt(ids[0]), opt(ids[1]), opt(ids[2]), opt(info),
                       c->initialized_sgprs(), c->thread_id_vgprs(), c->lds_bytes());
  } else {
    const auto& x = std::get<s::MeshIo>(p.io);
    out += std::format("ms O[{}] c{:x} t{} v{} p{} y{} l{}", outputs(x.outputs), x.clip_cntl, x.threads, x.max_vertices,
                       x.max_primitives, x.topology, x.lds_bytes);
  }
  out += std::format(" code{}:{:x}", p.code.size(), fnv(p.code));
  return out;
}
}  // namespace native_cases

static int native_run(u64 n) {
  gpu_leaf::Mix m{14};
  for (u64 c = 0; c < n; ++c) {
    const auto data = native_cases::part(m);
    const auto list = larp::shader::native_programs(data);
    if (!list) {
      std::printf("%llu err %s\n", static_cast<unsigned long long>(c), list.error().message().c_str());
      continue;
    }
    std::string line = std::format("{} ok {}", c, list->size());
    for (const auto& p : *list) line += " | " + native_cases::program_text(p);
    std::printf("%s\n", line.c_str());
  }
  return 0;
}

namespace ir_cases {
namespace ir = larp::shader::ir;
std::string reg(ir::Reg r) {
  if (r.is_scc()) return "scc";
  return std::format("{}{}", r.is_s() ? 'S' : 'V', r.n());
}
std::string pairs(const ir::Access& list) {
  std::string s;
  for (const auto& [r, v] : list) {
    if (!s.empty()) s += ',';
    s += std::format("{}={}", reg(r), v.id);
  }
  return s;
}
std::string nums(const std::vector<usize>& list) {
  std::string s;
  for (const usize x : list) {
    if (!s.empty()) s += ',';
    s += std::to_string(x);
  }
  return s;
}
std::string dump(const ir::Program& p) {
  std::string s = std::format("w{} g{} in[{}]", p.wave64 ? 1 : 0, p.vgprs, pairs(p.inputs));
  for (usize i = 0; i < p.blocks.size(); ++i) {
    const auto& b = p.blocks[i];
    s += std::format(" B{}@{:x} p[{}] phi[", i, b.offset, nums(b.preds));
    for (usize k = 0; k < b.phis.size(); ++k) {
      const auto& f = b.phis[k];
      if (k) s += ',';
      s += std::format("{}={}<-", reg(f.reg), f.value.id);
      for (usize a = 0; a < f.args.size(); ++a) {
        if (a) s += '.';
        s += std::to_string(f.args[a].id);
      }
    }
    s += "]";
    for (const auto& inst : b.insts) {
      std::string words;
      for (usize w = 0; w < inst.machine.words.size(); ++w) {
        if (w) words += '.';
        words += std::format("{:x}", inst.machine.words[w]);
      }
      s += std::format(" {:x}:{}:{} r[{}] w[{}]", inst.machine.offset, inst.name(), words, pairs(inst.reads),
                       pairs(inst.writes));
    }
    switch (b.exit.kind) {
      case ir::Exit::Jump: s += std::format(" J{}", b.exit.taken); break;
      case ir::Exit::Branch: s += std::format(" B{}/{}", b.exit.taken, b.exit.not_taken); break;
      case ir::Exit::End: s += " E"; break;
      case ir::Exit::Indirect: s += " I"; break;
    }
  }
  return s;
}
u64 fnv(std::string_view b) {
  u64 h = 0xcbf2'9ce4'8422'2325ull;
  for (const char x : b) h = (h ^ static_cast<u8>(x)) * 0x100'0000'01b3ull;
  return h;
}
std::string brief(const ir::Program& p) { return std::format("{}:{:x}", p.blocks.size(), fnv(dump(p))); }
// A stripped form; "panic" where the Rust panics (see the top of ir.h).
template <class F>
std::string stripped(F&& f) {
  (void)ir::detail::rename_failed();
  const std::optional<ir::Program> p = f();
  if (ir::detail::rename_failed()) return "panic";
  return p ? brief(*p) : "-";
}
}  // namespace ir_cases

// `refdiff ir <file> [n]`: builds the SSA form of each program of the file
// (`wave64 vgprs words...` per line, from the Rust's `refdiff ir-gen`), the
// first n if given, and runs the IR's transforms on it.
static int ir_run(const char* path, u64 limit) {
  namespace ir = larp::shader::ir;
  using namespace ir_cases;
  std::ifstream in(path);
  if (!in) return 2;
  std::string line;
  for (u64 c = 0; c < limit && std::getline(in, line); ++c) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    std::vector<std::string_view> parts;
    for (usize at = 0; at <= line.size();) {
      usize end = line.find(' ', at);
      if (end == std::string::npos) end = line.size();
      parts.push_back(std::string_view(line).substr(at, end - at));
      at = end + 1;
    }
    if (parts.size() < 2) return 2;
    const bool wave64 = parts[0] == "1";
    const u16 vgprs = static_cast<u16>(std::strtoul(std::string(parts[1]).c_str(), nullptr, 10));
    std::vector<u8> code;
    for (usize i = 2; i < parts.size(); ++i) {
      const u32 w = static_cast<u32>(std::strtoul(std::string(parts[i]).c_str(), nullptr, 16));
      for (u32 k = 0; k < 4; ++k) code.push_back(static_cast<u8>(w >> (8 * k)));
    }
    (void)ir::detail::rename_failed();
    const auto built = ir::build(code, wave64, vgprs);
    if (!built) {
      if (built.error().reason == ir::kUnreachableJoin) std::printf("%llu panic\n", static_cast<unsigned long long>(c));
      else std::printf("%llu err %s\n", static_cast<unsigned long long>(c), built.error().message().c_str());
      continue;
    }
    const ir::Program& p = *built;
    std::string out = std::format("{} {}", c, dump(p));
    out += " | eo " + stripped([&] { return ir::without_early_outs(p); });
    out += " | eog " + stripped([&] { return ir::with_gone(true, [&] { return ir::without_early_outs(p); }); });
    out += " | sk " + stripped([&] { return ir::without_skips(p, false); });
    out += " | skd " + stripped([&] { return ir::with_gone(true, [&] { return ir::without_skips(p, true); }); });
    // (release 06c7b857: the deep form once more without the cautious half of the stall guard)
    out += " | sko " + stripped([&] { return ir::without_stall_guard([&] { return ir::without_skips(p, true); }).first; });
    out += " | ways ";
    const auto ways = ir::ways(p);
    for (usize i = 0; i < ways.size(); ++i) {
      if (i) out += ',';
      out += ways[i] ? std::format("{}/{}/{}", ways[i]->to, ways[i]->header, ways[i]->against ? 1 : 0) : "-";
    }
    out += " | left ";
    const auto left = ir::left(p);
    for (usize i = 0; i < left.size(); ++i) {
      const auto& l = left[i];
      std::vector<usize> region;
      for (usize x = 0; x < l.region.size(); ++x)
        if (l.region[x]) region.push_back(x);
      if (i) out += ';';
      out += std::format("{}:{}:{}:{}", l.block, nums(region), l.ends ? 1 : 0, l.to ? std::to_string(*l.to) : "-");
    }
    // Thread the first join that only jumps on, from its first predecessor.
    out += " | th ";
    std::optional<usize> join;
    for (usize j = 0; j < p.blocks.size() && !join; ++j)
      if (p.blocks[j].preds.size() >= 2 && p.blocks[j].exit.kind == ir::Exit::Jump) join = j;
    if (!join) {
      out += "-";
    } else {
      const std::tuple<usize, usize, usize> edge{p.blocks[*join].preds[0], *join, p.blocks[*join].exit.taken};
      (void)ir::detail::rename_failed();
      const auto t = ir::thread_edges(p, std::span(&edge, 1));
      if (t) out += brief(*t);
      else if (t.error().reason == ir::kUnreachableJoin) out += "panic";
      else out += "err " + t.error().message();
    }
    std::printf("%s\n", out.c_str());
  }
  return 0;
}

namespace spill_cases {
// The program of a line: decimal fields up to `|` (`wave64 vgprs stage io
// rsrc2`, the layout's count and its `user_data sgprs` pairs, the patches'
// count and each one's `offset count words...`), then the code's words in
// hex. `stage` is the hardware stage's number (7 compute); `io` 0 none,
// 1 compute, 2 pixel. A line without `|` is a program of `ir-gen` (`wave64
// vgprs words...`), taken as a compute program with 16 user SGPRs and 8
// spilled dwords.
std::optional<larp::shader::NativeProgram> parse(std::string_view line) {
  namespace s = larp::shader;
  std::vector<std::string_view> parts;
  for (usize at = 0; at <= line.size();) {
    usize end = line.find(' ', at);
    if (end == std::string_view::npos) end = line.size();
    parts.push_back(line.substr(at, end - at));
    at = end + 1;
  }
  const auto number = [](std::string_view text, int radix) {
    return std::strtoull(std::string(text).c_str(), nullptr, radix);
  };
  s::NativeProgram native;
  usize bar = 0;
  while (bar < parts.size() && parts[bar] != "|") ++bar;
  usize words = 2;
  if (bar == parts.size()) {
    if (parts.size() < 2) return std::nullopt;
    native.stage = s::HwStage::Cs;
    native.wave64 = parts[0] == "1";
    native.vgprs = static_cast<u16>(number(parts[1], 10));
    native.layout.push_back({s::RootType::Constants, 0, 8, 0, 16, 0});
    native.io = s::ComputeIo{16 << 1, {1, 1, 1}};
  } else {
    usize at = 0;
    bool short_line = false;
    const auto next = [&]() -> u64 {
      if (at >= bar) {
        short_line = true;
        return 0;
      }
      return number(parts[at++], 10);
    };
    native.wave64 = next() == 1;
    native.vgprs = static_cast<u16>(next());
    native.stage = static_cast<s::HwStage>(next() & 7);
    const u64 io = next();
    const u32 rsrc2 = static_cast<u32>(next());
    const u64 params = next();
    for (u64 slot = 0; slot < params && !short_line; ++slot) {
      const u8 user_data = static_cast<u8>(next());
      const u32 sgprs = static_cast<u32>(next());
      native.layout.push_back({s::RootType::Constants, 0, sgprs, 0, user_data, static_cast<u8>(slot)});
    }
    s::PsIo ps;
    const u64 patches = next();
    for (u64 mrt = 0; mrt < patches && !short_line; ++mrt) {
      s::ExportPatch patch;
      patch.mrt = static_cast<u8>(mrt);
      patch.offset = static_cast<u32>(next());
      const u64 count = next();
      for (u64 i = 0; i < count && !short_line; ++i) patch.code.push_back(static_cast<u32>(next()));
      ps.patches.push_back(std::move(patch));
    }
    if (short_line) return std::nullopt;
    if (io == 1) native.io = s::ComputeIo{rsrc2, {1, 1, 1}};
    else if (io == 2) native.io = std::move(ps);
    words = bar + 1;
  }
  for (usize i = words; i < parts.size(); ++i) {
    if (parts[i].empty()) continue;
    const u32 w = static_cast<u32>(number(parts[i], 16));
    for (u32 k = 0; k < 4; ++k) native.code.push_back(static_cast<u8>(w >> (8 * k)));
  }
  return native;
}
}  // namespace spill_cases

// `refdiff spill <file> [n]`: the SSA form of each native program of the file
// (from the Rust's `refdiff spill-gen`; see spill_cases::parse), the first n
// if given, with the loads of its spilled user-data table rewritten
// (spill.h): whether it has such a table, spill::build as a hash, then
// user_data on ir::build of the code as stored, in full, and once more on
// the result.
static int spill_run(const char* path, u64 limit) {
  namespace ir = larp::shader::ir;
  namespace spill = larp::shader::spill;
  std::ifstream in(path);
  if (!in) return 2;
  std::string line;
  for (u64 c = 0; c < limit && std::getline(in, line); ++c) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    const auto native = spill_cases::parse(line);
    if (!native) return 2;
    std::string out = std::format("{} sp{} b ", c, spill::is_spilled(*native) ? 1 : 0);
    (void)ir::detail::rename_failed();
    const auto built = spill::build(*native);
    if (built) out += ir_cases::brief(*built);
    else if (built.error().reason == spill::kPatchPastCode || built.error().reason == ir::kUnreachableJoin) out += "panic";
    else out += "err " + built.error().message();
    out += " | ";
    (void)ir::detail::rename_failed();
    auto p = ir::build(native->code, native->wave64, native->vgprs);
    if (p) {
      const usize n = spill::user_data(*p, *native);
      out += std::format("n{} {}", n, ir_cases::dump(*p));
      const usize again = spill::user_data(*p, *native);
      out += std::format(" | again{} {}", again, ir_cases::brief(*p));
    } else {
      out += "-";
    }
    std::printf("%s\n", out.c_str());
  }
  return 0;
}

namespace structure_cases {
namespace ir = larp::shader::ir;
namespace st = larp::shader::structure;
using ir_cases::fnv;

std::string atom(const st::Atom& a) {
  switch (a.kind) {
    case st::Atom::Lane: return std::format("L{}", a.value.id);
    case st::Atom::Uniform: return std::format("U{}", a.value.id);
    case st::Atom::Phi: return std::format("P{}", a.value.id);
    case st::Atom::Quad: return std::format("Q{}", a.value.id);
    case st::Atom::QuadLive: return std::format("K{}", a.value.id);
    case st::Atom::Opaque: return std::format("O{}.{}", a.value.id, a.high.id);
    case st::Atom::Constant: return std::format("C{:x}", a.constant);
  }
  return {};
}

// `list` joined by `with`, each item through `text`.
template <class L, class F>
std::string join(const L& list, std::string_view with, F&& text) {
  std::string s;
  bool first = true;
  for (const auto& x : list) {
    if (!first) s += with;
    first = false;
    s += text(x);
  }
  return s;
}
std::string num(st::Bool b) { return std::to_string(b.id); }

// The nodes under `roots`, by number: `id:atom?low:high`.
template <class N>
std::pair<usize, std::string> nodes(const N& node, std::vector<st::Bool> stack) {
  std::map<u32, std::tuple<st::Atom, st::Bool, st::Bool>> all;
  while (!stack.empty()) {
    const st::Bool b = stack.back();
    stack.pop_back();
    if (all.contains(b.id)) continue;
    if (const auto n = node(b)) {
      all.emplace(b.id, *n);
      stack.push_back(std::get<1>(*n));
      stack.push_back(std::get<2>(*n));
    }
  }
  return {all.size(), join(all, ",", [](const auto& e) {
            return std::format("{}:{}?{}:{}", e.first, atom(std::get<0>(e.second)), std::get<1>(e.second).id,
                               std::get<2>(e.second).id);
          })};
}

std::pair<usize, std::string> dump(const st::Structured& s) {
  std::vector<st::Bool> roots;
  std::string out = "x[";
  out += join(s.exits, ",", [&](const st::LaneExit& x) -> std::string {
    switch (x.kind) {
      case st::LaneExit::Jump: return std::format("J{}", x.taken);
      case st::LaneExit::Branch:
        roots.push_back(x.when);
        return std::format("B{}:{}/{}", x.when.id, x.taken, x.not_taken);
      case st::LaneExit::End: return "E";
      case st::LaneExit::Indirect: return "I";
    }
    return {};
  });
  out += "] g[";
  out += join(s.guards, ",", [&](const auto& g) {
    return join(g, ".", [&](const std::optional<st::Bool>& x) {
      if (x) roots.push_back(*x);
      return x ? num(*x) : std::string("-");
    });
  });
  out += "] r[";
  out += join(s.reach, ",", num);
  roots.insert(roots.end(), s.reach.begin(), s.reach.end());
  out += "] m[";
  out += join(s.masks, ",", [&](const auto& e) {
    roots.push_back(e.second);
    return std::format("{}={}", e.first.id, e.second.id);
  });
  out += "] h[";
  out += join(s.highs, ",", [](const auto& e) { return std::format("{}={}", e.first.id, e.second.id); });
  out += "] a[";
  out += join(s.active, ",", [](ir::Value v) { return std::to_string(v.id); });
  out += "] pm[";
  out += join(s.phi_masks, ",", [&](const auto& e) {
    roots.insert(roots.end(), e.second.begin(), e.second.end());
    return std::format("{}={}", e.first.id, join(e.second, ".", num));
  });
  out += "] w[";
  out += join(s.wide, ",", [](usize b) { return std::to_string(b); });
  out += "] wa[";
  out += join(s.wave_any, "", [](const std::optional<bool>& w) { return std::string(!w ? "-" : *w ? "1" : "0"); });
  out += "] ss[";
  out += join(s.scc_some, ",", [&](const auto& e) {
    roots.push_back(e.second);
    return std::format("{}={}", e.first.id, e.second.id);
  });
  out += "] l[";
  out += join(s.left, ",", [&](const auto& e) {
    roots.push_back(e.second);
    return std::format("{}={}", e.first, e.second.id);
  });
  out += "] rv[";
  out += join(s.revived, ",", [](const auto& e) { return std::format("{}.{}", e.first, e.second); });
  out += "] lk[";
  out += join(s.leaks, ",", [](usize b) { return std::to_string(b); });
  out += "] pb[";
  out += join(s.highs, ",", [&](const auto& e) {
    const auto b = s.mask_bits(e.second, e.first);
    return b ? num(*b) : std::string("-");
  });
  const auto [count, text] = nodes([&](st::Bool b) { return s.bools.node(b); }, roots);
  out += "] n[";
  out += text;
  out += "]";
  return {count, out};
}

st::Bool largest(const std::vector<st::Bool>& list) {
  return list.empty() ? st::kTrue : *std::max_element(list.begin(), list.end());
}
std::vector<st::Bool> guards_of(const st::Structured& s) {
  std::vector<st::Bool> guards;
  for (const auto& g : s.guards)
    for (const auto& x : g)
      if (x) guards.push_back(*x);
  return guards;
}

// Whether lanes can meet conditions of `s` at once, as '0'/'1' per question.
std::string meets(const st::Structured& s) {
  std::string bits;
  st::Meets seen;
  for (usize n = 0; n < s.exits.size(); ++n) {
    if (s.exits[n].kind != st::LaneExit::Branch) continue;
    for (const bool holds : {true, false}) {
      const std::array<std::pair<st::Bool, bool>, 2> all{{{s.reach[n], true}, {s.exits[n].when, holds}}};
      bits += s.bools.meet(all) ? '1' : '0';
      bits += s.bools.meet_seen(all, seen) ? '1' : '0';
    }
  }
  const std::vector<st::Bool> guards = guards_of(s);
  const st::Bool last = largest(s.reach);
  for (usize i = 0; i + 1 < guards.size() && i < 16; ++i) {
    const std::array<std::pair<st::Bool, bool>, 3> all{{{guards[i], true}, {guards[i + 1], false}, {last, true}}};
    bits += s.bools.meet_seen(all, seen) ? '1' : '0';
  }
  return bits;
}

// The table's operations on the reach conditions of `s`.
std::string ops(const st::Structured& s) {
  st::Bools b = s.bools;
  std::vector<std::string> out;
  std::vector<st::Bool> roots;
  for (usize i = 0; i + 1 < s.reach.size() && i + 1 < 8; ++i) {
    const st::Bool p = s.reach[i], q = s.reach[i + 1];
    const st::Bool x = b.xor_(p, q);
    const st::Bool a = b.and_(p, q);
    const st::Bool o = b.or_(p, q);
    const st::Bool n = b.not_(q);
    out.push_back(std::format("{}.{}.{}.{}.{}", x.id, a.id, o.id, n.id, b.implies(p, q) ? 1 : 0));
    roots.insert(roots.end(), {x, a, o, n});
  }
  const st::Bool big = largest(s.reach);
  const std::vector<st::Atom> support = b.support(big);
  out.push_back(join(support, "+", atom));
  if (!support.empty()) {
    const st::Bool var = b.var(support[0]).value_or(st::kFalse);
    const st::Bool f = roots.empty() ? st::kTrue : roots[0];
    const st::Bool c = b.compose(big, var, f);
    out.push_back(num(c));
    roots.push_back(c);
  }
  out.push_back(b.var(st::Atom::bits(0x1234)) ? "1" : "0");
  const st::Bool forgot = b.forget_where(big, [](usize born) { return born % 2 == 1; });
  out.push_back(num(forgot));
  roots.push_back(forgot);
  const auto text = nodes([&](st::Bool x) { return b.node(x); }, roots).second;
  return join(out, ",", [](const std::string& x) { return x; }) + " " + text;
}

// The conditions of `s` in the order they are lowered from.
std::string reordered(const st::Structured& s) {
  st::Reordered r(s.bools);
  std::vector<st::Bool> from;
  for (const auto& x : s.exits)
    if (x.kind == st::LaneExit::Branch) from.push_back(x.when);
  const std::vector<st::Bool> guards = guards_of(s);
  from.insert(from.end(), guards.begin(), guards.end());
  from.insert(from.end(), s.reach.begin(), s.reach.end());
  std::vector<std::string> out;
  std::vector<st::Bool> roots;
  for (const st::Bool x : from) {
    if (const auto y = r.import(s.bools, x)) {
      out.push_back(num(*y));
      roots.push_back(*y);
    } else {
      out.push_back("x");
    }
  }
  const auto text = nodes([&](st::Bool x) { return r.node(x); }, roots).second;
  return join(out, ",", [](const std::string& x) { return x; }) + " " + text;
}

std::string hashed(const std::string& text, bool full) {
  return full ? text : std::format("{}:{:x}", text.size(), fnv(text));
}

// The per-lane form: its dump (hashed unless `full`), the error, or "panic"
// where the Rust panics.
std::string shape(usize blocks, const std::expected<st::Structured, larp::shader::ShaderError>& made, bool full) {
  if (!made) return made.error().reason == st::kMalformedProgram ? "panic" : "err " + made.error().message();
  const auto [count, text] = dump(*made);
  return full ? text : std::format("{}:{}:{:x}", blocks, count, fnv(text));
}

// The per-lane form of a stripped form of the program.
template <class F>
std::string stripped(F&& f, bool full) {
  (void)ir::detail::rename_failed();
  const std::optional<ir::Program> q = f();
  if (ir::detail::rename_failed()) return "panic";
  if (!q) return "-";
  return shape(q->blocks.size(), st::structure(*q), full);
}
}  // namespace structure_cases

// `refdiff structure <file> [n] [full]`: the per-lane form (structure.h) of
// each program of the file (as `refdiff ir` reads it), the first n if given:
// of the program, of its stripped forms, with every other branch taken by the
// whole wave and without live quads; then what the lane booleans answer. The
// dumps are printed as hashes unless `full` is given.
static int structure_run(const char* path, u64 limit, bool full) {
  namespace ir = larp::shader::ir;
  namespace st = larp::shader::structure;
  using namespace structure_cases;
  std::ifstream in(path);
  if (!in) return 2;
  std::string line;
  for (u64 c = 0; c < limit && std::getline(in, line); ++c) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    std::vector<std::string_view> parts;
    for (usize at = 0; at <= line.size();) {
      usize end = line.find(' ', at);
      if (end == std::string::npos) end = line.size();
      parts.push_back(std::string_view(line).substr(at, end - at));
      at = end + 1;
    }
    if (parts.size() < 2) return 2;
    const bool wave64 = parts[0] == "1";
    const u16 vgprs = static_cast<u16>(std::strtoul(std::string(parts[1]).c_str(), nullptr, 10));
    std::vector<u8> code;
    for (usize i = 2; i < parts.size(); ++i) {
      const u32 w = static_cast<u32>(std::strtoul(std::string(parts[i]).c_str(), nullptr, 16));
      for (u32 k = 0; k < 4; ++k) code.push_back(static_cast<u8>(w >> (8 * k)));
    }
    (void)ir::detail::rename_failed();
    const auto built = ir::build(code, wave64, vgprs);
    if (!built) {
      std::printf("%llu -\n", static_cast<unsigned long long>(c));
      continue;
    }
    const ir::Program& p = *built;
    const auto made = st::structure(p);
    std::string out = std::format("{} st {}", c, shape(p.blocks.size(), made, full));
    out += " | eog " + stripped([&] { return ir::with_gone(true, [&] { return ir::without_early_outs(p); }); }, full);
    out += " | skd " + stripped([&] { return ir::with_gone(true, [&] { return ir::without_skips(p, true); }); }, full);
    // Every other block closed by a branch, as the whole wave takes it.
    std::set<usize> wide;
    for (usize b = 0; b < p.blocks.size(); b += 2)
      if (p.blocks[b].exit.kind == ir::Exit::Branch) wide.insert(b);
    out += " | wide " + shape(p.blocks.size(), st::structure_wide(p, wide), full);
    out += " | nq ";
    if (!st::live_quad_sources(p).empty())
      out += shape(p.blocks.size(), st::without_live_quads([&] { return st::structure(p); }), full);
    else
      out += "-";
    if (made) {
      out += " | meet " + hashed(meets(*made), full);
      out += " | ops " + hashed(ops(*made), full);
      out += " | ro " + hashed(reordered(*made), full);
    }
    std::printf("%s\n", out.c_str());
  }
  return 0;
}

namespace resource_cases {
namespace ir = larp::shader::ir;
namespace st = larp::shader::structure;
namespace rs = larp::shader::resource;
using larp::shader::HwStage;
using larp::shader::RootParam;
using larp::shader::RootType;

// The stage and root layout of line `c`.
std::pair<HwStage, std::vector<RootParam>> layout(u64 c) {
  gpu_leaf::Mix m{0x5eed'0000 + c};
  const u32 s = m.below(6);
  const HwStage stage = s < 3 ? HwStage::Cs : s == 3 ? HwStage::Ps : s == 4 ? HwStage::Vs : HwStage::Gs;
  const u32 count = 2 + m.below(4);
  u32 user = 0;
  std::vector<RootParam> out;
  for (u32 slot = 0; slot < count; ++slot) {
    RootParam p;
    switch (m.below(8)) {
      case 0: p.root = RootType::Constants, p.sgprs = 1 + m.below(3); break;
      case 1: p.root = RootType::Descriptor, p.sgprs = 2; break;
      case 2:
      case 3:
      case 4: p.root = RootType::Table, p.sgprs = 1; break;
      case 5: p.root = RootType::ResourceHeap, p.sgprs = 1; break;
      case 6: p.root = RootType::SamplerHeap, p.sgprs = 1; break;
      default: p.root = RootType::ImmediateSampler, p.sgprs = 0; break;
    }
    p.base_register = slot;
    p.user_data = static_cast<u8>(user);
    p.slot = static_cast<u8>(slot);
    out.push_back(p);
    user += p.sgprs;
  }
  return {stage, out};
}

std::string address(const rs::Address& a) {
  const std::string param = a.param == rs::kCode ? "C" : a.param == rs::kMemory ? "M" : std::to_string(a.param);
  return std::format("{}+{:x}{}", param, a.offset, a.dynamic ? std::format("+v{}", a.dynamic->id) : "");
}

std::string source(const rs::Source& s);
template <class List, class F>
std::string joined(const List& list, F&& text) {
  std::string out;
  bool first = true;
  for (const auto& x : list) {
    if (!first) out += ',';
    first = false;
    out += text(x);
  }
  return out;
}
std::string source(const rs::Source& s) {
  const auto args = [&] { return joined(s.args, [](const rs::Source& a) { return source(a); }); };
  switch (s.kind) {
    case rs::Source::Loaded: return std::format("L{}.{}.{}", s.load.first, s.load.second, s.first);
    case rs::Source::Built:
      return std::format("B({}|{:x}|{:x}.{:x})", address(s.address), s.bits, s.words[0], s.words[1]);
    case rs::Source::Constant: {
      std::string out = "K";
      for (usize i = 0; i < s.constant.size(); ++i) out += std::format("{}{:x}", i ? "." : "", s.constant[i]);
      return out;
    }
    case rs::Source::Phi: return std::format("P{}[{}]", s.block, args());
    case rs::Source::Select: return std::format("S{}[{}]", s.value.id, args());
    case rs::Source::Fetched: return std::format("F{}.{}.{}", s.load.first, s.load.second, s.first);
    case rs::Source::Lanes: return std::format("N{}[{}]", s.value.id, args());
    case rs::Source::LanePhi:
      return std::format("Q{}[{}]", s.block, joined(s.lane_args, [](const std::optional<rs::Source>& a) {
                           return a ? source(*a) : std::string("-");
                         }));
  }
  return "?";
}

std::string dump(const rs::Resources& r) {
  const auto site = [](const rs::Site& s) { return std::format("{}.{}", s.first, s.second); };
  std::string out = "p[";
  out += joined(r.params, [](const rs::Resources::Param& p) {
    return std::format("{}:{}:{}", p.value.id, p.param, p.dword);
  });
  out += "] s[";
  out += joined(r.scalar, [&](const auto& s) { return std::format("{}={}", site(s.first), address(s.second)); });
  out += "] d[";
  out += joined(r.descriptors, [&](const rs::Descriptor& d) {
    return std::format("{}{}{}/{}", site(d.site), d.role == rs::Role::Resource ? 'R' : 'S', source(d.source),
                       d.source.leaves().size());
  });
  out += "] rv[";
  out += joined(r.root_indexed_views, [](const rs::RootIndexedView& v) {
    return std::format("{}.{}.{}.{:x}.{}", v.table_slot, v.constant_slot, v.constant_dword, v.byte_offset, v.shift);
  });
  out += "] lc[";
  out += joined(r.lane_copied, site);
  out += "] wc[";
  out += joined(r.waterfall.compares, site);
  out += "] wr[";
  out += joined(r.waterfall.reads, [](ir::Value v) { return std::to_string(v.id); });
  out += "] wl[";
  out += joined(r.waterfall.loads, site);
  out += "] bvh[";
  out += joined(r.bvh, [&](const auto& b) {
    return b.second.kind == rs::BvhNodes::Resource
               ? std::format("{}=R", site(b.first))
               : std::format("{}=M{:x}.{:x}", site(b.first), b.second.word1, b.second.word3);
  });
  out += "]";
  return out;
}

// What tracking gives: the dump (hashed unless `full`), the error, or "panic"
// where the Rust panics.
std::string shape(const std::expected<rs::Resources, larp::shader::ShaderError>& made, bool full) {
  if (!made) return made.error().reason == rs::kMalformedProgram ? "panic" : "err " + made.error().message();
  const std::string text = dump(*made);
  return full ? text : std::format("ok {}:{:x}", text.size(), ir_cases::fnv(text));
}
}  // namespace resource_cases

// `refdiff resource <file> [n] [full]`: tracks the resources (resource.h) of
// each program of the file (as `refdiff ir` reads it), the first n if given,
// against a root layout made from the line's number: without and with the
// per-lane form, and for the program without its early-outs. The dumps are
// printed as hashes unless `full` is given.
static int resource_run(const char* path, u64 limit, bool full) {
  namespace ir = larp::shader::ir;
  namespace st = larp::shader::structure;
  namespace rs = larp::shader::resource;
  using namespace resource_cases;
  std::ifstream in(path);
  if (!in) return 2;
  std::string line;
  for (u64 c = 0; c < limit && std::getline(in, line); ++c) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    std::vector<std::string_view> parts;
    for (usize at = 0; at <= line.size();) {
      usize end = line.find(' ', at);
      if (end == std::string::npos) end = line.size();
      parts.push_back(std::string_view(line).substr(at, end - at));
      at = end + 1;
    }
    if (parts.size() < 2) return 2;
    const bool wave64 = parts[0] == "1";
    const u16 vgprs = static_cast<u16>(std::strtoul(std::string(parts[1]).c_str(), nullptr, 10));
    std::vector<u8> code;
    for (usize i = 2; i < parts.size(); ++i) {
      const u32 w = static_cast<u32>(std::strtoul(std::string(parts[i]).c_str(), nullptr, 16));
      for (u32 k = 0; k < 4; ++k) code.push_back(static_cast<u8>(w >> (8 * k)));
    }
    (void)ir::detail::rename_failed();
    const auto built = ir::build(code, wave64, vgprs);
    if (!built) {
      std::printf("%llu -\n", static_cast<unsigned long long>(c));
      continue;
    }
    const ir::Program& p = *built;
    const auto [stage, params] = layout(c);
    std::string out = std::format("{} n {}", c, shape(rs::track(p, params, stage, nullptr), full));
    out += " | l ";
    if (const auto s = st::structure(p)) out += shape(rs::track(p, params, stage, &*s), full);
    else out += "-";
    // The program without its early-outs, as it is lowered.
    (void)ir::detail::rename_failed();
    const std::optional<ir::Program> q = ir::with_gone(true, [&] { return ir::without_early_outs(p); });
    out += " | eog ";
    if (ir::detail::rename_failed()) {
      out += "panic";
    } else if (!q) {
      out += "-";
    } else if (const auto s = st::structure(*q)) {
      out += shape(rs::track(*q, params, stage, &*s), full);
    } else {
      out += "x";
    }
    std::printf("%s\n", out.c_str());
  }
  return 0;
}

// tools/refdiff_emit.cpp: `refdiff emit bitcode|container|sampler <n>`, `refdiff emit validator`.
int emit_run(int argc, char** argv);
// tools/refdiff_gpu.cpp: `refdiff gpu-leaves <n>` and the later larp-gpu modes; -1 where the mode is not one of its.
int gpu_run(int argc, char** argv);
// tools/refdiff_gpu_present.cpp: the modes of larp-gpu's frame-presentation modules; -1 where the mode is not one of its.
int gpu_present_run(int argc, char** argv);


// tools/refdiff_lower.cpp: `refdiff translate`, `emit lower|io|analyses`, `translate-cache`; -1 where the mode is not one of its.
int lower_run(int argc, char** argv);
// tools/refdiff_golden.cpp: `refdiff golden-match <out> <golden>`, cmake/RefdiffGolden.cmake's second look.
int golden_match_run(int argc, char** argv);

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "golden-match") == 0) return golden_match_run(argc, argv);
  if (const int lower = lower_run(argc, argv); lower >= 0) return lower;
  if (argc >= 3 && std::strcmp(argv[1], "emit") == 0) return emit_run(argc, argv);
  if (argc >= 3 && std::strcmp(argv[1], "resource") == 0)
    return resource_run(argv[2], argc > 3 ? std::strtoull(argv[3], nullptr, 10) : ~0ull, argc > 4);
  if (argc >= 3 && std::strcmp(argv[1], "structure") == 0)
    return structure_run(argv[2], argc > 3 ? std::strtoull(argv[3], nullptr, 10) : ~0ull, argc > 4);
  if (argc >= 3 && std::strcmp(argv[1], "texture") == 0) return texture_run(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "ir") == 0)
    return ir_run(argv[2], argc > 3 ? std::strtoull(argv[3], nullptr, 10) : ~0ull);
  if (argc >= 3 && std::strcmp(argv[1], "spill") == 0)
    return spill_run(argv[2], argc > 3 ? std::strtoull(argv[3], nullptr, 10) : ~0ull);
  if (argc >= 3 && std::strcmp(argv[1], "native") == 0) return native_run(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "dxbc") == 0) return dxbc_run(std::strtoull(argv[2], nullptr, 10));
  if (const int present = gpu_present_run(argc, argv); present >= 0) return present;
  if (const int gpu = gpu_run(argc, argv); gpu >= 0) return gpu;
  if (argc >= 3 && std::strcmp(argv[1], "gfx10-text") == 0) return gfx10_text_run(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gfx10-fields") == 0) return gfx10_fields_run(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gfx10") == 0) return gfx10_cases_run(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-records") == 0) return gpu_records_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-formats") == 0) return gpu_formats_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "gpu-leaf") == 0) return gpu_leaf_cases(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "zlib") == 0) return zlib_cases(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "settings-file") == 0) return settings_file_cases(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "crash-pure") == 0) return crash_pure(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "reloc") == 0) return reloc_cases(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "insn") == 0) return insn_cases(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "insn-math") == 0) return insn_math(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 3 && std::strcmp(argv[1], "decode-fuzz") == 0) return decode_fuzz(std::strtoull(argv[2], nullptr, 10));
  if (argc >= 2 && std::strcmp(argv[1], "decode") == 0) return decode_cases(argc, argv);
  if (argc >= 2 && std::strcmp(argv[1], "game-dump") == 0) {
    larp::game::dump(stdout);
    return 0;
  }
  if (argc >= 4 && std::strcmp(argv[1], "sgd5") == 0)
    return sgd5_cases(argv[2], std::strtoull(argv[3], nullptr, 10));
  if (argc >= 2 && std::strcmp(argv[1], "prepare") == 0) return prepare_cases(argc, argv);
  if (argc >= 2 && std::strcmp(argv[1], "xma-stream") == 0)
    return xma_stream_cases(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 2000);
  if (argc >= 2 && std::strcmp(argv[1], "xma") == 0)
    return xma_cases(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 2000);
  if (argc < 2 || std::strcmp(argv[1], "bcpack") != 0) {
    std::fprintf(stderr, "usage: refdiff bcpack|xma [cases]\n");
    return 2;
  }
  const u64 cases = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 2000;
  auto t = bcpack::builtin();
  if (!t) {
    std::fprintf(stderr, "tables failed\n");
    return 1;
  }
  const u8 formats[] = {1, 3, 4, 5, 6, 7};
  Rng rng{0x1181};
  for (u64 i = 0; i < cases; ++i) {
    const u8 bc = formats[rng.next() % 6];
    const usize block = (bc == 1 || bc == 4) ? 8 : 16;
    const usize blocks = 1 + static_cast<usize>(rng.next() % 96);
    const usize len = static_cast<usize>(rng.next() % 6000);
    const bool small = rng.next() % 4 == 0;
    std::vector<u8> src(len);
    for (auto& b : src) {
      const u8 v = static_cast<u8>(rng.next());
      b = small ? static_cast<u8>(v & 0x0F) : v;
    }
    std::vector<u8> dst(blocks * block, 0);
    auto r = bcpack::decode(bc, src, dst, **t);
    if (r) {
      const auto h = to_hex(blake3_128(dst));
      std::printf("%llu bc%u %zu %zu ok %.32s\n", static_cast<unsigned long long>(i), bc, len, dst.size(), h.data());
    } else {
      std::printf("%llu bc%u %zu %zu err\n", static_cast<unsigned long long>(i), bc, len, dst.size());
    }
  }
  return 0;
}

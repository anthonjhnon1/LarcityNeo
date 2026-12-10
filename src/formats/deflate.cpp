#include "larp/formats/deflate.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "larp/core/cpu.h"

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define LARP_ADLER_SSSE3 1
#if defined(_MSC_VER)
#define LARP_SSSE3_TARGET
#else
#define LARP_SSSE3_TARGET __attribute__((target("ssse3")))
#endif
#endif

namespace larp::deflate {
namespace {

constexpr int kMaxBits = 15;
constexpr int kFastBits = 10;

// LSB-first bit reader over the packed bytes. Bits of `buf` above `cnt` are not counted; where they are
// set (codes()' loads of eight bytes) they are the next bytes' own bits, which a later refill puts there again.
struct Bits {
  std::span<const u8> in;
  usize pos = 0;
  u64 buf = 0;
  int cnt = 0;

  void refill() noexcept {
    while (cnt <= 56 && pos < in.size()) {
      buf |= static_cast<u64>(in[pos++]) << cnt;
      cnt += 8;
    }
  }
  [[nodiscard]] std::optional<u32> get(int n) noexcept {
    if (n == 0) return 0u;
    if (cnt < n) refill();
    if (cnt < n) return std::nullopt;
    const u32 v = static_cast<u32>(buf & ((u64{1} << n) - 1));
    buf >>= n;
    cnt -= n;
    return v;
  }
  void align() noexcept {
    const int drop = cnt % 8;
    buf >>= drop;
    cnt -= drop;
  }
};

constexpr std::array<u16, 29> kLenBase{3,  4,  5,  6,  7,  8,  9,  10, 11,  13,
                                       15, 17, 19, 23, 27, 31, 35, 43, 51,  59,
                                       67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<u8, 29> kLenExtra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<u16, 30> kDistBase{1,    2,    3,    4,    5,    7,     9,     13,
                                        17,   25,   33,   49,   65,   97,    129,   193,
                                        257,  385,  513,  769,  1025, 1537,  2049,  3073,
                                        4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<u8, 30> kDistExtra{0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr std::array<u8, 19> kClOrder{16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
                                      11, 4,  12, 3, 13, 2, 14, 1, 15};

enum class Kind { Codes, Lens, Dists };

// What a symbol means, worked out once per code instead of once per symbol read: a literal's byte, or a
// length's or distance's base and how many extra bits follow it.
constexpr u8 kLit = 0x80, kEnd = 0x40, kBad = 0x20, kExtraMask = 0x0f;

struct FastEntry {
  u16 sym;
  u16 base;
  u8 len;  // 0: not in the fast table (longer code, or unused bits)
  u8 op;   // kLit, kEnd, kBad (no such length or distance), or the count of extra bits
};

[[nodiscard]] constexpr FastEntry entry_of(Kind kind, u32 sym, u8 len) noexcept {
  const u16 s = static_cast<u16>(sym);
  if (kind == Kind::Lens) {
    if (sym < 256) return {s, s, len, kLit};
    if (sym == 256) return {s, 0, len, kEnd};
    if (sym - 257 >= 29) return {s, 0, len, kBad};
    return {s, kLenBase[sym - 257], len, kLenExtra[sym - 257]};
  }
  if (kind == Kind::Dists) {
    if (sym >= 30) return {s, 0, len, kBad};
    return {s, kDistBase[sym], len, kDistExtra[sym]};
  }
  return {s, s, len, 0};
}

struct Huff {
  std::array<u16, kMaxBits + 1> count{};
  std::array<u16, 288> sym{};
  std::array<FastEntry, 1u << kFastBits> fast{};
};

[[nodiscard]] u32 reverse(u32 code, int len) noexcept {
  u32 r = 0;
  for (int i = 0; i < len; ++i) {
    r = (r << 1) | (code & 1);
    code >>= 1;
  }
  return r;
}

// Builds the canonical code; false where zlib's inflate_table fails.
[[nodiscard]] bool build(Huff& h, const u8* lens, usize n, Kind kind) noexcept {
  h.count.fill(0);
  h.fast.fill(FastEntry{0, 0, 0, 0});
  for (usize i = 0; i < n; ++i) ++h.count[lens[i]];
  int max = kMaxBits;
  while (max > 0 && h.count[static_cast<usize>(max)] == 0) --max;
  if (max == 0) return true;  // no symbols: accepted, any decode fails
  int left = 1;
  for (int len = 1; len <= kMaxBits; ++len) {
    left <<= 1;
    left -= h.count[static_cast<usize>(len)];
    if (left < 0) return false;  // over-subscribed
  }
  if (left > 0 && (kind == Kind::Codes || max != 1)) return false;  // incomplete
  std::array<u16, kMaxBits + 2> offs{};
  for (int len = 1; len <= kMaxBits; ++len)
    offs[static_cast<usize>(len) + 1] =
        static_cast<u16>(offs[static_cast<usize>(len)] + h.count[static_cast<usize>(len)]);
  std::array<u32, kMaxBits + 2> next{};
  // Canonical first codes (RFC 1951 3.2.2), with count[0] treated as 0.
  u32 code = 0;
  for (int len = 1; len <= kMaxBits; ++len) {
    code = (code + (len > 1 ? h.count[static_cast<usize>(len) - 1] : 0u)) << 1;
    next[static_cast<usize>(len)] = code;
  }
  for (usize s = 0; s < n; ++s) {
    const u8 l = lens[s];
    if (l == 0) continue;
    h.sym[offs[l]++] = static_cast<u16>(s);
    const u32 c = next[l]++;
    if (l <= kFastBits) {
      const FastEntry e = entry_of(kind, static_cast<u32>(s), l);
      for (u32 k = reverse(c, l); k < (1u << kFastBits); k += 1u << l) h.fast[k] = e;
    }
  }
  return true;
}

[[nodiscard]] std::optional<u32> decode(Bits& b, const Huff& h) noexcept {
  if (b.cnt < kMaxBits) b.refill();
  const FastEntry e = h.fast[b.buf & ((1u << kFastBits) - 1)];
  if (e.len != 0 && e.len <= b.cnt) {
    b.buf >>= e.len;
    b.cnt -= e.len;
    return e.sym;
  }
  // Canonical walk, one bit at a time (puff.c).
  int code = 0, first = 0, index = 0;
  for (int len = 1; len <= kMaxBits; ++len) {
    if (len > b.cnt) return std::nullopt;
    code |= static_cast<int>((b.buf >> (len - 1)) & 1);
    const int count = h.count[static_cast<usize>(len)];
    if (code - count < first) {
      b.buf >>= len;
      b.cnt -= len;
      return h.sym[static_cast<usize>(index + (code - first))];
    }
    index += count;
    first += count;
    first <<= 1;
    code <<= 1;
  }
  return std::nullopt;
}

// Where the decoded bytes go: `cap` of them at most.
struct Out {
  u8* data;
  usize cap;
  usize size = 0;
};

// Copies a match of `len` bytes from `distance` back (both checked by the caller). Nothing past the match
// is written. From sixteen bytes back on, it goes in fixed-size pieces with no call: the last piece ends
// where the match ends, over bytes already copied, so no length needs a byte loop.
inline void copy_match(Out& out, usize distance, usize len) noexcept {
  u8* const to = out.data + out.size;
  const u8* const from = to - distance;
  out.size += len;
  const auto piece = [to, from](usize at, usize n) noexcept {
    u8 bytes[16];
    std::memcpy(bytes, from + at, n);
    std::memcpy(to + at, bytes, n);
  };
  if (distance >= 16) {
    if (len >= 16) {
      for (usize k = 0; k + 16 <= len; k += 16) piece(k, 16);
      piece(len - 16, 16);
    } else if (len >= 8) {
      piece(0, 8);
      piece(len - 8, 8);
    } else if (len >= 4) {
      piece(0, 4);
      piece(len - 4, 4);
    } else if (len >= 2) {
      piece(0, 2);
      piece(len - 2, 2);
    } else if (len == 1) {
      to[0] = from[0];
    }
  } else if (distance == 1) {
    std::memset(to, *from, len);
  } else {
    // Overlapping: eight bytes at a time where the source is that far back, each from bytes already written.
    usize k = 0;
    if (distance >= 8)
      for (; k + 8 <= len; k += 8) piece(k, 8);
    for (; k < len; ++k) to[k] = from[k];
  }
}

[[nodiscard]] bool codes(Bits& b, const Huff& lit, const Huff& dist, Out& out) {
  // The fast loop, while sixteen packed bytes are left: a load of eight gives 56 bits, which is more than a
  // length and its distance can take (15 + 5 + 15 + 13), so nothing in it can run out of bits. The reader
  // and the output position are kept in locals (the bytes written could alias the structs otherwise). The
  // loop below it takes the stream's last bytes.
  constexpr u64 kFastMask = (u64{1} << kFastBits) - 1;
  const u8* const in = b.in.data();
  const usize in_len = b.in.size();
  usize pos = b.pos;
  u64 buf = b.buf;
  int cnt = b.cnt;
  u8* o = out.data + out.size;
  u8* const o_end = out.data + out.cap;
  const auto fill = [&]() noexcept {
    u64 next;
    std::memcpy(&next, in + pos, 8);
    buf |= next << cnt;
    pos += static_cast<usize>(63 - cnt) >> 3;
    cnt |= 56;
  };
  const auto sync = [&]() noexcept {
    b.pos = pos;
    b.buf = buf;
    b.cnt = cnt;
    out.size = static_cast<usize>(o - out.data);
  };
  // A code longer than the fast table's bits (or one that is not there): the bit-by-bit walk.
  const auto slow = [&](const Huff& h, Kind kind, FastEntry& e) noexcept {
    sync();
    const auto sym = decode(b, h);
    pos = b.pos, buf = b.buf, cnt = b.cnt;
    if (!sym) return false;
    e = entry_of(kind, *sym, 0);
    return true;
  };
  while (in_len - pos >= 16) {
    fill();
    FastEntry e = lit.fast[buf & kFastMask];
    if ((e.op & kLit) != 0 && e.len != 0) {
      // Up to three literals from one load (ten bits each at most here), then a full load again.
      for (int k = 0; k < 3 && (e.op & kLit) != 0 && e.len != 0; ++k) {
        if (o == o_end) return sync(), false;
        buf >>= e.len;
        cnt -= e.len;
        *o++ = static_cast<u8>(e.base);
        e = lit.fast[buf & kFastMask];
      }
      if ((e.op & kLit) != 0 && e.len != 0) continue;
      fill();
    }
    if (e.len == 0) {
      if (!slow(lit, Kind::Lens, e)) return sync(), false;
      if ((e.op & kLit) != 0) {
        if (o == o_end) return sync(), false;
        *o++ = static_cast<u8>(e.base);
        continue;
      }
    } else {
      buf >>= e.len;
      cnt -= e.len;
    }
    if ((e.op & (kEnd | kBad)) != 0) return sync(), (e.op & kEnd) != 0;
    const u32 le_bits = e.op & kExtraMask;
    const usize len = e.base + static_cast<u32>(buf & ((u64{1} << le_bits) - 1));
    buf >>= le_bits;
    cnt -= static_cast<int>(le_bits);
    FastEntry d = dist.fast[buf & kFastMask];
    if (d.len == 0) {
      if (!slow(dist, Kind::Dists, d)) return sync(), false;
    } else {
      buf >>= d.len;
      cnt -= d.len;
    }
    if ((d.op & kBad) != 0) return sync(), false;
    const u32 de_bits = d.op & kExtraMask;
    const usize distance = d.base + static_cast<u32>(buf & ((u64{1} << de_bits) - 1));
    buf >>= de_bits;
    cnt -= static_cast<int>(de_bits);
    if (distance > static_cast<usize>(o - out.data) || static_cast<usize>(o_end - o) < len) return sync(), false;
    out.size = static_cast<usize>(o - out.data);
    copy_match(out, distance, len);
    o += len;
  }
  sync();
  for (;;) {
    const auto s = decode(b, lit);
    if (!s) return false;
    if (*s < 256) {
      if (out.size >= out.cap) return false;
      out.data[out.size++] = static_cast<u8>(*s);
      continue;
    }
    if (*s == 256) return true;
    const u32 li = *s - 257;
    if (li >= 29) return false;
    const auto le = b.get(kLenExtra[li]);
    if (!le) return false;
    const usize len = kLenBase[li] + *le;
    const auto d = decode(b, dist);
    if (!d || *d >= 30) return false;
    const auto de = b.get(kDistExtra[*d]);
    if (!de) return false;
    const usize distance = kDistBase[*d] + *de;
    if (distance > out.size) return false;
    if (out.cap - out.size < len) return false;
    copy_match(out, distance, len);
  }
}

}  // namespace

namespace {

// MSVC 19.52 (Visual Studio 18, toolset 14.52) at /O2 builds a raw() that
// cannot decode fixed-Huffman blocks (issue #28: the empty fixed block and a
// fixed "aaaaa" are refused; clang with the sanitizers finds nothing wrong).
// Optimisation off for raw() alone fixes it, and costs little: it sets up the
// blocks, and the decoding loop is codes()', which stays optimised. On from
// 19.50, the first of that line (19.44 is fine); LARP_DEFLATE_RAW_UNOPTIMIZED
// set to 0 or 1 overrides that.
#if !defined(LARP_DEFLATE_RAW_UNOPTIMIZED)
#if defined(_MSC_VER) && !defined(__clang__) && _MSC_VER >= 1950
#define LARP_DEFLATE_RAW_UNOPTIMIZED 1
#else
#define LARP_DEFLATE_RAW_UNOPTIMIZED 0
#endif
#endif
#if LARP_DEFLATE_RAW_UNOPTIMIZED && defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", off)
#endif

// Decodes a raw DEFLATE stream into `out`, never past its `cap` bytes (more
// is an error); the packed bytes used, up to the end of the final block's
// last byte, once it ends.
std::optional<usize> raw(std::span<const u8> packed, Out& out) {
  Bits b{packed};
  Huff lit, dist;
  std::array<u8, 320> lens{};
  for (;;) {
    const auto hdr = b.get(3);
    if (!hdr) return std::nullopt;
    const bool last = (*hdr & 1) != 0;
    const u32 type = *hdr >> 1;
    if (type == 0) {
      b.align();
      const auto len = b.get(16);
      const auto nlen = b.get(16);
      if (!len || !nlen || *len != (~*nlen & 0xffffu)) return std::nullopt;
      if (out.cap - out.size < *len) return std::nullopt;
      // The whole bytes still in the bit buffer first, then the rest straight from the stream.
      u32 left = *len;
      for (; left > 0 && b.cnt > 0; --left) {
        const auto byte = b.get(8);
        if (!byte) return std::nullopt;
        out.data[out.size++] = static_cast<u8>(*byte);
      }
      if (left > 0) {
        b.buf = 0;
        if (packed.size() - b.pos < left) return std::nullopt;
        std::memcpy(out.data + out.size, packed.data() + b.pos, left);
        out.size += left;
        b.pos += left;
      }
    } else if (type == 1) {
      std::fill_n(lens.begin(), 144, u8{8});
      std::fill_n(lens.begin() + 144, 112, u8{9});
      std::fill_n(lens.begin() + 256, 24, u8{7});
      std::fill_n(lens.begin() + 280, 8, u8{8});
      if (!build(lit, lens.data(), 288, Kind::Lens)) return std::nullopt;
      std::fill_n(lens.begin(), 32, u8{5});
      if (!build(dist, lens.data(), 32, Kind::Dists)) return std::nullopt;
      if (!codes(b, lit, dist, out)) return std::nullopt;
    } else if (type == 2) {
      const auto hl = b.get(5), hd = b.get(5), hc = b.get(4);
      if (!hl || !hd || !hc) return std::nullopt;
      const usize nlen = *hl + 257, ndist = *hd + 1, ncode = *hc + 4;
      if (nlen > 286 || ndist > 30) return std::nullopt;
      std::array<u8, 19> cl{};
      for (usize k = 0; k < ncode; ++k) {
        const auto v = b.get(3);
        if (!v) return std::nullopt;
        cl[kClOrder[k]] = static_cast<u8>(*v);
      }
      Huff clh;
      if (!build(clh, cl.data(), 19, Kind::Codes)) return std::nullopt;
      usize have = 0;
      while (have < nlen + ndist) {
        const auto s = decode(b, clh);
        if (!s) return std::nullopt;
        if (*s < 16) {
          lens[have++] = static_cast<u8>(*s);
          continue;
        }
        u8 val = 0;
        u32 rep = 0;
        if (*s == 16) {
          if (have == 0) return std::nullopt;
          val = lens[have - 1];
          const auto e = b.get(2);
          if (!e) return std::nullopt;
          rep = 3 + *e;
        } else if (*s == 17) {
          const auto e = b.get(3);
          if (!e) return std::nullopt;
          rep = 3 + *e;
        } else {
          const auto e = b.get(7);
          if (!e) return std::nullopt;
          rep = 11 + *e;
        }
        if (have + rep > nlen + ndist) return std::nullopt;
        for (u32 k = 0; k < rep; ++k) lens[have++] = val;
      }
      if (lens[256] == 0) return std::nullopt;  // missing end-of-block
      if (!build(lit, lens.data(), nlen, Kind::Lens)) return std::nullopt;
      if (!build(dist, lens.data() + nlen, ndist, Kind::Dists)) return std::nullopt;
      if (!codes(b, lit, dist, out)) return std::nullopt;
    } else {
      return std::nullopt;
    }
    if (last) return b.pos - static_cast<usize>(b.cnt / 8);
  }
}
#if LARP_DEFLATE_RAW_UNOPTIMIZED && defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", on)
#endif

constexpr u32 kAdlerBase = 65521;
constexpr usize kAdlerMax = 5552;  // zlib's NMAX: the bytes two 32-bit sums take before a reduction

// The two sums `a` and `s` over `bytes`, a byte at a time.
void adler_bytes(u32& a, u32& s, std::span<const u8> bytes) noexcept {
  usize i = 0;
  while (i < bytes.size()) {
    const usize n = std::min<usize>(bytes.size() - i, kAdlerMax);
    for (usize k = 0; k < n; ++k) {
      a += bytes[i + k];
      s += a;
    }
    a %= kAdlerBase;
    s %= kAdlerBase;
    i += n;
  }
}

#if defined(LARP_ADLER_SSSE3)
// The same sums 32 bytes at a time (whole blocks of 32 only): the byte sum by SAD, the weighted sum by
// multiplying the block's bytes by 32 down to 1 (the layout of Chromium's zlib adler32_simd.c).
LARP_SSSE3_TARGET void adler_blocks(u32& a, u32& s, const u8* p, usize blocks) noexcept {
  const __m128i tap1 = _mm_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17);
  const __m128i tap2 = _mm_setr_epi8(16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
  const __m128i zero = _mm_setzero_si128();
  const __m128i ones = _mm_set1_epi16(1);
  const auto sum = [](__m128i v) {
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
    return static_cast<u32>(_mm_cvtsi128_si32(v));
  };
  while (blocks > 0) {
    usize n = std::min<usize>(blocks, kAdlerMax / 32);
    blocks -= n;
    __m128i before = _mm_set_epi32(0, 0, 0, static_cast<int>(a * static_cast<u32>(n)));
    __m128i v_s = _mm_set_epi32(0, 0, 0, static_cast<int>(s));
    __m128i v_a = zero;
    for (; n > 0; --n, p += 32) {
      const __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
      const __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
      before = _mm_add_epi32(before, v_a);
      v_a = _mm_add_epi32(v_a, _mm_sad_epu8(lo, zero));
      v_s = _mm_add_epi32(v_s, _mm_madd_epi16(_mm_maddubs_epi16(lo, tap1), ones));
      v_a = _mm_add_epi32(v_a, _mm_sad_epu8(hi, zero));
      v_s = _mm_add_epi32(v_s, _mm_madd_epi16(_mm_maddubs_epi16(hi, tap2), ones));
    }
    v_s = _mm_add_epi32(v_s, _mm_slli_epi32(before, 5));
    a = (a + sum(v_a)) % kAdlerBase;
    s = sum(v_s) % kAdlerBase;
  }
}
#endif

u32 adler32(std::span<const u8> bytes) noexcept {
  u32 a = 1, s = 0;
#if defined(LARP_ADLER_SSSE3)
  static const bool ssse3 = cpu::features().ssse3;
  if (ssse3 && bytes.size() >= 64) {
    const usize blocks = bytes.size() / 32;
    adler_blocks(a, s, bytes.data(), blocks);
    bytes = bytes.subspan(blocks * 32);
  }
#endif
  adler_bytes(a, s, bytes);
  return (s << 16) | a;
}

}  // namespace

std::optional<std::vector<u8>> inflate_exact(std::span<const u8> packed, usize expected) {
  // A stream makes at most 1032 bytes of each of its own (258 from two bits), so one that cannot reach
  // `expected` fails before any memory is asked for.
  if (expected / 1032 > packed.size()) return std::nullopt;
  std::vector<u8> bytes(expected);
  Out out{bytes.data(), expected};
  if (!raw(packed, out) || out.size != expected) return std::nullopt;
  return bytes;
}

std::optional<usize> zlib_inflate(std::span<const u8> stream, std::span<u8> out) {
  // The header (RFC 1950) as zlib checks it with a 15-bit window: a
  // multiple of 31, method 8, a window of at most 32 KiB, no preset
  // dictionary (zlib asks for one; nothing gives it).
  if (stream.size() < 2) return std::nullopt;
  const u32 cmf = stream[0], flg = stream[1];
  if ((cmf * 256 + flg) % 31 != 0 || (cmf & 15) != 8 || (cmf >> 4) > 7 || (flg & 0x20) != 0) return std::nullopt;
  // Straight into `out` (as zlib does: a stream that fails has written what it had decoded).
  Out bytes{out.data(), out.size()};
  const auto used = raw(stream.subspan(2), bytes);
  if (!used) return std::nullopt;
  const usize at = 2 + *used;
  if (stream.size() - at < 4) return std::nullopt;
  const u32 want = u32{stream[at]} << 24 | u32{stream[at + 1]} << 16 | u32{stream[at + 2]} << 8 | stream[at + 3];
  if (adler32(out.first(bytes.size)) != want) return std::nullopt;
  return bytes.size;
}

}  // namespace larp::deflate

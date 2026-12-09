#include "larp/gpu/bvh.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "larp/core/log.h"

namespace larp::gpu::bvh {

namespace {

// Set once the four are in place.
std::atomic<bool> g_hooked{false};
// The DLL's prebuild, as the title's import was bound.
std::atomic<uptr> g_console_prebuild{0};
// The title's arena global and its failure counts (0: not known).
std::atomic<uptr> g_arena{0}, g_failures{0};

std::mutex g_hooks_mu;
BvhHooks g_hooks;

BvhHooks hooks() {
  const std::lock_guard lock(g_hooks_mu);
  return g_hooks;
}

bool read_into(u64 at, std::span<u8> into) {
  const auto f = hooks().host_read_into;
  return f != nullptr && f(at, into);
}

// A T of title memory at `at`; none if it is not readable.
template <class T>
std::optional<T> read(u64 at) {
  if (at == 0) return std::nullopt;
  T v{};
  if (!read_into(at, std::span<u8>(reinterpret_cast<u8*>(&v), sizeof v))) return std::nullopt;
  return v;
}

u32 le32(const u8* p) noexcept {
  return u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24;
}

// The title's arena object and its vtable entry at `slot`.
std::optional<std::array<u64, 2>> arena_entry(u64 slot) {
  const u64 global = g_arena.load(std::memory_order_acquire);
  const auto arena = read<u64>(global);
  if (!arena || *arena == 0) return std::nullopt;
  const auto vtable = read<u64>(*arena);
  if (!vtable) return std::nullopt;
  const auto entry = read<u64>(*vtable + slot);
  if (!entry || *entry == 0) return std::nullopt;
  return std::array<u64, 2>{*arena, *entry};
}

}  // namespace

bool hooked() noexcept { return g_hooked.load(std::memory_order_relaxed); }

u64 packed_indices(u64 ib) {
  // A piece's address is not memory: its system copy is read.
  if (const auto f = hooks().pieces_readable) ib = f(ib, 12);
  const auto d0 = read<u32>(ib), d1 = read<u32>(ib + 4);
  if (!d0 || !d1) return 0;
  const u64 blocks = *d0 & 0x1FFFF;
  std::vector<u8> records(static_cast<usize>(blocks * 16));
  if (records.empty() || read_into(ib + 12, records)) return detail::packed_indices_len(*d0, *d1, records);
  // The records could not be read: the furthest placement falls back to the
  // format's maximum.
  return detail::packed_indices_len(*d0, *d1, {});
}

std::optional<u64> structure_view(const descriptor::View& view) noexcept {
  if (!hooked()) return std::nullopt;
  const auto* s = std::get_if<descriptor::Shader>(&view);
  if (s == nullptr || !s->desc) return std::nullopt;
  const auto& d = *s->desc;
  if (d[1] != 11) return std::nullopt;
  const u64 at = u64{d[4]} | u64{d[5]} << 32;
  if (at == 0) return std::nullopt;
  return at;
}

void prebuild(usize self, const u8* inputs, const u8* stream, u8* info) {
  const auto f = hooks().rt_prebuild;
  const auto sizes = f != nullptr ? f(reinterpret_cast<u64>(inputs), reinterpret_cast<u64>(stream)) : std::nullopt;
  if (sizes) {
    // The title's out-parameter, 24 bytes it gave for the answer.
    if (info != nullptr) std::memcpy(info, sizes->data(), 24);
    return;
  }
  // The DLL's function as the title's import was bound, called as the title
  // calls it.
  using Console = void (*)(usize, const u8*, const u8*, u8*);
  if (const uptr console = g_console_prebuild.load(std::memory_order_acquire); console != 0) {
    reinterpret_cast<Console>(console)(self, inputs, stream, info);
  }
}

void build(usize self, usize list, u32 count, const u8* descs) {
  (void)self;
  if (const auto f = hooks().rt_built) f(list, count, descs);
}

i32 rehydrate(usize self, usize list, u32 count, const u8* descs, const u64* cpu) {
  (void)self;
  if (const auto f = hooks().rt_rehydrated) f(list, count, descs, cpu);
  return 0;
}

void copy(usize self, usize list, u64 dest, u64 source, u32 mode) {
  (void)self;
  if (const auto f = hooks().rt_copied) f(list, dest, source, mode);
}

u64 structure_block(u64 size, u64 (*title)(u64)) {
  if (const auto f = hooks().rt_block) return f(size, title);
  return title(size);
}

bool structure_freed(u64 at) {
  const auto f = hooks().rt_freed;
  return f == nullptr || f(at);
}

void now_hooked(uptr console_prebuild) {
  g_console_prebuild.store(console_prebuild, std::memory_order_release);
  g_hooked.store(true, std::memory_order_release);
  LARP_LOG(Info, "gpu",
           "ray-tracing structure builder: the title's calls into it are hooked (prebuild, build, rehydrate, copy), "
           "and its structure memory's two functions (a block, a free); the host answers them while it has ray "
           "tracing");
}

void arena_at(uptr global, std::optional<uptr> failures) noexcept {
  g_arena.store(global, std::memory_order_release);
  g_failures.store(failures.value_or(0), std::memory_order_release);
}

u64 handed_out(u64 at) {
  const auto e = arena_entry(0x48);
  if (!e) return 0;
  // The title's allocator's size entry, called as the title calls it.
  using Size = u64 (*)(u64, u64);
  return reinterpret_cast<Size>(static_cast<uptr>((*e)[1]))((*e)[0], at);
}

bool in_arena(u64 at) {
  const auto e = arena_entry(0xC0);
  if (!e) return false;
  // The title's allocator's owns entry, called as xmem_free_bvh calls it.
  using Owns = u8 (*)(u64, u64);
  return reinterpret_cast<Owns>(static_cast<uptr>((*e)[1]))((*e)[0], at) != 0;
}

void set_bvh_hooks(const BvhHooks& h) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = h;
}

namespace detail {

u64 packed_indices_len(u32 d0, u32 d1, std::span<const u8> records) noexcept {
  const u64 blocks = d0 & 0x1FFFF;
  const u64 triangles = 12 + 16 * blocks;
  const u64 indices = triangles + 4 * u64{d1};
  u64 furthest = 0;
  for (usize i = 0; i + 16 <= records.size(); i += 16) {
    const u32 x = le32(&records[i]), y = le32(&records[i + 4]);
    furthest = std::max<u64>(furthest, ((x << 2) & 0x1'0000) | (y & 0xFFFF));
  }
  if (records.empty()) furthest = 0x1FFFF;
  return indices + 2 * furthest + 256 + 4;
}

void reset() noexcept {
  g_hooked.store(false, std::memory_order_relaxed);
  g_console_prebuild.store(0, std::memory_order_relaxed);
  g_arena.store(0, std::memory_order_relaxed);
  g_failures.store(0, std::memory_order_relaxed);
}

}  // namespace detail

}  // namespace larp::gpu::bvh

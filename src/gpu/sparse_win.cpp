#include "larp/gpu/sparse.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/gpu/hostmem.h"

namespace larp::gpu::sparse {

namespace {

// A chunk with memory: its users, its piece, whether its mapping was sent,
// and since when it has had no user (host_now_us's microseconds).
struct Chunk {
  u32 users = 0;
  heaps::Tiles tiles;
  bool mapped = false;
  std::optional<u64> idle_at;
};

// A buffer alive, by its id: its chunks with memory, by index. `dead`: its
// owner and spans are gone; its mapped chunks are mapped to NULL at the next
// send, then it goes.
struct Entry {
  ID3D12Resource* resource = nullptr;  // owned reference
  u64 chunk = 0, width = 0;
  Class cls = Class::Positions;
  std::map<u32, Chunk> chunks;
  bool dead = false;
};

// The buffers alive and the work for the next send: chunks taken (to be
// mapped), chunks whose last user went (by that time, oldest first; one used
// again since is passed over), and buffers ended with chunks mapped.
struct Registry {
  std::map<u64, Entry> buffers;
  u64 next = 0;
  std::set<std::pair<u64, u32>> to_map;
  std::deque<std::tuple<u64, u64, u32>> idle;
  std::vector<u64> dead;
};

std::mutex g_mu;
Registry g_registry;

// Whether send has work: set under the registry's lock, read without it.
std::atomic<bool> g_pending{false};
// The device's tiled resources tier, asked once (-1: not yet).
std::atomic<i32> g_tier{-1};

using Count = std::array<std::atomic<u64>, kClasses>;
Count g_buffers{}, g_reserved{}, g_held{}, g_mapped{}, g_whole{}, g_refused{}, g_maps{}, g_unmaps{};

void add(Count& c, Class cls, u64 n) noexcept { c[static_cast<usize>(cls)].fetch_add(n, std::memory_order_relaxed); }
void sub(Count& c, Class cls, u64 n) noexcept { c[static_cast<usize>(cls)].fetch_sub(n, std::memory_order_relaxed); }

std::mutex g_hooks_mu;
SparseHooks g_hooks;

SparseHooks hooks() {
  const std::lock_guard lock(g_hooks_mu);
  return g_hooks;
}

u64 now_us() {
  if (const auto f = hooks().host_now_us) return f();
  static const auto start = std::chrono::steady_clock::now();
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
}

// The pool of the memory account a class's chunks are counted in.
heaps::Pool pool_of(Class cls) noexcept {
  return static_cast<heaps::Pool>(cls == Class::Geometry ? hostmem::Pool::Geometry : hostmem::Pool::RayTracing);
}

// The least tiled resources tier a buffer of the class is reserved at.
i32 tier_of(Class cls) noexcept {
  return cls == Class::Geometry ? D3D12_TILED_RESOURCES_TIER_2 : D3D12_TILED_RESOURCES_TIER_1;
}

// The device's tiled resources tier (0 where it is not known).
i32 tier(ID3D12Device* device) {
  const i32 known = g_tier.load(std::memory_order_relaxed);
  if (known >= 0) return known;
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  const bool asked = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options));
  i32 t = asked ? static_cast<i32>(options.TiledResourcesTier) : 0;
  // LARP_WINE_NO_SPARSE (on by default under Wine; =0 turns it off): no
  // reserved buffers. A session on an RTX 5070 Ti under Proton + vkd3d ended
  // with the whole PC down in the GPU virtual address space's map/unmap paths
  // that vkd3d's sparse binding drives at every chunk map and unmap.
  const auto wine_value = env::var(L"LARP_WINE_NO_SPARSE");
  const auto on_wine = hooks().host_on_wine;
  const bool no_sparse = wine_value ? *wine_value != "0" : (on_wine != nullptr && on_wine());
  if (t >= D3D12_TILED_RESOURCES_TIER_1 && no_sparse) {
    LARP_LOG(Warn, "gpu",
             "LARP_WINE_NO_SPARSE: no reserved buffers (NVIDIA GPU VA mapping crash under Wine); ray tracing's "
             "structure memory, positions' pool and streamed geometry's buffers are made whole "
             "(LARP_WINE_NO_SPARSE=0 to undo)",
             log_arg("tier", t));
    g_tier.store(0, std::memory_order_relaxed);
    return 0;
  }
  // LARP_RT_WHOLE: the buffers are made whole whatever the device has, for a
  // frame capture: a replay builds the structures again in buffers it maps
  // itself.
  if (t >= D3D12_TILED_RESOURCES_TIER_1 && detail::switch_on("LARP_RT_WHOLE", env::var(L"LARP_RT_WHOLE"))) {
    LARP_LOG(Info, "gpu",
             "LARP_RT_WHOLE: ray tracing's structure memory and positions' pool are made whole although the host "
             "device has tiled resources",
             log_arg("tier", t));
    g_tier.store(0, std::memory_order_relaxed);
    return 0;
  }
  g_tier.store(t, std::memory_order_relaxed);
  if (t < D3D12_TILED_RESOURCES_TIER_1) {
    LARP_LOG(Warn, "gpu",
             "no tiled resources on the host device: ray tracing's structure memory and positions' pool and the "
             "buffers of streamed geometry are made whole",
             log_arg("tier", t));
  } else {
    LARP_LOG(Info, "gpu",
             "tiled resources on the host device: ray tracing's structure memory and positions' pool are reserved "
             "buffers, mapped where they are used; the buffers of streamed geometry too from tier 2",
             log_arg("tier", t));
  }
  return t;
}

// Chunks `first` to `last` of buffer `id` count a user less (under the
// registry's lock). One left with none gives its piece back if it is not
// mapped (nothing on a queue maps it), else stands idle from now.
void release(Registry& r, u64 id, u32 first, u32 last) {
  const auto e = r.buffers.find(id);
  if (e == r.buffers.end()) return;
  Entry& entry = e->second;
  const u64 now = now_us();
  for (u64 c = first; c <= last; ++c) {
    const auto k = entry.chunks.find(static_cast<u32>(c));
    if (k == entry.chunks.end()) continue;
    if (k->second.users > 0) --k->second.users;
    if (k->second.users > 0) continue;
    if (k->second.mapped) {
      k->second.idle_at = now;
      r.idle.emplace_back(now, id, static_cast<u32>(c));
      g_pending.store(true, std::memory_order_release);
    } else {
      entry.chunks.erase(k);
      r.to_map.erase({id, static_cast<u32>(c)});
      sub(g_held, entry.cls, entry.chunk);
    }
  }
}

// A mapping to send: tiles of `resource` from `tile`, `tiles` of them, to a
// heap's tiles from `offset`, or (no heap) to NULL.
struct Op {
  ID3D12Resource* resource;  // owned reference
  u32 tile, tiles;
  ID3D12Heap* heap;  // owned reference, or null
  u32 offset;
};

void release_ops(std::vector<Op>& ops) noexcept {
  for (Op& o : ops) {
    o.resource->Release();
    if (o.heap != nullptr) o.heap->Release();
  }
  ops.clear();
}

// `ops` on `queue`: one UpdateTileMappings a buffer and heap (to NULL: a
// buffer).
void update(ID3D12CommandQueue* queue, std::vector<Op>& ops) {
  const auto key = [](const Op& o) { return std::pair(reinterpret_cast<uptr>(o.resource), reinterpret_cast<uptr>(o.heap)); };
  std::ranges::stable_sort(ops, {}, key);
  for (usize i = 0; i < ops.size();) {
    usize j = i;
    while (j < ops.size() && key(ops[j]) == key(ops[i])) ++j;
    const UINT n = static_cast<UINT>(j - i);
    std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
    std::vector<D3D12_TILE_REGION_SIZE> sizes;
    std::vector<D3D12_TILE_RANGE_FLAGS> flags;
    std::vector<UINT> offsets, counts;
    for (usize k = i; k < j; ++k) {
      const Op& o = ops[k];
      coords.push_back({o.tile, 0, 0, 0});
      sizes.push_back({o.tiles, FALSE, 0, 0, 0});
      flags.push_back(o.heap != nullptr ? D3D12_TILE_RANGE_FLAG_NONE : D3D12_TILE_RANGE_FLAG_NULL);
      offsets.push_back(o.heap != nullptr ? o.offset : 0);
      counts.push_back(o.tiles);
    }
    queue->UpdateTileMappings(ops[i].resource, n, coords.data(), sizes.data(), ops[i].heap, n, flags.data(),
                              offsets.data(), counts.data(), D3D12_TILE_MAPPING_FLAG_NONE);
    i = j;
  }
}

void send_ops(bool unmaps, std::vector<Op>& ops) {
  if (ops.empty()) return;
  if (const auto f = hooks().host_tiles_send) {
    f(unmaps, [](ID3D12CommandQueue* queue, void* context) { update(queue, *static_cast<std::vector<Op>*>(context)); },
      &ops);
  }
  release_ops(ops);
}

}  // namespace

std::shared_ptr<Sparse> Sparse::make(u64 size, u64 chunk, u32 state, Class cls) {
  const auto device_of = hooks().host_device;
  ID3D12Device* const device = device_of != nullptr ? device_of() : nullptr;
  if (device == nullptr) return nullptr;
  if (tier(device) < tier_of(cls) || chunk == 0 || chunk % kTile != 0) return nullptr;
  const auto width = detail::round_up_to_chunk(size, chunk);
  if (!width || *width / chunk > UINT32_MAX) return nullptr;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = *width;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc = {1, 0};
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ID3D12Resource* resource = nullptr;
  const HRESULT hr = device->CreateReservedResource(&desc, static_cast<D3D12_RESOURCE_STATES>(state), nullptr,
                                                    IID_PPV_ARGS(&resource));
  if (FAILED(hr) || resource == nullptr) {
    LARP_LOG_ONCE(Warn, "gpu", "a reserved buffer could not be made: made whole instead (said once)",
                  log_arg("error", static_cast<u32>(hr)), LARP_KV(size));
    return nullptr;
  }
  u64 id = 0;
  {
    const std::lock_guard lock(g_mu);
    id = g_registry.next++;
    resource->AddRef();
    g_registry.buffers.emplace(id, Entry{resource, chunk, *width, cls, {}, false});
  }
  add(g_buffers, cls, 1);
  add(g_reserved, cls, *width);
  return std::shared_ptr<Sparse>(new Sparse(id, resource, *width, chunk, cls));
}

std::optional<Span> Sparse::span(u64 at, u64 len) {
  const auto range = detail::span_chunks(width_, chunk_, at, len);
  if (!range) return std::nullopt;
  const auto [first, last] = *range;
  const auto device_of = hooks().host_device;
  ID3D12Device* const device = device_of != nullptr ? device_of() : nullptr;
  if (device == nullptr) return std::nullopt;
  {
    const std::lock_guard lock(g_mu);
    Registry& r = g_registry;
    const auto e = r.buffers.find(id_);
    if (e == r.buffers.end()) return std::nullopt;
    Entry& entry = e->second;
    for (u64 c = first; c <= last; ++c) {
      const u32 i = static_cast<u32>(c);
      if (const auto k = entry.chunks.find(i); k != entry.chunks.end()) {
        ++k->second.users;
        k->second.idle_at.reset();
        continue;
      }
      if (auto tiles = heaps::tiles(device, heaps::Kind::Card, pool_of(class_), chunk_)) {
        entry.chunks.emplace(i, Chunk{1, std::move(*tiles), false, std::nullopt});
        r.to_map.insert({id_, i});
        add(g_held, class_, chunk_);
        continue;
      }
      if (i > first) release(r, id_, first, i - 1);
      add(g_refused, class_, 1);
      LARP_LOG_ONCE(Warn, "gpu",
                    "no heap memory for a chunk of a reserved buffer: what would use it is refused (said once, "
                    "counted)",
                    log_arg("bytes", chunk_));
      return std::nullopt;
    }
    if (!r.to_map.empty()) g_pending.store(true, std::memory_order_release);
  }
  return Span(shared_from_this(), first, last);
}

Sparse::~Sparse() {
  // Its chunks that are not mapped give their pieces back now; those mapped
  // are mapped to NULL at the next send, and the buffer goes then. (No span
  // of it is left: each holds it.)
  ID3D12Resource* ended = nullptr;
  std::vector<heaps::Tiles> back;
  {
    const std::lock_guard lock(g_mu);
    Registry& r = g_registry;
    if (const auto e = r.buffers.find(id_); e != r.buffers.end()) {
      Entry& entry = e->second;
      u64 freed = 0;
      for (auto k = entry.chunks.begin(); k != entry.chunks.end();) {
        if (k->second.mapped) {
          ++k;
        } else {
          back.push_back(std::move(k->second.tiles));
          k = entry.chunks.erase(k);
          ++freed;
        }
      }
      sub(g_held, class_, freed * chunk_);
      if (entry.chunks.empty()) {
        sub(g_reserved, class_, width_);
        sub(g_buffers, class_, 1);
        ended = entry.resource;
        r.buffers.erase(e);
      } else {
        entry.dead = true;
        r.dead.push_back(id_);
        g_pending.store(true, std::memory_order_release);
      }
    }
  }
  // The pieces of chunks never mapped go back at once, outside the lock: no
  // queue maps them.
  back.clear();
  // (a submission running now may have used it)
  if (ended != nullptr) {
    if (const auto f = hooks().host_retire) {
      f({ended}, {});
    } else {
      ended->Release();
    }
  }
  resource_->Release();
}

Span::Span(Span&& other) noexcept
    : sparse_(std::move(other.sparse_)), first_(other.first_), last_(other.last_) {}

Span& Span::operator=(Span&& other) noexcept {
  if (this != &other) {
    release();
    sparse_ = std::move(other.sparse_);
    first_ = other.first_;
    last_ = other.last_;
  }
  return *this;
}

Span::~Span() { release(); }

void Span::release() noexcept {
  if (!sparse_) return;
  {
    const std::lock_guard lock(g_mu);
    sparse::release(g_registry, sparse_->id_, first_, last_);
  }
  // The buffer let go outside the lock: its end takes the lock.
  sparse_.reset();
}

std::tuple<u64, u32, u32> Span::chunks() const noexcept { return {sparse_ ? sparse_->id_ : 0, first_, last_}; }

void whole(Class cls) noexcept { add(g_whole, cls, 1); }

void send() {
  if (!g_pending.load(std::memory_order_acquire)) return;
  const u64 now = now_us();
  std::vector<Op> maps, unmaps;
  // Whether a chunk of the pieces' buffers is among those mapped.
  bool geometry = false;
  std::vector<heaps::Tiles> back;
  std::vector<ID3D12Resource*> ended;
  {
    const std::lock_guard lock(g_mu);
    Registry& r = g_registry;
    for (const auto& [id, c] : std::exchange(r.to_map, {})) {
      const auto e = r.buffers.find(id);
      if (e == r.buffers.end()) continue;
      const auto k = e->second.chunks.find(c);
      if (k == e->second.chunks.end() || k->second.mapped) continue;
      k->second.mapped = true;
      geometry |= e->second.cls == Class::Geometry;
      const u32 tiles = static_cast<u32>(e->second.chunk / kTile);
      e->second.resource->AddRef();
      k->second.tiles.heap()->AddRef();
      maps.push_back(Op{e->second.resource, c * tiles, tiles, k->second.tiles.heap(),
                        static_cast<u32>(k->second.tiles.at() / kTile)});
      add(g_mapped, e->second.cls, 1);
      add(g_maps, e->second.cls, 1);
    }
    while (!r.idle.empty()) {
      const auto [at, id, c] = r.idle.front();
      if (at + kIdleUs > now) break;
      r.idle.pop_front();
      const auto e = r.buffers.find(id);
      if (e == r.buffers.end() || e->second.dead) continue;
      Entry& entry = e->second;
      const auto k = entry.chunks.find(c);
      if (k == entry.chunks.end() || !k->second.mapped || k->second.users != 0 || k->second.idle_at != at) continue;
      const u32 tiles = static_cast<u32>(entry.chunk / kTile);
      entry.resource->AddRef();
      unmaps.push_back(Op{entry.resource, c * tiles, tiles, nullptr, 0});
      back.push_back(std::move(k->second.tiles));
      entry.chunks.erase(k);
      sub(g_mapped, entry.cls, 1);
      add(g_unmaps, entry.cls, 1);
      sub(g_held, entry.cls, entry.chunk);
    }
    for (const u64 id : std::exchange(r.dead, {})) {
      const auto e = r.buffers.find(id);
      if (e == r.buffers.end()) continue;
      Entry entry = std::move(e->second);
      r.buffers.erase(e);
      const u32 tiles = static_cast<u32>(entry.chunk / kTile);
      for (auto& [c, k] : entry.chunks) {
        entry.resource->AddRef();
        unmaps.push_back(Op{entry.resource, c * tiles, tiles, nullptr, 0});
        back.push_back(std::move(k.tiles));
        sub(g_mapped, entry.cls, 1);
        add(g_unmaps, entry.cls, 1);
        sub(g_held, entry.cls, entry.chunk);
      }
      sub(g_reserved, entry.cls, entry.width);
      sub(g_buffers, entry.cls, 1);
      ended.push_back(entry.resource);  // the entry's reference, retired below
    }
    g_pending.store(!r.to_map.empty() || !r.idle.empty() || !r.dead.empty(), std::memory_order_release);
  }
  send_ops(true, unmaps);
  send_ops(false, maps);
  if (geometry) {
    if (const auto f = hooks().host_geometry_tiles_sent) f();
  }
  // The buffers before their pieces: no buffer left maps a piece given back.
  if (!back.empty() || !ended.empty()) {
    if (const auto f = hooks().host_retire) {
      f(std::move(ended), std::move(back));
    } else {
      for (ID3D12Resource* e : ended) e->Release();
      back.clear();
    }
  }
}

void set_sparse_hooks(const SparseHooks& h) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = h;
}

namespace detail {

std::optional<u64> round_up_to_chunk(u64 size, u64 chunk) noexcept {
  if (chunk == 0) return std::nullopt;
  size = std::max<u64>(size, 1);
  const u64 remainder = size % chunk;
  if (remainder == 0) return size;
  if (size > UINT64_MAX - (chunk - remainder)) return std::nullopt;
  return size + (chunk - remainder);
}

std::optional<std::pair<u32, u32>> span_chunks(u64 width, u64 chunk, u64 at, u64 len) noexcept {
  if (chunk == 0 || at >= width) return std::nullopt;
  // Saturation makes an oversized range cover the remaining buffer instead
  // of wrapping back to an earlier chunk.
  const u64 n = std::max<u64>(len, 1);
  const u64 end = std::min(at > UINT64_MAX - n ? UINT64_MAX : at + n, width);
  return std::pair(static_cast<u32>(at / chunk), static_cast<u32>((end - 1) / chunk));
}

bool switch_on(std::string_view name, std::optional<std::string_view> value) {
  if (!value) return false;
  std::string_view v = *value;
  constexpr std::string_view space = " \t\n\r\f\v";
  const usize from = v.find_first_not_of(space);
  v = from == std::string_view::npos ? std::string_view() : v.substr(from, v.find_last_not_of(space) - from + 1);
  std::string lower(v);
  for (char& c : lower) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  if (lower == "1" || lower == "on" || lower == "true" || lower == "yes") return true;
  if (lower.empty() || lower == "0" || lower == "off" || lower == "false" || lower == "no") return false;
  log_text(Level::Warn, "core", std::string(name) + ": \"" + std::string(*value) + "\" is not a switch word, read as on; use 1 or 0");
  return true;
}

Counts counts(Class cls) noexcept {
  const usize i = static_cast<usize>(cls);
  const auto get = [&](const Count& c) { return c[i].load(std::memory_order_relaxed); };
  return Counts{std::max(g_tier.load(std::memory_order_relaxed), 0),
                get(g_buffers),
                get(g_reserved),
                get(g_held),
                get(g_mapped),
                get(g_whole),
                get(g_refused),
                g_maps[i].exchange(0, std::memory_order_relaxed),
                g_unmaps[i].exchange(0, std::memory_order_relaxed)};
}

void reset() noexcept {
  g_tier.store(-1, std::memory_order_relaxed);
  g_pending.store(false, std::memory_order_relaxed);
  for (Count* c : {&g_buffers, &g_reserved, &g_held, &g_mapped, &g_whole, &g_refused, &g_maps, &g_unmaps}) {
    for (auto& a : *c) a.store(0, std::memory_order_relaxed);
  }
}

}  // namespace detail

}  // namespace larp::gpu::sparse

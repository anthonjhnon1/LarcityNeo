// The console's ray-tracing structure builder (XboxBvhBuilder.dll) at its API
// boundary (port of larp-gpu bvh.rs at 06c7b857).
//
// The title's calls into it are hooked at the title's imports (apps/larp
// places them), and the two title functions every block of structure memory
// comes from and goes back through (xmem_alloc_wc_256_or_break,
// xmem_free_bvh) are detoured beside them. The DLL's prebuild, build,
// rehydrate and copy are not called while the host has ray tracing: the
// prebuild is answered with the host device's sizes, and the other three with
// host structures alone (rt.rs). The title's structure memory is then the
// layer's buffers on the card: each block the title asks for is a host
// buffer and its card address (`structure_block`), and a free of one
// releases it (`structure_freed`). Without host ray tracing the prebuild is
// the DLL's own and the two memory functions run as they were. The imports
// and the two detours are placed together or not at all (`now_hooked`).
//
// rt.rs, pieces.rs and host.rs are still the Rust's: their parts go through
// BvhHooks, and the front end still places the Rust's functions. Not ported:
// the profiler zones (the C++ Tracy layer is not vendored), and the
// diagnostics-only failure count, walker report and timing line.
#pragma once

#include <array>
#include <optional>
#include <span>

#include "larp/core/base.h"
#include "larp/gpu/descriptor.h"

namespace larp::gpu::bvh {

// Whether the calls are hooked: only then are host structures built.
[[nodiscard]] bool hooked() noexcept;

// The bytes of an index buffer in the console's packed format (DXGI format
// 53 in a geometry description) at `ib`, as the builder's triangle loaders
// read it: a 12-byte header whose first dword's low 17 bits count 16-byte
// block records after it, then a dword per triangle (the second header
// dword counts them), then 16-bit indices placed by the records. 0 if the
// header cannot be read. A piece's address is read from its system copy.
[[nodiscard]] u64 packed_indices(u64 ib);

// The address a view of a ray-tracing structure names: a shader resource
// view of dimension 11 (raytracing acceleration structure), its Location in
// the description's dwords 4 and 5. Only with the builder's calls hooked.
[[nodiscard]] std::optional<u64> structure_view(const descriptor::View& view) noexcept;

// In place of the DLL's GetRaytracingAccelerationStructurePrebuildInfo:
// `info` (result, scratch and update scratch sizes, 24 bytes) is the host's
// answer, or without host ray tracing the DLL's own.
void prebuild(usize self, const u8* inputs, const u8* stream, u8* info);
// In place of BuildRaytracingAccelerationStructureBatched2X: the host
// structures alone.
void build(usize self, usize list, u32 count, const u8* descs);
// In place of RehydrateRaytracingAccelerationStructureBatched2X: the host
// structures alone; S_OK.
i32 rehydrate(usize self, usize list, u32 count, const u8* descs, const u64* cpu);
// In place of CopyRaytracingAccelerationStructure: the host structures alone.
void copy(usize self, usize list, u64 dest, u64 source, u32 mode);

// In place of xmem_alloc_wc_256_or_break(size): a block of structure memory,
// a host buffer's card address; the title's own function (`title`) makes it
// without host ray tracing, or where no buffer could be made.
u64 structure_block(u64 size, u64 (*title)(u64));
// In place of xmem_free_bvh(memory): true when the title's own function is to
// run as well.
bool structure_freed(u64 at);
// The hooks are in place; `console_prebuild` is what the prebuild's import was
// bound to, called when the host has no ray tracing.
void now_hooked(uptr console_prebuild);

// The addresses of the title's g_mem_bvh_arena_q and
// g_mem_bvh_alloc_fail_count_q (0 / none: not known for this build).
void arena_at(uptr global, std::optional<uptr> failures) noexcept;
// The size of the range the title's structure arena handed out at `at`, 0
// for an address it did not hand out or without an arena. Calls the
// allocator's own size entry, which takes a title lock.
[[nodiscard]] u64 handed_out(u64 at);
// Whether `at` lies in the title's structure arena's block; false without an
// arena. A title lock, as handed_out.
[[nodiscard]] bool in_arena(u64 at);

// What bvh takes from host.rs, pieces.rs and rt.rs.
struct BvhHooks {
  // host::read_into: title memory at `at` into `into`; false where unreadable.
  bool (*host_read_into)(u64 at, std::span<u8> into) = nullptr;
  // pieces::readable(at, len, Reader::PackedIndices) (null: `at`).
  u64 (*pieces_readable)(u64 at, u64 len) = nullptr;
  // rt::prebuild (null or none: the DLL's).
  std::optional<std::array<u64, 3>> (*rt_prebuild)(u64 inputs, u64 stream) = nullptr;
  void (*rt_built)(usize list, u32 count, const u8* descs) = nullptr;                      // rt::built
  void (*rt_rehydrated)(usize list, u32 count, const u8* descs, const u64* cpu) = nullptr;  // rt::rehydrated
  void (*rt_copied)(usize list, u64 dest, u64 source, u32 mode) = nullptr;                 // rt::copied
  // rt::block (null: the title's own function).
  u64 (*rt_block)(u64 size, u64 (*title)(u64)) = nullptr;
  bool (*rt_freed)(u64 at) = nullptr;  // rt::freed (null: the title's runs)
};
void set_bvh_hooks(const BvhHooks& hooks) noexcept;

namespace detail {
// packed_indices' arithmetic: the length with header dwords `d0`, `d1` and
// its block records read (empty where there are none or they could not be
// read: the furthest placement is then the format's maximum).
[[nodiscard]] u64 packed_indices_len(u32 d0, u32 d1, std::span<const u8> records) noexcept;
// Tests: not hooked, no arena.
void reset() noexcept;
}  // namespace detail

}  // namespace larp::gpu::bvh

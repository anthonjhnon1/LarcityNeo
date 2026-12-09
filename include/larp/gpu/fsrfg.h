// AMD FSR frame generation: the second of dlssfg's two generators, through
// AMD's runtime (ffx), which runs the newest version the card has (FSR 4's
// frame generation on the cards that have it, else FSR 3.1's frame
// interpolation). It generates one frame to each of the title's (port of
// larp-gpu fsrfg.rs at 06c7b857).
//
// It is driven by hand (`frame-interpolation-api.md`, "Dispatch frame
// generation"): AMD's replacement swap chain is not made, since dlssfg shows
// and paces the pictures itself. The configuration and the preparation name
// FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY (the generation has no
// flags), which keeps the context off the swap chain, as AMD's sample does
// where it has no replacement swap chain.
//
// A frame of the title's is given to it by three calls, in the order FSR 4
// requires, all recorded at the title's present on dlssfg's list, on the
// graphics queue: the configuration; the preparation, with the frame's depth,
// motion vectors, jitter and camera, as the title gives them to its own
// FidelityFX upscaler; and the generation, with the title's picture in and
// the frame before it out. The three name one frame number, one more than the
// last frame's: any other step, or a reset, starts the generation anew.
//
// The context is not thread-safe: it is made, used and destroyed under
// dlssfg's lock of its presenting side.
//
// DittoSR's frame generation is the same three calls on its runtime
// (ffx::Library::Ditto), which makes a context of its own and answers its
// preparation and generation with its warp. It takes FSR 3.1's preparation,
// not FSR 4's second one: the first's fields are the start of the second's,
// so the same description is passed with the first's type, and the camera's
// axes after them are not read.
//
// dlssfg (the caller) is still the Rust's.
#pragma once

#include <array>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>

#include "larp/core/base.h"
#include "larp/gpu/ffx.h"

struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace larp::gpu::fsrfg {

// FfxApiCreateContextFramegenerationFlags.
inline constexpr u32 kMotionVectorsAtOutput = 1u << 1;
inline constexpr u32 kMotionVectorsJittered = 1u << 2;
inline constexpr u32 kDepthInverted = 1u << 3;
inline constexpr u32 kHighDynamicRange = 1u << 5;
// FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY.
inline constexpr u32 kNoSwapChain = 1u << 3;
// FFX_FRAMEGENERATION_VERSION: the headers these descriptions are from
// (4.0.2).
inline constexpr u32 kHeadersVersion = (4u << 22) | 2;
// FfxApiBackbufferTransferFunction.
inline constexpr u32 kTransferSrgb = 0;
inline constexpr u32 kTransferScrgb = 2;
// DXGI_FORMAT_R16G16B16A16_FLOAT.
inline constexpr u32 kHalfFloatPicture = 10;

// ffxCreateContextDescFrameGeneration.
struct CreateDesc {
  ffx::Header header;
  u32 flags = 0;
  std::array<u32, 2> display{};
  std::array<u32, 2> max_render{};
  u32 format = 0;
};
// ffxCreateContextDescFrameGenerationVersion.
struct CreateVersion {
  ffx::Header header;
  u32 version = 0;
};
// ffxConfigureDescFrameGeneration.
struct Configure {
  ffx::Header header;
  void* swap_chain = nullptr;
  const void* present_callback = nullptr;
  void* present_callback_context = nullptr;
  const void* generation_callback = nullptr;
  void* generation_callback_context = nullptr;
  bool enabled = false;
  bool allow_async = false;
  ffx::Resource hudless;
  u32 flags = 0;
  bool only_generated = false;
  std::array<i32, 4> rect{};
  u64 frame = 0;
};
// ffxDispatchDescFrameGenerationPrepareV2.
struct Prepare {
  ffx::Header header;
  u64 frame = 0;
  u32 flags = 0;
  void* list = nullptr;
  std::array<u32, 2> render{};
  std::array<f32, 2> jitter{};
  std::array<f32, 2> vectors_scale{};
  f32 frame_ms = 0;
  bool reset = false;
  f32 near_plane = 0;
  f32 far_plane = 0;
  f32 fov = 0;
  f32 meters = 0;
  ffx::Resource depth;
  ffx::Resource vectors;
  std::array<f32, 3> position{};
  std::array<f32, 3> up{};
  std::array<f32, 3> right{};
  std::array<f32, 3> forward{};
};
// ffxDispatchDescFrameGeneration.
struct Generate {
  ffx::Header header;
  void* list = nullptr;
  ffx::Resource picture;
  std::array<ffx::Resource, 4> outputs{};
  u32 count = 0;
  bool reset = false;
  u32 transfer = 0;
  std::array<f32, 2> luminance{};
  std::array<i32, 4> rect{};
  u64 frame = 0;
};
// FfxApiEffectMemoryUsage and ffxQueryDescFrameGenerationGetGPUMemoryUsage.
struct MemoryUsage {
  u64 total = 0;
  u64 aliasable = 0;
};
struct MemoryQuery {
  ffx::Header header;
  MemoryUsage* usage = nullptr;
};
// The headers' layouts on x64 (offsets as the Rust's #[repr(C)] structs have them).
static_assert(sizeof(CreateDesc) == 40 && sizeof(Configure) == 144 && sizeof(Prepare) == 232 &&
              sizeof(Generate) == 312);
static_assert(offsetof(CreateDesc, flags) == 16 && offsetof(CreateDesc, display) == 20 &&
              offsetof(CreateDesc, format) == 36);
static_assert(offsetof(Configure, enabled) == 56 && offsetof(Configure, hudless) == 64 &&
              offsetof(Configure, flags) == 112 && offsetof(Configure, only_generated) == 116 &&
              offsetof(Configure, rect) == 120 && offsetof(Configure, frame) == 136);
static_assert(offsetof(Prepare, list) == 32 && offsetof(Prepare, frame_ms) == 64 && offsetof(Prepare, reset) == 68 &&
              offsetof(Prepare, near_plane) == 72 && offsetof(Prepare, meters) == 84 && offsetof(Prepare, depth) == 88 &&
              offsetof(Prepare, vectors) == 136 && offsetof(Prepare, position) == 184 &&
              offsetof(Prepare, forward) == 220);
static_assert(offsetof(Generate, picture) == 24 && offsetof(Generate, outputs) == 72 &&
              offsetof(Generate, count) == 264 && offsetof(Generate, reset) == 268 &&
              offsetof(Generate, transfer) == 272 && offsetof(Generate, luminance) == 276 &&
              offsetof(Generate, rect) == 284 && offsetof(Generate, frame) == 304);
static_assert(offsetof(MemoryQuery, usage) == 16 && sizeof(MemoryQuery) == 24);

// The context's creation flags for these inputs and pictures (a DXGI
// format); a context is made again when they change.
[[nodiscard]] u32 flags(bool depth_inverted, bool vectors_jittered, bool vectors_at_output, u32 picture) noexcept;

// What one generation is given.
struct Frame {
  // The swap chain the pictures are shown on.
  void* swap_chain = nullptr;
  // Our copies of the frame's depth and motion vectors, in the state of a
  // shader's read outside the pixel stage.
  ID3D12Resource* depth = nullptr;
  ID3D12Resource* vectors = nullptr;
  // The title's picture, in the same state; and the generated one's
  // texture, in the state of unordered access. Each is left as it was.
  ID3D12Resource* picture = nullptr;
  ID3D12Resource* output = nullptr;
  std::array<u32, 2> size{};
  // A DXGI format.
  u32 format = 0;
  std::array<u32, 2> render{};
  // As the title gives them to its upscaler: jitter in render pixels, the
  // motion vectors' scale to pixels, the two plane distances in its order
  // and the vertical field of view in radians.
  std::array<f32, 2> jitter{};
  std::array<f32, 2> vectors_scale{};
  std::array<f32, 2> planes{};
  f32 fov = 0;
  f32 frame_ms = 0;
  bool reset = false;
  // The camera in the world: its position and its unit axes.
  std::array<f32, 3> position{};
  std::array<f32, 3> up{};
  std::array<f32, 3> right{};
  std::array<f32, 3> forward{};
  // The colour without the interface (hudless), read by the configuration;
  // null: the input stays empty.
  ID3D12Resource* hudless = nullptr;
};

// A frame generation context of the runtime's. Destroyed with the object
// (every list of ours that named it has run by then).
class Context {
 public:
  // A context for pictures of `size` and `format` (DXGI), from inputs of
  // `render` at most, with creation `flags` (fsrfg::flags).
  [[nodiscard]] static std::expected<Context, std::string> make(ffx::Library library, std::array<u32, 2> size,
                                                                u32 format, std::array<u32, 2> render, u32 flags);
  Context(Context&& other) noexcept;
  Context& operator=(Context&& other) noexcept;
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  ~Context();

  // The runtime that made it.
  [[nodiscard]] ffx::Library library() const noexcept { return library_; }
  // The version the runtime runs for it, as it names it.
  [[nodiscard]] const std::string& provider() const noexcept { return provider_; }
  // The card memory it took, in bytes (0: not said).
  [[nodiscard]] u64 memory() const noexcept { return memory_; }

  // Records the generation of the frame before `f`'s picture on `list`; the
  // error: the call that failed and its code.
  [[nodiscard]] std::expected<void, std::string> generate(ID3D12GraphicsCommandList* list, const Frame& f);

 private:
  Context(ffx::Library library, ffx::Context handle, std::string provider, u64 memory) noexcept
      : library_(library), handle_(handle), provider_(std::move(provider)), memory_(memory) {}
  void destroy() noexcept;

  ffx::Library library_ = ffx::Library::Amd;
  ffx::Context handle_ = nullptr;
  // The number of the next frame given to it.
  u64 next_ = 0;
  std::string provider_;
  u64 memory_ = 0;
};

}  // namespace larp::gpu::fsrfg

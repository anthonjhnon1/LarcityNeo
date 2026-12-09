#include "larp/gpu/fsrfg.h"

#include <format>
#include <utility>

#include "larp/core/log.h"

namespace larp::gpu::fsrfg {

namespace {

// The swap chain's colour space is left at DXGI's default, which for a
// half-float picture is linear scRGB: the one picture format of ours that is
// high dynamic range.
bool hdr(u32 picture) noexcept { return picture == kHalfFloatPicture; }

ffx::Resource none() noexcept { return ffx::Resource{}; }

}  // namespace

u32 flags(bool depth_inverted, bool vectors_jittered, bool vectors_at_output, u32 picture) noexcept {
  u32 out = 0;
  if (depth_inverted) out |= kDepthInverted;
  if (vectors_jittered) out |= kMotionVectorsJittered;
  if (vectors_at_output) out |= kMotionVectorsAtOutput;
  if (hdr(picture)) out |= kHighDynamicRange;
  return out;
}

std::expected<Context, std::string> Context::make(ffx::Library library, std::array<u32, 2> size, u32 format,
                                                  std::array<u32, 2> render, u32 flags_) {
  const ffx::Api* const api = ffx::api(library);
  if (api == nullptr) return std::unexpected(std::string("no FidelityFX runtime"));
  std::optional<ffx::BackendDx12> backend = ffx::backend();
  if (!backend) return std::unexpected(std::string("no host device"));
  CreateVersion version{ffx::Header{ffx::kCreateFramegenerationVersion, &backend->header}, kHeadersVersion};
  CreateDesc desc{ffx::Header{ffx::kCreateFramegeneration, &version.header}, flags_, size, render,
                  ffx::surface_format(format)};
  ffx::Context handle = nullptr;
  // A chain of descriptions that live until the call returns; no allocation
  // callbacks.
  const u32 result = api->create(&handle, &desc.header, nullptr);
  if (result != ffx::kOk || handle == nullptr) {
    return std::unexpected(std::format("the context could not be made (FidelityFX {})", result));
  }
  // (DittoSR's own context answers no version query.)
  std::string provider = ffx::provider(library, &handle).value_or(library == ffx::Library::Amd ? "?" : "DittoSR");
  MemoryUsage usage;
  MemoryQuery query{ffx::Header{ffx::kQueryFramegenerationGpuMemoryUsage, nullptr}, &usage};
  const u64 memory = api->query(&handle, &query.header) == ffx::kOk ? usage.total : 0;
  return Context(library, handle, std::move(provider), memory);
}

Context::Context(Context&& other) noexcept
    : library_(other.library_),
      handle_(std::exchange(other.handle_, nullptr)),
      next_(other.next_),
      provider_(std::move(other.provider_)),
      memory_(other.memory_) {}

Context& Context::operator=(Context&& other) noexcept {
  if (this != &other) {
    destroy();
    library_ = other.library_;
    handle_ = std::exchange(other.handle_, nullptr);
    next_ = other.next_;
    provider_ = std::move(other.provider_);
    memory_ = other.memory_;
  }
  return *this;
}

Context::~Context() { destroy(); }

void Context::destroy() noexcept {
  if (handle_ == nullptr) return;
  const ffx::Api* const api = ffx::api(library_);
  if (api == nullptr) return;
  // Every list of ours that named the context has run (as for NGX's feature,
  // dlssfg). The SDK's shutdown configures the context off first to flush its
  // replacement swap chain's work, which there is none of here.
  const u32 result = api->destroy(&handle_, nullptr);
  handle_ = nullptr;
  if (result != ffx::kOk) {
    const std::string_view generator = ffx::name(library_);
    LARP_LOG(Warn, "gpu", "frame generation: the context could not be destroyed", LARP_KV(result),
             LARP_KV(generator));
  }
}

std::expected<void, std::string> Context::generate(ID3D12GraphicsCommandList* list, const Frame& f) {
  const ffx::Api* const api = ffx::api(library_);
  if (api == nullptr) return std::unexpected(std::string("no FidelityFX runtime"));
  const u64 frame = next_++;
  const std::array<i32, 4> rect{0, 0, static_cast<i32>(f.size[0]), static_cast<i32>(f.size[1])};
  ffx::Context handle = handle_;
  Configure configure;
  configure.header = ffx::Header{ffx::kConfigureFramegeneration, nullptr};
  configure.swap_chain = f.swap_chain;
  configure.enabled = true;
  configure.allow_async = false;
  configure.hudless = f.hudless != nullptr ? ffx::resource(f.hudless, ffx::kStateComputeRead) : none();
  configure.flags = kNoSwapChain;
  configure.only_generated = false;
  configure.rect = rect;
  configure.frame = frame;
  // A context the runtime made and a description that lives until the call
  // returns.
  u32 result = api->configure(&handle, &configure.header);
  if (result != ffx::kOk) return std::unexpected(std::format("configuring returned FidelityFX {}", result));

  Prepare prepare;
  // DittoSR: the first preparation's fields, the start of this one (header
  // comment).
  prepare.header = ffx::Header{
      library_ == ffx::Library::Amd ? ffx::kDispatchFramegenerationPrepareV2 : ffx::kDispatchFramegenerationPrepare,
      nullptr};
  prepare.frame = frame;
  prepare.flags = kNoSwapChain;
  prepare.list = list;
  prepare.render = f.render;
  prepare.jitter = f.jitter;
  for (usize i = 0; i < 2; ++i) prepare.vectors_scale[i] = f.vectors_scale[i] == 0.0f ? 1.0f : f.vectors_scale[i];
  prepare.frame_ms = f.frame_ms;
  prepare.reset = f.reset;
  prepare.near_plane = f.planes[0];
  prepare.far_plane = f.planes[1];
  prepare.fov = f.fov;
  // As AMD's sample: the runtime's own unit.
  prepare.meters = 0.0f;
  prepare.depth = ffx::resource(f.depth, ffx::kStateComputeRead);
  prepare.vectors = ffx::resource(f.vectors, ffx::kStateComputeRead);
  prepare.position = f.position;
  prepare.up = f.up;
  prepare.right = f.right;
  prepare.forward = f.forward;
  // An open list of ours and live textures.
  result = api->dispatch(&handle, &prepare.header);
  if (result != ffx::kOk) return std::unexpected(std::format("the preparation returned FidelityFX {}", result));

  const bool high = hdr(f.format);
  Generate generate;
  generate.header = ffx::Header{ffx::kDispatchFramegeneration, nullptr};
  generate.list = list;
  generate.picture = ffx::resource(f.picture, ffx::kStateComputeRead);
  generate.outputs[0] = ffx::resource(f.output, ffx::kStateUnorderedAccess);
  generate.count = 1;
  generate.reset = f.reset;
  // scRGB's 1.0 is 80 nits: a range of 0 to 80 leaves its values as they are
  // in the runtime's linear colour.
  generate.transfer = high ? kTransferScrgb : kTransferSrgb;
  generate.luminance = high ? std::array<f32, 2>{0.0f, 80.0f} : std::array<f32, 2>{0.0f, 0.0f};
  generate.rect = rect;
  generate.frame = frame;
  result = api->dispatch(&handle, &generate.header);
  if (result != ffx::kOk) return std::unexpected(std::format("the generation returned FidelityFX {}", result));
  return {};
}

}  // namespace larp::gpu::fsrfg

// Host D3D12 checks for emitted shaders: pipeline creation and stand-in stages
// (`stub_vs`, `stub_ps`, `Host`). Port of larp-shader emit/host.rs at 06c7b857.
#pragma once

#include <expected>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "larp/shader/emit/emit.h"

struct ID3D12Device;
struct ID3D12RootSignature;
struct ID3D12PipelineState;

namespace larp::shader::emit::host {

// A vertex shader that feeds `ps`'s inputs (zeros) and a position. The error
// is the text of the ShaderError the pixel shader's container gave.
[[nodiscard]] std::expected<HostShader, std::string> stub_vs(const HostShader& ps);

// A pixel shader that reads nothing and writes target 0.
[[nodiscard]] HostShader stub_ps();

#ifdef _WIN32

/// Move-only COM handle for D3D12 objects returned by `Host`.
template <typename T>
class Handle {
 public:
  Handle() noexcept = default;
  explicit Handle(T* ptr) noexcept : ptr_(ptr) {}
  ~Handle() { reset(); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  Handle(Handle&& o) noexcept : ptr_(std::exchange(o.ptr_, nullptr)) {}
  Handle& operator=(Handle&& o) noexcept {
    if (this != &o) {
      reset();
      ptr_ = std::exchange(o.ptr_, nullptr);
    }
    return *this;
  }

  [[nodiscard]] T* get() const noexcept { return ptr_; }
  [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }
  void reset() noexcept;

 private:
  T* ptr_ = nullptr;
};

using RootSignature = Handle<ID3D12RootSignature>;
using PipelineState = Handle<ID3D12PipelineState>;

/// Shader visibility selector for `Host::root_signature_for` (matches `D3D12_SHADER_VISIBILITY`).
enum class Visibility : u32 {
  All = 0,
  Vertex = 1,
  Pixel = 5,
  Mesh = 7,
};

struct StageSpec {
  const HostShader* shader = nullptr;
  Visibility visibility = Visibility::All;
};

/// Serialises GPU/WARP shader tests across threads (concurrent WARP devices
/// can crash the test process).
[[nodiscard]] std::mutex& gpu_test_lock() noexcept;

/// Host D3D12 device wrapper for validating translated DXIL shaders via real
/// root-signature and PSO creation.
class Host {
 public:
  /// Creates a SM 6.6 D3D12 device on the default hardware adapter, or on WARP
  /// when `force_warp == true` (or `LARP_WARP=1` when `force_warp` is unset).
  [[nodiscard]] static std::expected<Host, std::string> create(
      std::optional<bool> force_warp = std::nullopt);

  Host(Host&& o) noexcept = default;
  Host& operator=(Host&& o) noexcept = default;
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;
  ~Host() = default;

  [[nodiscard]] ID3D12Device* device() const noexcept { return device_.get(); }

  /// Root signature for a vertex + pixel pair.
  [[nodiscard]] std::expected<RootSignature, std::string> root_signature(
      const HostShader& vs, const HostShader& ps) const;

  /// Root signature for an arbitrary list of stages.
  [[nodiscard]] std::expected<RootSignature, std::string> root_signature_for(
      std::span<const StageSpec> stages) const;

  /// Compute pipeline (user data at root parameter 0).
  [[nodiscard]] std::expected<std::pair<RootSignature, PipelineState>, std::string>
  compute_pipeline(const HostShader& cs) const;

  [[nodiscard]] std::expected<PipelineState, std::string> compute_pipeline_with(
      ID3D12RootSignature* root, std::span<const u8> cs) const;

  /// Graphics pipeline from a vertex and pixel shader.
  [[nodiscard]] std::expected<std::pair<RootSignature, PipelineState>, std::string> pipeline(
      const HostShader& vs, const HostShader& ps) const;

  [[nodiscard]] std::expected<PipelineState, std::string> pipeline_with(
      ID3D12RootSignature* root, std::span<const u8> vs, std::span<const u8> ps) const;

  /// Mesh pipeline from a mesh and pixel shader.
  [[nodiscard]] std::expected<std::pair<RootSignature, PipelineState>, std::string> mesh_pipeline(
      const HostShader& ms, const HostShader& ps) const;

  [[nodiscard]] std::expected<PipelineState, std::string> mesh_pipeline_with(
      ID3D12RootSignature* root, std::span<const u8> ms, std::span<const u8> ps) const;

 private:
  explicit Host(Handle<ID3D12Device> device) noexcept : device_(std::move(device)) {}
  [[nodiscard]] std::string explained(long hr) const;

  Handle<ID3D12Device> device_;
};

#endif

}  // namespace larp::shader::emit::host

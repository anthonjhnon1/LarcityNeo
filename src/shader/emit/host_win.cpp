// Host D3D12 checks for emitted shaders: pipeline creation
// (port of larp-shader emit/host.rs at 06c7b857).
#include "larp/shader/emit/host.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "larp/shader/dxbc.h"
#include "larp/shader/emit/container.h"
#include "larp/shader/emit/rect.h"
#include "larp/shader/emit/shader.h"

namespace larp::shader::emit::host {

template <>
void Handle<ID3D12Device>::reset() noexcept {
  if (ptr_ != nullptr) {
    ptr_->Release();
    ptr_ = nullptr;
  }
}

template <>
void Handle<ID3D12RootSignature>::reset() noexcept {
  if (ptr_ != nullptr) {
    ptr_->Release();
    ptr_ = nullptr;
  }
}

template <>
void Handle<ID3D12PipelineState>::reset() noexcept {
  if (ptr_ != nullptr) {
    ptr_->Release();
    ptr_ = nullptr;
  }
}

namespace {

using container::SigElement;

[[nodiscard]] std::optional<std::string> read_env(const char* name) {
  char* buf = nullptr;
  usize len = 0;
  if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
    return std::nullopt;
  }
  std::string out(buf);
  std::free(buf);
  return out;
}

[[nodiscard]] std::string format_hr(HRESULT hr) {
  return std::format("HRESULT {:#010x}", static_cast<u32>(hr));
}

[[nodiscard]] std::expected<std::vector<SigElement>, std::string> sig(std::span<const u8> dxil,
                                                                      FourCC fourcc) {
  const auto c = Container::parse(dxil);
  if (!c) return std::unexpected(c.error().message());
  const Part* p = c->part(fourcc);
  if (!p) return std::vector<SigElement>{};
  auto rows = signature(p->data);
  if (!rows) return std::unexpected(rows.error().message());
  return std::move(*rows);
}

[[nodiscard]] DXGI_FORMAT input_format(const SigElement& e) noexcept {
  const usize i = static_cast<usize>(std::clamp<u8>(e.cols, 1, 4)) - 1;
  static constexpr std::array<DXGI_FORMAT, 4> kFloat = {
      DXGI_FORMAT_R32_FLOAT,
      DXGI_FORMAT_R32G32_FLOAT,
      DXGI_FORMAT_R32G32B32_FLOAT,
      DXGI_FORMAT_R32G32B32A32_FLOAT,
  };
  static constexpr std::array<DXGI_FORMAT, 4> kSint = {
      DXGI_FORMAT_R32_SINT,
      DXGI_FORMAT_R32G32_SINT,
      DXGI_FORMAT_R32G32B32_SINT,
      DXGI_FORMAT_R32G32B32A32_SINT,
  };
  static constexpr std::array<DXGI_FORMAT, 4> kUint = {
      DXGI_FORMAT_R32_UINT,
      DXGI_FORMAT_R32G32_UINT,
      DXGI_FORMAT_R32G32B32_UINT,
      DXGI_FORMAT_R32G32B32A32_UINT,
  };
  if (e.comp == 9) return kFloat[i];
  if (e.comp == 4) return kSint[i];
  return kUint[i];
}

[[nodiscard]] DXGI_FORMAT target_format(const SigElement& e) noexcept {
  if (e.comp == 9) return DXGI_FORMAT_R32G32B32A32_FLOAT;
  if (e.comp == 4) return DXGI_FORMAT_R32G32B32A32_SINT;
  return DXGI_FORMAT_R32G32B32A32_UINT;
}

template <typename T>
struct LocalCom {
  T* ptr = nullptr;
  ~LocalCom() {
    if (ptr != nullptr) ptr->Release();
  }
  LocalCom() = default;
  LocalCom(const LocalCom&) = delete;
  LocalCom& operator=(const LocalCom&) = delete;
};

template <typename T>
struct alignas(8) StreamSub {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
  T value;
};

}  // namespace

std::mutex& gpu_test_lock() noexcept {
  static std::mutex mu;
  return mu;
}

std::expected<Host, std::string> Host::create(std::optional<bool> force_warp) {
  const bool warp = force_warp.has_value()
                        ? *force_warp
                        : (read_env("LARP_WARP").value_or("") == "1");

  if (read_env("LARP_D3D12_DEBUG").has_value()) {
    LocalCom<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(__uuidof(ID3D12Debug),
                                         reinterpret_cast<void**>(&debug.ptr))) &&
        debug.ptr != nullptr) {
      debug.ptr->EnableDebugLayer();
    }
  }

  ID3D12Device* raw_device = nullptr;
  if (warp) {
    LocalCom<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory4),
                                    reinterpret_cast<void**>(&factory.ptr));
    if (FAILED(hr)) return std::unexpected(format_hr(hr));
    LocalCom<IDXGIAdapter> adapter;
    hr = factory.ptr->EnumWarpAdapter(__uuidof(IDXGIAdapter),
                                      reinterpret_cast<void**>(&adapter.ptr));
    if (FAILED(hr)) return std::unexpected(format_hr(hr));
    hr = D3D12CreateDevice(adapter.ptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device),
                           reinterpret_cast<void**>(&raw_device));
    if (FAILED(hr)) return std::unexpected(format_hr(hr));
  } else {
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device),
                                   reinterpret_cast<void**>(&raw_device));
    if (FAILED(hr)) return std::unexpected(format_hr(hr));
    if (raw_device != nullptr) {
      LocalCom<IDXGIFactory4> factory;
      if (SUCCEEDED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4),
                                       reinterpret_cast<void**>(&factory.ptr)))) {
        LocalCom<IDXGIAdapter1> adapter;
        const LUID luid = raw_device->GetAdapterLuid();
        if (SUCCEEDED(factory.ptr->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1),
                                                     reinterpret_cast<void**>(&adapter.ptr)))) {
          DXGI_ADAPTER_DESC1 desc{};
          if (SUCCEEDED(adapter.ptr->GetDesc1(&desc)) &&
              ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
               (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c))) {
            raw_device->Release();
            return std::unexpected("the default device is the software adapter");
          }
        }
      }
    }
  }

  if (raw_device == nullptr) {
    return std::unexpected("no device");
  }
  Handle<ID3D12Device> device(raw_device);

  D3D12_FEATURE_DATA_SHADER_MODEL sm{};
  sm.HighestShaderModel = D3D_SHADER_MODEL_6_6;
  const HRESULT hr = device.get()->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
  if (FAILED(hr)) {
    return std::unexpected(format_hr(hr));
  }
  if (sm.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
    return std::unexpected(std::format("the device supports SM {:#x} only",
                                       static_cast<u32>(sm.HighestShaderModel)));
  }

  return Host(std::move(device));
}

std::string Host::explained(long hr_val) const {
  std::string text = format_hr(static_cast<HRESULT>(hr_val));
  LocalCom<ID3D12InfoQueue> queue;
  if (FAILED(device_.get()->QueryInterface(__uuidof(ID3D12InfoQueue),
                                           reinterpret_cast<void**>(&queue.ptr))) ||
      queue.ptr == nullptr) {
    return text;
  }
  const UINT64 count = queue.ptr->GetNumStoredMessages();
  for (UINT64 i = 0; i < count; ++i) {
    SIZE_T len = 0;
    queue.ptr->GetMessage(i, nullptr, &len);
    if (len == 0) continue;
    std::vector<u64> buf((len + 7) / 8, 0);
    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
    if (SUCCEEDED(queue.ptr->GetMessage(i, msg, &len)) && msg->pDescription != nullptr &&
        msg->DescriptionByteLength > 1) {
      text.append(" | ");
      text.append(msg->pDescription, msg->DescriptionByteLength - 1);
    }
  }
  queue.ptr->ClearStoredMessages();
  return text;
}

std::expected<RootSignature, std::string> Host::root_signature(const HostShader& vs,
                                                               const HostShader& ps) const {
  const std::array<StageSpec, 2> stages = {{
      {&vs, Visibility::Vertex},
      {&ps, Visibility::Pixel},
  }};
  return root_signature_for(stages);
}

std::expected<RootSignature, std::string> Host::root_signature_for(
    std::span<const StageSpec> stages) const {
  std::vector<D3D12_ROOT_PARAMETER1> params;
  params.reserve(stages.size() + 8);
  for (const StageSpec& st : stages) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants.ShaderRegister = 0;
    p.Constants.RegisterSpace = shader::kUserDataSpace;
    p.Constants.Num32BitValues = std::max<u32>(st.shader->user_data_dwords(), 1);
    p.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(st.visibility);
    params.push_back(p);
  }

  std::vector<std::pair<u8, u8>> views;
  for (const StageSpec& st : stages) {
    for (u8 r : st.shader->root_cbvs) views.emplace_back(r, u8{0});
    for (u8 r : st.shader->root_srvs) views.emplace_back(r, u8{1});
    for (u8 r : st.shader->root_uavs) views.emplace_back(r, u8{2});
  }
  std::sort(views.begin(), views.end());
  views.erase(std::unique(views.begin(), views.end()), views.end());

  for (const auto& [slot, kind] : views) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = (kind == 1)
                          ? D3D12_ROOT_PARAMETER_TYPE_SRV
                          : (kind == 2 ? D3D12_ROOT_PARAMETER_TYPE_UAV
                                       : D3D12_ROOT_PARAMETER_TYPE_CBV);
    p.Descriptor.ShaderRegister = slot;
    p.Descriptor.RegisterSpace = shader::kRootCbvSpace;
    p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params.push_back(p);
  }

  std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
  for (const StageSpec& st : stages) {
    for (usize n = 0; n < st.shader->static_samplers.size(); ++n) {
      const StaticSampler& d = st.shader->static_samplers[n];
      D3D12_STATIC_SAMPLER_DESC s{};
      s.Filter = static_cast<D3D12_FILTER>(d.filter);
      s.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[0]);
      s.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[1]);
      s.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[2]);
      s.MipLODBias = d.mip_lod_bias;
      s.MaxAnisotropy = d.max_anisotropy;
      s.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(d.comparison);
      s.BorderColor = static_cast<D3D12_STATIC_BORDER_COLOR>(d.border);
      s.MinLOD = d.min_lod;
      s.MaxLOD = d.max_lod;
      s.ShaderRegister = static_cast<u32>(n);
      s.RegisterSpace = shader::kSamplerSpace;
      s.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(st.visibility);
      samplers.push_back(s);
    }
  }

  D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
  desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
  desc.Desc_1_1.NumParameters = static_cast<u32>(params.size());
  desc.Desc_1_1.pParameters = params.empty() ? nullptr : params.data();
  desc.Desc_1_1.NumStaticSamplers = static_cast<u32>(samplers.size());
  desc.Desc_1_1.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
  desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;

  LocalCom<ID3DBlob> blob;
  LocalCom<ID3DBlob> error;
  HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob.ptr, &error.ptr);
  if (FAILED(hr)) return std::unexpected(format_hr(hr));
  if (blob.ptr == nullptr) return std::unexpected("no root signature blob");

  ID3D12RootSignature* root = nullptr;
  hr = device_.get()->CreateRootSignature(0, blob.ptr->GetBufferPointer(),
                                          blob.ptr->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                          reinterpret_cast<void**>(&root));
  if (FAILED(hr)) return std::unexpected(format_hr(hr));
  return RootSignature(root);
}

std::expected<std::pair<RootSignature, PipelineState>, std::string> Host::compute_pipeline(
    const HostShader& cs) const {
  const std::array<StageSpec, 1> stages = {{{&cs, Visibility::All}}};
  auto root = root_signature_for(stages);
  if (!root) return std::unexpected(root.error());
  auto pso = compute_pipeline_with(root->get(), cs.dxil);
  if (!pso) return std::unexpected(pso.error());
  return std::pair<RootSignature, PipelineState>{std::move(*root), std::move(*pso)};
}

std::expected<PipelineState, std::string> Host::compute_pipeline_with(
    ID3D12RootSignature* root, std::span<const u8> cs) const {
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = root;
  desc.CS.pShaderBytecode = cs.data();
  desc.CS.BytecodeLength = cs.size();
  ID3D12PipelineState* pso = nullptr;
  const HRESULT hr = device_.get()->CreateComputePipelineState(
      &desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
  if (FAILED(hr)) return std::unexpected(explained(hr));
  return PipelineState(pso);
}

std::expected<std::pair<RootSignature, PipelineState>, std::string> Host::pipeline(
    const HostShader& vs, const HostShader& ps) const {
  auto root = root_signature(vs, ps);
  if (!root) return std::unexpected(root.error());
  auto pso = pipeline_with(root->get(), vs.dxil, ps.dxil);
  if (!pso) return std::unexpected(pso.error());
  return std::pair<RootSignature, PipelineState>{std::move(*root), std::move(*pso)};
}

std::expected<PipelineState, std::string> Host::pipeline_with(ID3D12RootSignature* root,
                                                              std::span<const u8> vs,
                                                              std::span<const u8> ps) const {
  auto inputs = sig(vs, fourcc::kIsg1);
  if (!inputs) return std::unexpected(inputs.error());
  std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
  for (const SigElement& e : *inputs) {
    if (e.kind != 0) continue;
    D3D12_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = e.name.c_str();
    elem.SemanticIndex = e.index;
    elem.Format = input_format(e);
    elem.InputSlot = 0;
    elem.AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
    elem.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    elem.InstanceDataStepRate = 0;
    layout.push_back(elem);
  }

  auto outputs = sig(ps, fourcc::kOsg1);
  if (!outputs) return std::unexpected(outputs.error());

  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = root;
  desc.VS = {vs.data(), vs.size()};
  desc.PS = {ps.data(), ps.size()};
  desc.SampleMask = std::numeric_limits<u32>::max();
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.InputLayout = {layout.empty() ? nullptr : layout.data(), static_cast<u32>(layout.size())};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.SampleDesc = {1, 0};
  for (auto& rt : desc.BlendState.RenderTarget) {
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  }
  for (const SigElement& o : *outputs) {
    if (o.kind == 16) {
      const usize n = o.row.value_or(0);
      if (n < 8) {
        desc.RTVFormats[n] = target_format(o);
        desc.NumRenderTargets = std::max<u32>(desc.NumRenderTargets, static_cast<u32>(n + 1));
      }
    }
  }
  for (const SigElement& o : *outputs) {
    if (o.kind >= 17 && o.kind <= 19) {
      desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
      desc.DepthStencilState.DepthEnable = TRUE;
      desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    if (o.kind == 20) {
      desc.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
      desc.DepthStencilState.StencilEnable = TRUE;
    }
  }

  ID3D12PipelineState* pso = nullptr;
  const HRESULT hr = device_.get()->CreateGraphicsPipelineState(
      &desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
  if (FAILED(hr)) return std::unexpected(explained(hr));
  return PipelineState(pso);
}

std::expected<std::pair<RootSignature, PipelineState>, std::string> Host::mesh_pipeline(
    const HostShader& ms, const HostShader& ps) const {
  const std::array<StageSpec, 2> stages = {{
      {&ms, Visibility::Mesh},
      {&ps, Visibility::Pixel},
  }};
  auto root = root_signature_for(stages);
  if (!root) return std::unexpected(root.error());
  auto pso = mesh_pipeline_with(root->get(), ms.dxil, ps.dxil);
  if (!pso) return std::unexpected(pso.error());
  return std::pair<RootSignature, PipelineState>{std::move(*root), std::move(*pso)};
}

std::expected<PipelineState, std::string> Host::mesh_pipeline_with(ID3D12RootSignature* root,
                                                                   std::span<const u8> ms,
                                                                   std::span<const u8> ps) const {
  auto outputs = sig(ps, fourcc::kOsg1);
  if (!outputs) return std::unexpected(outputs.error());

  D3D12_BLEND_DESC blend{};
  for (auto& rt : blend.RenderTarget) {
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  }
  D3D12_RT_FORMAT_ARRAY targets{};
  for (const SigElement& o : *outputs) {
    if (o.kind == 16) {
      const usize n = o.row.value_or(0);
      if (n < 8) {
        targets.RTFormats[n] = target_format(o);
        targets.NumRenderTargets = std::max<u32>(targets.NumRenderTargets, static_cast<u32>(n + 1));
      }
    }
  }
  D3D12_DEPTH_STENCIL_DESC depth{};
  DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
  for (const SigElement& o : *outputs) {
    if (o.kind >= 17 && o.kind <= 19) {
      dsv = DXGI_FORMAT_D32_FLOAT;
      depth.DepthEnable = TRUE;
      depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    if (o.kind == 20) {
      dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
      depth.StencilEnable = TRUE;
    }
  }
  D3D12_RASTERIZER_DESC raster{};
  raster.FillMode = D3D12_FILL_MODE_SOLID;
  raster.CullMode = D3D12_CULL_MODE_NONE;
  raster.DepthClipEnable = TRUE;

  struct Stream {
    StreamSub<ID3D12RootSignature*> root;
    StreamSub<D3D12_SHADER_BYTECODE> ms;
    StreamSub<D3D12_SHADER_BYTECODE> ps;
    StreamSub<D3D12_BLEND_DESC> blend;
    StreamSub<u32> mask;
    StreamSub<D3D12_RASTERIZER_DESC> raster;
    StreamSub<D3D12_DEPTH_STENCIL_DESC> depth;
    StreamSub<D3D12_RT_FORMAT_ARRAY> targets;
    StreamSub<DXGI_FORMAT> dsv;
    StreamSub<DXGI_SAMPLE_DESC> samples;
  } stream{
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, {ms.data(), ms.size()}},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {ps.data(), ps.size()}},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, std::numeric_limits<u32>::max()},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, raster},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, targets},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, dsv},
      {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, {1, 0}},
  };

  LocalCom<ID3D12Device2> dev2;
  HRESULT hr = device_.get()->QueryInterface(__uuidof(ID3D12Device2),
                                             reinterpret_cast<void**>(&dev2.ptr));
  if (FAILED(hr) || dev2.ptr == nullptr) return std::unexpected(format_hr(hr));

  D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
  ID3D12PipelineState* pso = nullptr;
  hr = dev2.ptr->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState),
                                     reinterpret_cast<void**>(&pso));
  if (FAILED(hr)) return std::unexpected(explained(hr));
  return PipelineState(pso);
}

template <typename T>
struct alignas(8) StreamSub {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
  T value;
};

}  // namespace larp::shader::emit::host

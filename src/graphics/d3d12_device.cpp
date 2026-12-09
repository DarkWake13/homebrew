// graphics/d3d12_device.cpp — see d3d12_device.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "graphics/d3d12_device.h"
#include "observability/trace.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace gfx {
namespace {

const char* FlName(uint32_t fl) {
    switch (fl) {
        case 0xc200: return "12_2";
        case 0xc100: return "12_1";
        case 0xc000: return "12_0";
        case 0xb100: return "11_1";
        case 0xb000: return "11_0";
        default:     return "?";
    }
}

std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; w && *w; ++w) {
        s.push_back(static_cast<char>(*w < 128 ? *w : '?'));
    }
    return s;
}

} // namespace

DeviceInfo CreateBestDevice(bool enable_debug_layer, bool prefer_warp) {
    DeviceInfo info;

    if (enable_debug_layer) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            OBS_INFO("d3d12", "debug layer enabled");
        } else {
            OBS_WARN("d3d12", "debug layer unavailable (Graphics Tools not installed?)");
        }
    }

    OBS_INFO("d3d12", "CreateBestDevice: calling CreateDXGIFactory2...");
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        info.error = "CreateDXGIFactory2 failed";
        return info;
    }
    OBS_INFO("d3d12", "CreateBestDevice: CreateDXGIFactory2 OK");

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
    };

    ComPtr<ID3D12Device> device;
    ComPtr<IDXGIAdapter1> chosen;

    if (!prefer_warp) {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapterByGpuPreference(
                    i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                    IID_PPV_ARGS(&adapter)) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                continue;  // skip WARP here; it's the explicit fallback below
            }
            OBS_INFO("d3d12", "CreateBestDevice: trying adapter %u fl=0x%x", i, static_cast<unsigned>(levels[0]));
            for (D3D_FEATURE_LEVEL fl : levels) {
                if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), fl, IID_PPV_ARGS(&device)))) {
                    OBS_INFO("d3d12", "CreateBestDevice: D3D12CreateDevice OK fl=0x%x", static_cast<unsigned>(fl));
                    info.feature_level = static_cast<uint32_t>(fl);
                    chosen = adapter;
                    break;
                }
            }
            if (device) {
                break;
            }
        }
    }

    if (!device) {
        ComPtr<IDXGIAdapter1> warp;
        if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
            for (D3D_FEATURE_LEVEL fl : levels) {
                if (SUCCEEDED(D3D12CreateDevice(warp.Get(), fl, IID_PPV_ARGS(&device)))) {
                    info.feature_level = static_cast<uint32_t>(fl);
                    chosen = warp;
                    info.warp = true;
                    break;
                }
            }
        }
    }

    if (!device) {
        info.error = "D3D12CreateDevice failed on all adapters";
        return info;
    }
    info.created = true;
    if (chosen) {
        DXGI_ADAPTER_DESC1 d{};
        chosen->GetDesc1(&d);
        info.adapter = Narrow(d.Description);
        info.vram_bytes = d.DedicatedVideoMemory;
    }

    // Highest shader model (cast integer literals so we don't depend on which
    // D3D_SHADER_MODEL_* names a given SDK defines).
    for (int smv : {0x68, 0x67, 0x66, 0x65, 0x60}) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{};
        sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(smv);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
            info.shader_model_major = (static_cast<int>(sm.HighestShaderModel) >> 4) & 0xf;
            info.shader_model_minor = static_cast<int>(sm.HighestShaderModel) & 0xf;
            break;
        }
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS o0{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o0, sizeof(o0)))) {
        info.resource_binding_tier = static_cast<int>(o0.ResourceBindingTier);
        info.resource_heap_tier = static_cast<int>(o0.ResourceHeapTier);
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1)))) {
        info.wave_ops = o1.WaveOps != 0;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7)))) {
        info.mesh_shaders = o7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof(o16)))) {
        info.gpu_upload_heaps = o16.GPUUploadHeapSupported != 0;
    }

    OBS_INFO("d3d12",
             "device: %s FL=%s SM=%d.%d bindTier=%d heapTier=%d mesh=%d wave=%d gpuUpload=%d warp=%d",
             info.adapter.c_str(), FlName(info.feature_level), info.shader_model_major,
             info.shader_model_minor, info.resource_binding_tier, info.resource_heap_tier,
             static_cast<int>(info.mesh_shaders), static_cast<int>(info.wave_ops),
             static_cast<int>(info.gpu_upload_heaps), static_cast<int>(info.warp));
    return info;
}

BindingModel QueryBindingModel() {
    const DeviceInfo info = CreateBestDevice(false, false);
    const bool sm66 = info.shader_model_major > 6 ||
                      (info.shader_model_major == 6 && info.shader_model_minor >= 6);
    // resource_binding_tier holds the D3D12_RESOURCE_BINDING_TIER_* enum value (3 == Tier 3).
    const bool bindless = info.created && sm66 && info.resource_binding_tier >= 3;
    OBS_INFO("d3d12", "binding model: %s (SM=%d.%d bindTier=%d)",
             bindless ? "Bindless" : "Tables", info.shader_model_major,
             info.shader_model_minor, info.resource_binding_tier);
    return bindless ? BindingModel::Bindless : BindingModel::Tables;
}

namespace {

// Create a bare D3D12 device on the best adapter (12_0, WARP fallback). Returns
// null on failure. Simpler than CreateBestDevice — we only need a live device.
ComPtr<ID3D12Device> MakeDevice() {
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        return nullptr;
    }
    ComPtr<ID3D12Device> device;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapterByGpuPreference(
                i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                IID_PPV_ARGS(&adapter)) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                        IID_PPV_ARGS(&device)))) {
            return device;
        }
    }
    ComPtr<IDXGIAdapter1> warp;
    if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
        if (SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0,
                                        IID_PPV_ARGS(&device)))) {
            return device;
        }
    }
    return nullptr;
}

} // namespace

bool TryCreateComputePipeline(const uint8_t* dxil, size_t size, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "compute PSO: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) {
        return fail("empty DXIL blob");
    }

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) {
        return fail("no D3D12 device (hardware or WARP)");
    }

    // Root signature: one root UAV at u0, matching the lifter's compute shader
    // `RWStructuredBuffer<uint> _xbsx_out : register(u0)`. A root descriptor UAV
    // binds a structured/raw buffer by GPU VA, which is exactly what that maps to.
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    param.Descriptor.ShaderRegister = 0;  // u0
    param.Descriptor.RegisterSpace = 0;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig, sig_err;
    HRESULT hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                             &sig, &sig_err);
    if (FAILED(hr)) {
        std::string msg = "SerializeRootSignature failed";
        if (sig_err) {
            msg += ": ";
            msg.append(static_cast<const char*>(sig_err->GetBufferPointer()),
                       sig_err->GetBufferSize());
        }
        return fail(msg);
    }

    ComPtr<ID3D12RootSignature> root_sig;
    hr = device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                     IID_PPV_ARGS(&root_sig));
    if (FAILED(hr)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "CreateRootSignature failed (hr=0x%08lx)",
                      static_cast<unsigned long>(hr));
        return fail(buf);
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_sig.Get();
    pso_desc.CS.pShaderBytecode = dxil;
    pso_desc.CS.BytecodeLength = size;

    ComPtr<ID3D12PipelineState> pso;
    hr = device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        char buf[80];
        std::snprintf(buf, sizeof(buf),
                      "CreateComputePipelineState rejected DXIL (hr=0x%08lx)",
                      static_cast<unsigned long>(hr));
        return fail(buf);
    }

    OBS_INFO("d3d12", "compute PSO created from %zu-byte DXIL (root UAV @u0)", size);
    return true;
}

static bool BuildGenericComputePipeline(ID3D12Device* device, const uint8_t* dxil, size_t size,
                                        ComPtr<ID3D12RootSignature>* root_sig,
                                        ComPtr<ID3D12PipelineState>* pso, std::string* err) {
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    D3D12_DESCRIPTOR_RANGE uav_range{};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = 6;        // u2..u7 (typed images / extra UAVs)
    uav_range.BaseShaderRegister = 2;    // u0,u1 are the root UAVs above
    uav_range.RegisterSpace = 0;
    uav_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 8;        // t0..t7
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_DESCRIPTOR_RANGE samp_range{};
    samp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samp_range.NumDescriptors = 4;       // s0..s3
    samp_range.BaseShaderRegister = 0;
    samp_range.RegisterSpace = 0;
    samp_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[5]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;   // u0
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;   // u1
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].Descriptor.ShaderRegister = 1;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;  // u2..u7
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uav_range;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;  // t0..t7
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[3].DescriptorTable.NumDescriptorRanges = 1;
    params[3].DescriptorTable.pDescriptorRanges = &srv_range;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;  // s0..s3
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[4].DescriptorTable.NumDescriptorRanges = 1;
    params[4].DescriptorTable.pDescriptorRanges = &samp_range;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 5;
    rs_desc.pParameters = params;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig, sig_err;
    HRESULT hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                             &sig, &sig_err);
    if (FAILED(hr)) {
        std::string msg = "SerializeRootSignature failed";
        if (sig_err) {
            msg += ": ";
            msg.append(static_cast<const char*>(sig_err->GetBufferPointer()),
                       sig_err->GetBufferSize());
        }
        return fail(msg);
    }
    hr = device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                     IID_PPV_ARGS(root_sig->GetAddressOf()));
    if (FAILED(hr)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "CreateRootSignature failed (hr=0x%08lx)",
                      static_cast<unsigned long>(hr));
        return fail(buf);
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_sig->Get();
    pso_desc.CS.pShaderBytecode = dxil;
    pso_desc.CS.BytecodeLength = size;
    hr = device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(pso->GetAddressOf()));
    if (FAILED(hr)) {
        char buf[80];
        std::snprintf(buf, sizeof(buf),
                      "CreateComputePipelineState rejected DXIL (hr=0x%08lx)",
                      static_cast<unsigned long>(hr));
        return fail(buf);
    }
    return true;
}

bool TryCreateComputePipelineGeneric(const uint8_t* dxil, size_t size, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "generic compute PSO: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) return fail("empty DXIL blob");
    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;
    std::string perr;
    if (!BuildGenericComputePipeline(device.Get(), dxil, size, &root_sig, &pso, &perr)) {
        return fail(perr);
    }
    OBS_INFO("d3d12", "generic compute PSO created from %zu-byte DXIL (u0,u1 + SRV/samp tables)", size);
    return true;
}

namespace {

// Build the root-UAV@u0 signature + a compute PSO from `dxil` on `device`.
// Mirrors TryCreateComputePipeline's layout so the same DXIL binds. Returns false
// and fills `err` on failure.
bool BuildPipeline(ID3D12Device* device, const uint8_t* dxil, size_t size,
                   ComPtr<ID3D12RootSignature>* root_sig,
                   ComPtr<ID3D12PipelineState>* pso, std::string* err) {
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    param.Descriptor.ShaderRegister = 0;  // u0

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;

    ComPtr<ID3DBlob> sig, sig_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                           &sig, &sig_err))) {
        if (err) *err = "SerializeRootSignature failed";
        return false;
    }
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(),
                                           sig->GetBufferSize(),
                                           IID_PPV_ARGS(root_sig->GetAddressOf())))) {
        if (err) *err = "CreateRootSignature failed";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_sig->Get();
    pd.CS.pShaderBytecode = dxil;
    pd.CS.BytecodeLength = size;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(pso->GetAddressOf())))) {
        if (err) *err = "CreateComputePipelineState failed";
        return false;
    }
    return true;
}

// A committed buffer on `heap` of `bytes`, initial state `state`, with `flags`.
ComPtr<ID3D12Resource> MakeBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heap,
                                  UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                                  D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> res;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state,
                                               nullptr, IID_PPV_ARGS(&res)))) {
        return nullptr;
    }
    return res;
}

} // namespace

bool RunComputeAndReadback(const uint8_t* dxil, size_t size, uint32_t* out,
                           size_t out_count, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "dispatch: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) return fail("empty DXIL blob");
    if (!out || out_count == 0) return fail("no output buffer");

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;
    std::string err;
    if (!BuildPipeline(device.Get(), dxil, size, &root_sig, &pso, &err)) return fail(err);

    const UINT64 bytes = static_cast<UINT64>(out_count) * sizeof(uint32_t);
    ComPtr<ID3D12Resource> uav = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> readback = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK,
                                                 bytes, D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    if (!uav || !readback) return fail("CreateCommittedResource failed");

    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        return fail("CreateCommandQueue failed");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                         pso.Get(), IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    cl->SetComputeRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = uav.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &b);
    cl->CopyResource(readback.Get(), uav.Get());
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    // Fence-wait for GPU completion.
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("CreateFence failed");
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) {
        CloseHandle(ev);
        return fail("queue Signal failed");
    }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    // Map the readback buffer and copy the result out.
    void* mapped = nullptr;
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(bytes)};
    if (FAILED(readback->Map(0, &read_range, &mapped)) || !mapped) {
        return fail("readback Map failed");
    }
    std::memcpy(out, mapped, static_cast<size_t>(bytes));
    D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);

    OBS_INFO("d3d12", "dispatched + read back %zu uint(s); out[0]=%u", out_count, out[0]);
    return true;
}

bool RunComputeGeneric(const uint8_t* dxil, size_t size,
                       uint32_t* mem_inout, size_t mem_count,
                       const uint32_t* cb_data, size_t cb_count,
                       uint32_t* out, size_t out_count, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "generic dispatch: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) return fail("empty DXIL blob");
    if (!out || out_count == 0) return fail("no output buffer");

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;
    std::string perr;
    if (!BuildGenericComputePipeline(device.Get(), dxil, size, &root_sig, &pso, &perr)) {
        return fail(perr);
    }

    const UINT64 obytes = static_cast<UINT64>(out_count) * sizeof(uint32_t);
    const size_t mc = mem_count > 0 ? mem_count : 4;
    const UINT64 mbytes = static_cast<UINT64>(mc) * sizeof(uint32_t);
    const size_t cc = cb_count > 0 ? cb_count : 4;
    const UINT64 cbytes = static_cast<UINT64>(cc) * sizeof(uint32_t);

    ComPtr<ID3D12Resource> uav_out = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, obytes,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> rb_out = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, obytes,
                                               D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> uav_mem = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, mbytes,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> up_mem = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, mbytes,
                                               D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_GENERIC_READ);
    ComPtr<ID3D12Resource> rb_mem = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, mbytes,
                                               D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> srv_cb = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, cbytes,
                                               D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> up_cb = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, cbytes,
                                              D3D12_RESOURCE_FLAG_NONE,
                                              D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!uav_out || !rb_out || !uav_mem || !up_mem || !rb_mem || !srv_cb || !up_cb) {
        return fail("CreateCommittedResource failed");
    }

    auto copyUpload = [](ID3D12Resource* up, const uint32_t* src, size_t cnt, UINT64 bytes) -> bool {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(up->Map(0, &none, &p)) || !p) return false;
        if (src && cnt > 0) std::memcpy(p, src, static_cast<size_t>(bytes));
        else std::memset(p, 0, static_cast<size_t>(bytes));
        up->Unmap(0, nullptr);
        return true;
    };
    if (!copyUpload(up_mem.Get(), mem_inout, mem_count, mbytes) ||
        !copyUpload(up_cb.Get(), cb_data, cb_count, cbytes)) {
        return fail("upload Map failed");
    }

    // Heap layout: [0..5]=u2..u7 UAV table, [6..13]=t0..t7 SRV table.
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 14;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
        return fail("CreateDescriptorHeap (CBV_SRV_UAV) failed");
    }
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < 6; ++i) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uvd{};
        uvd.Format = DXGI_FORMAT_R32_TYPELESS;
        uvd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uvd.Buffer.NumElements = 1;
        uvd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
        h.ptr += static_cast<SIZE_T>(i) * inc;
        device->CreateUnorderedAccessView(nullptr, nullptr, &uvd, h);
    }
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = static_cast<UINT>(cc);
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
        h.ptr += static_cast<SIZE_T>(6) * inc;
        device->CreateShaderResourceView(srv_cb.Get(), &sd, h);
    }
    for (UINT i = 1; i < 8; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
        h.ptr += static_cast<SIZE_T>(6 + i) * inc;
        device->CreateShaderResourceView(nullptr, &sd, h);
    }

    D3D12_DESCRIPTOR_HEAP_DESC shd{};
    shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    shd.NumDescriptors = 4;
    shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> smp_heap;
    if (FAILED(device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&smp_heap)))) {
        return fail("CreateDescriptorHeap (SAMPLER) failed");
    }
    const UINT sinc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    for (UINT i = 0; i < 4; ++i) {
        D3D12_SAMPLER_DESC smp{};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        D3D12_CPU_DESCRIPTOR_HANDLE h = smp_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(i) * sinc;
        device->CreateSampler(&smp, h);
    }

    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return fail("CreateCommandQueue failed");
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(),
                                         IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    cl->CopyResource(uav_mem.Get(), up_mem.Get());
    cl->CopyResource(srv_cb.Get(), up_cb.Get());
    D3D12_RESOURCE_BARRIER pre[2]{};
    pre[0].Type = pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    pre[0].Transition = {uav_mem.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    pre[1].Transition = {srv_cb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    cl->ResourceBarrier(2, pre);

    ID3D12DescriptorHeap* heaps[] = {heap.Get(), smp_heap.Get()};
    cl->SetDescriptorHeaps(2, heaps);
    cl->SetComputeRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    cl->SetComputeRootUnorderedAccessView(0, uav_out->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(1, uav_mem->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE gh_uav = heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gh_srv = gh_uav;
    gh_srv.ptr += static_cast<SIZE_T>(6) * inc;
    cl->SetComputeRootDescriptorTable(2, gh_uav);
    cl->SetComputeRootDescriptorTable(3, gh_srv);
    cl->SetComputeRootDescriptorTable(4, smp_heap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER post[2]{};
    post[0].Type = post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    post[0].Transition = {uav_out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    post[1].Transition = {uav_mem.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    cl->ResourceBarrier(2, post);
    cl->CopyResource(rb_out.Get(), uav_out.Get());
    cl->CopyResource(rb_mem.Get(), uav_mem.Get());
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return fail("CreateFence failed");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) { CloseHandle(ev); return fail("queue Signal failed"); }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    auto readBack = [](ID3D12Resource* rb, uint32_t* dst, size_t cnt, UINT64 bytes) -> bool {
        if (!dst || cnt == 0) return true;
        void* p = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(bytes)};
        if (FAILED(rb->Map(0, &rr, &p)) || !p) return false;
        std::memcpy(dst, p, static_cast<size_t>(bytes));
        D3D12_RANGE nw{0, 0};
        rb->Unmap(0, &nw);
        return true;
    };
    if (!readBack(rb_out.Get(), out, out_count, obytes) ||
        !readBack(rb_mem.Get(), mem_inout, mem_count, mbytes)) {
        return fail("readback Map failed");
    }

    OBS_INFO("d3d12", "generic dispatch + read back %zu out / %zu mem uints", out_count, mem_count);
    return true;
}

bool RunComputeWithConstantBuffer(const uint8_t* dxil, size_t size,
                                  const uint32_t* cb_data, size_t cb_count,
                                  uint32_t* out, size_t out_count, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "cbv dispatch: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) return fail("empty DXIL blob");
    if (!out || out_count == 0) return fail("no output buffer");
    if (!cb_data || cb_count == 0) return fail("no constant-buffer data");

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    // Capability gate: this path implements only the bindless model so far. A
    // low-tier device takes the (unimplemented) descriptor-table fallback — the
    // Model-1 branch is stubbed here on purpose, behind the same seam codegen uses.
    {
        bool bindless = false;
        D3D12_FEATURE_DATA_SHADER_MODEL sm{};
        sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            static_cast<int>(sm.HighestShaderModel) >= 0x66) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3) {
                bindless = true;
            }
        }
        if (!bindless) {
            return fail("device lacks SM6.6 + Binding Tier 3; "
                        "descriptor-table fallback (Model 1) not implemented yet");
        }
    }

    // Root signature: root UAV @u0 (output) + a directly-indexed CBV/SRV/UAV heap so
    // the shader can fetch the CB's SRV via ResourceDescriptorHeap[0] (SM6.6).
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    param.Descriptor.ShaderRegister = 0;  // u0

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;

    ComPtr<ID3DBlob> sig, sig_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err))) {
        return fail("SerializeRootSignature failed");
    }
    ComPtr<ID3D12RootSignature> root_sig;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                           IID_PPV_ARGS(&root_sig)))) {
        return fail("CreateRootSignature failed");
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_sig.Get();
    pd.CS.pShaderBytecode = dxil;
    pd.CS.BytecodeLength = size;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        return fail("CreateComputePipelineState rejected DXIL");
    }

    // Output UAV + readback buffers (same as RunComputeAndReadback).
    const UINT64 obytes = static_cast<UINT64>(out_count) * sizeof(uint32_t);
    ComPtr<ID3D12Resource> uav = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, obytes,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> readback = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, obytes,
                                                 D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    // Constant buffer: a default-heap raw buffer seeded from an upload buffer.
    const UINT64 cbytes = static_cast<UINT64>(cb_count) * sizeof(uint32_t);
    ComPtr<ID3D12Resource> cb = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, cbytes,
                                           D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> cb_upload = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, cbytes,
                                                  D3D12_RESOURCE_FLAG_NONE,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!uav || !readback || !cb || !cb_upload) return fail("CreateCommittedResource failed");

    {   // Seed the upload buffer with the CB bytes.
        void* m = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(cb_upload->Map(0, &none, &m)) || !m) return fail("cb upload Map failed");
        std::memcpy(m, cb_data, static_cast<size_t>(cbytes));
        cb_upload->Unmap(0, nullptr);
    }

    // Shader-visible CBV/SRV/UAV heap, one descriptor: a RAW SRV over the CB buffer
    // (ByteAddressBuffer in HLSL). Heap slot 0 is what ResourceDescriptorHeap[0] reads.
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
        return fail("CreateDescriptorHeap failed");
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = static_cast<UINT>(cb_count);
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device->CreateShaderResourceView(cb.Get(), &srv, heap->GetCPUDescriptorHandleForHeapStart());

    // Command list: upload CB, transition it to a shader resource, dispatch, copy out.
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        return fail("CreateCommandQueue failed");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                         pso.Get(), IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    cl->CopyResource(cb.Get(), cb_upload.Get());
    D3D12_RESOURCE_BARRIER to_srv{};
    to_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_srv.Transition.pResource = cb.Get();
    to_srv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_srv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    to_srv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_srv);

    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = uav.Get();
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_copy);
    cl->CopyResource(readback.Get(), uav.Get());
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("CreateFence failed");
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) {
        CloseHandle(ev);
        return fail("queue Signal failed");
    }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    void* mapped = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(obytes)};
    if (FAILED(readback->Map(0, &rr, &mapped)) || !mapped) return fail("readback Map failed");
    std::memcpy(out, mapped, static_cast<size_t>(obytes));
    D3D12_RANGE nw{0, 0};
    readback->Unmap(0, &nw);

    OBS_INFO("d3d12", "cbv dispatch (bindless) + read back %zu uint(s); out[0]=%u", out_count, out[0]);
    return true;
}

bool RunComputeWithTexture(const uint8_t* dxil, size_t size, const uint32_t* texels,
                           uint32_t width, uint32_t height, uint32_t* out,
                           size_t out_count, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "tex dispatch: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) return fail("empty DXIL blob");
    if (!out || out_count == 0) return fail("no output buffer");
    if (!texels || width == 0 || height == 0) return fail("no texture data");

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    // Capability gate: bindless only for now (same seam as the constant-buffer path).
    {
        bool bindless = false;
        D3D12_FEATURE_DATA_SHADER_MODEL sm{};
        sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            static_cast<int>(sm.HighestShaderModel) >= 0x66) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3) {
                bindless = true;
            }
        }
        if (!bindless) {
            return fail("device lacks SM6.6 + Binding Tier 3; "
                        "descriptor-table fallback (Model 1) not implemented yet");
        }
    }

    // Root signature: root UAV @u0 (output) + directly-indexed heap for the texture SRV.
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    param.Descriptor.ShaderRegister = 0;  // u0
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> sig, sig_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err))) {
        return fail("SerializeRootSignature failed");
    }
    ComPtr<ID3D12RootSignature> root_sig;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                           IID_PPV_ARGS(&root_sig)))) {
        return fail("CreateRootSignature failed");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_sig.Get();
    pd.CS.pShaderBytecode = dxil;
    pd.CS.BytecodeLength = size;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        return fail("CreateComputePipelineState rejected DXIL");
    }

    // Output UAV + readback buffers.
    const UINT64 obytes = static_cast<UINT64>(out_count) * sizeof(uint32_t);
    ComPtr<ID3D12Resource> uav = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, obytes,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> readback = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, obytes,
                                                 D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    if (!uav || !readback) return fail("CreateCommittedResource (buffers) failed");

    // The texture: a default-heap Texture2D<R32G32B32A32_UINT>, COPY_DEST to start.
    D3D12_HEAP_PROPERTIES def_hp{};
    def_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = width;
    td.Height = height;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> tex;
    if (FAILED(device->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &td,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&tex)))) {
        return fail("CreateCommittedResource (texture) failed");
    }

    // Copyable footprint: aligned row pitch + total upload size for subresource 0.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0;
    UINT64 row_bytes = 0, upload_total = 0;
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &num_rows, &row_bytes, &upload_total);
    ComPtr<ID3D12Resource> tex_upload = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
                                                   upload_total, D3D12_RESOURCE_FLAG_NONE,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!tex_upload) return fail("CreateCommittedResource (upload) failed");
    {   // Copy the texels row by row into the upload buffer at the aligned pitch.
        uint8_t* base = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(tex_upload->Map(0, &none, reinterpret_cast<void**>(&base))) || !base) {
            return fail("tex upload Map failed");
        }
        for (UINT row = 0; row < num_rows; ++row) {
            std::memcpy(base + fp.Offset + static_cast<SIZE_T>(row) * fp.Footprint.RowPitch,
                        texels + static_cast<size_t>(row) * width * 4,
                        static_cast<size_t>(row_bytes));
        }
        tex_upload->Unmap(0, nullptr);
    }

    // Shader-visible heap, one descriptor: a Texture2D SRV. Slot 0 == ResourceDescriptorHeap[0].
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
        return fail("CreateDescriptorHeap failed");
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(tex.Get(), &srv, heap->GetCPUDescriptorHandleForHeapStart());

    // Command list: copy texels into the texture, transition to shader resource, dispatch.
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        return fail("CreateCommandQueue failed");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                         pso.Get(), IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = tex.Get();
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = tex_upload.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    D3D12_RESOURCE_BARRIER to_srv{};
    to_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_srv.Transition.pResource = tex.Get();
    to_srv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_srv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    to_srv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_srv);

    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = uav.Get();
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_copy);
    cl->CopyResource(readback.Get(), uav.Get());
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("CreateFence failed");
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) {
        CloseHandle(ev);
        return fail("queue Signal failed");
    }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    void* mapped = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(obytes)};
    if (FAILED(readback->Map(0, &rr, &mapped)) || !mapped) return fail("readback Map failed");
    std::memcpy(out, mapped, static_cast<size_t>(obytes));
    D3D12_RANGE nw{0, 0};
    readback->Unmap(0, &nw);

    OBS_INFO("d3d12", "tex dispatch (bindless) + read back %zu uint(s); out[0]=%u", out_count, out[0]);
    return true;
}

bool RunComputeWithSampledTexture(const uint8_t* dxil, size_t size, const float* texels,
                                  uint32_t width, uint32_t height, uint32_t* out,
                                  size_t out_count, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "sample dispatch: %s", m.c_str());
        return false;
    };
    if (!dxil || size == 0) return fail("empty DXIL blob");
    if (!out || out_count == 0) return fail("no output buffer");
    if (!texels || width == 0 || height == 0) return fail("no texture data");

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    // Capability gate: bindless only (same seam as the other resource paths).
    {
        bool bindless = false;
        D3D12_FEATURE_DATA_SHADER_MODEL sm{};
        sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            static_cast<int>(sm.HighestShaderModel) >= 0x66) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3) {
                bindless = true;
            }
        }
        if (!bindless) {
            return fail("device lacks SM6.6 + Binding Tier 3; "
                        "descriptor-table fallback (Model 1) not implemented yet");
        }
    }

    // Root signature: root UAV @u0 + BOTH heaps directly-indexed (SRV + sampler).
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    param.Descriptor.ShaderRegister = 0;  // u0
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                    D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> sig, sig_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err))) {
        return fail("SerializeRootSignature failed");
    }
    ComPtr<ID3D12RootSignature> root_sig;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                           IID_PPV_ARGS(&root_sig)))) {
        return fail("CreateRootSignature failed");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_sig.Get();
    pd.CS.pShaderBytecode = dxil;
    pd.CS.BytecodeLength = size;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        return fail("CreateComputePipelineState rejected DXIL");
    }

    // Output UAV + readback.
    const UINT64 obytes = static_cast<UINT64>(out_count) * sizeof(uint32_t);
    ComPtr<ID3D12Resource> uav = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, obytes,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> readback = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, obytes,
                                                 D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    if (!uav || !readback) return fail("CreateCommittedResource (buffers) failed");

    // Float texture (sampled -> Texture2D<float4>).
    D3D12_HEAP_PROPERTIES def_hp{};
    def_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = width;
    td.Height = height;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> tex;
    if (FAILED(device->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &td,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&tex)))) {
        return fail("CreateCommittedResource (texture) failed");
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0;
    UINT64 row_bytes = 0, upload_total = 0;
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &num_rows, &row_bytes, &upload_total);
    ComPtr<ID3D12Resource> tex_upload = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
                                                   upload_total, D3D12_RESOURCE_FLAG_NONE,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!tex_upload) return fail("CreateCommittedResource (upload) failed");
    {
        uint8_t* base = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(tex_upload->Map(0, &none, reinterpret_cast<void**>(&base))) || !base) {
            return fail("tex upload Map failed");
        }
        for (UINT row = 0; row < num_rows; ++row) {
            std::memcpy(base + fp.Offset + static_cast<SIZE_T>(row) * fp.Footprint.RowPitch,
                        texels + static_cast<size_t>(row) * width * 4,
                        static_cast<size_t>(row_bytes));
        }
        tex_upload->Unmap(0, nullptr);
    }

    // SRV heap (the texture) + sampler heap (a point/clamp sampler), both shader-visible.
    D3D12_DESCRIPTOR_HEAP_DESC srv_hd{};
    srv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_hd.NumDescriptors = 1;
    srv_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> srv_heap;
    if (FAILED(device->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(&srv_heap)))) {
        return fail("CreateDescriptorHeap (SRV) failed");
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(tex.Get(), &srv,
                                     srv_heap->GetCPUDescriptorHandleForHeapStart());

    D3D12_DESCRIPTOR_HEAP_DESC smp_hd{};
    smp_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    smp_hd.NumDescriptors = 1;
    smp_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> smp_heap;
    if (FAILED(device->CreateDescriptorHeap(&smp_hd, IID_PPV_ARGS(&smp_heap)))) {
        return fail("CreateDescriptorHeap (sampler) failed");
    }
    D3D12_SAMPLER_DESC sd{};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;  // exact texel reads, no filtering
    sd.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    device->CreateSampler(&sd, smp_heap->GetCPUDescriptorHandleForHeapStart());

    // Command list.
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        return fail("CreateCommandQueue failed");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                         pso.Get(), IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = tex.Get();
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = tex_upload.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    D3D12_RESOURCE_BARRIER to_srv{};
    to_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_srv.Transition.pResource = tex.Get();
    to_srv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_srv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    to_srv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_srv);

    ID3D12DescriptorHeap* heaps[] = {srv_heap.Get(), smp_heap.Get()};
    cl->SetDescriptorHeaps(2, heaps);
    cl->SetComputeRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = uav.Get();
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_copy);
    cl->CopyResource(readback.Get(), uav.Get());
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("CreateFence failed");
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) {
        CloseHandle(ev);
        return fail("queue Signal failed");
    }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    void* mapped = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(obytes)};
    if (FAILED(readback->Map(0, &rr, &mapped)) || !mapped) return fail("readback Map failed");
    std::memcpy(out, mapped, static_cast<size_t>(obytes));
    D3D12_RANGE nw{0, 0};
    readback->Unmap(0, &nw);

    OBS_INFO("d3d12", "sample dispatch (bindless) + read back %zu uint(s); out[0]=0x%08x",
             out_count, out[0]);
    return true;
}

bool RunGraphicsIndexed(const uint8_t* vs_dxil, size_t vs_size,
                 const uint8_t* ps_dxil, size_t ps_size,
                 const void* vtx_data, size_t vtx_bytes, uint32_t vtx_count,
                 uint32_t rt_width, uint32_t rt_height, uint32_t num_render_targets,
                 bool enable_depth, bool enable_blend, bool cull_back,
                 const uint32_t* indices, uint32_t index_count,
                 uint32_t read_x, uint32_t read_y,
                 float* out_rgba, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "graphics: %s", m.c_str());
        return false;
    };
    if (!vs_dxil || vs_size == 0 || !ps_dxil || ps_size == 0) return fail("empty DXIL blob");
    if (!vtx_data || vtx_bytes == 0 || vtx_count == 0) return fail("no vertex data");
    if (!out_rgba || rt_width == 0 || rt_height == 0) return fail("no render target");
    if (num_render_targets < 1 || num_render_targets > 8) return fail("num_render_targets must be 1..8");
    if (read_x >= rt_width || read_y >= rt_height) return fail("readback pixel out of range");
    const UINT nrt = num_render_targets;

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    // Capability gate: bindless only (same seam as the compute resource paths) — the
    // VS fetches the vertex SRV via ResourceDescriptorHeap[0].
    {
        bool bindless = false;
        D3D12_FEATURE_DATA_SHADER_MODEL sm{};
        sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            static_cast<int>(sm.HighestShaderModel) >= 0x66) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3) {
                bindless = true;
            }
        }
        if (!bindless) {
            return fail("device lacks SM6.6 + Binding Tier 3; "
                        "descriptor-table fallback (Model 1) not implemented yet");
        }
    }

    // Root signature: no root params — the only resource is the vertex SRV, reached
    // through the directly-indexed CBV/SRV/UAV heap (ResourceDescriptorHeap[0]). No IA
    // input layout (the VS fetches vertices itself by SV_VertexID).
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 0;
    rs_desc.pParameters = nullptr;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> sig, sig_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err))) {
        return fail("SerializeRootSignature failed");
    }
    ComPtr<ID3D12RootSignature> root_sig;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                           IID_PPV_ARGS(&root_sig)))) {
        return fail("CreateRootSignature failed");
    }

    // Graphics PSO: VS + PS, solid fill, no cull (winding-agnostic), no depth, one
    // float4 render target, triangle list, no input layout.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
    gpd.pRootSignature = root_sig.Get();
    gpd.VS.pShaderBytecode = vs_dxil;
    gpd.VS.BytecodeLength = vs_size;
    gpd.PS.pShaderBytecode = ps_dxil;
    gpd.PS.BytecodeLength = ps_size;
    gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gpd.SampleMask = 0xffffffffu;
    gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // Cull back faces when asked (front = clockwise in screen space, the D3D12 default
    // FrontCounterClockwise=FALSE); otherwise draw both windings as before.
    gpd.RasterizerState.CullMode = cull_back ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    gpd.RasterizerState.FrontCounterClockwise = FALSE;
    gpd.RasterizerState.DepthClipEnable = TRUE;
    gpd.DepthStencilState.DepthEnable = enable_depth ? TRUE : FALSE;
    gpd.DepthStencilState.DepthWriteMask =
        enable_depth ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    gpd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;  // nearer (smaller z) wins
    gpd.DepthStencilState.StencilEnable = FALSE;
    gpd.DSVFormat = enable_depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
    gpd.InputLayout.pInputElementDescs = nullptr;
    gpd.InputLayout.NumElements = 0;
    gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpd.NumRenderTargets = nrt;
    for (UINT i = 0; i < nrt; ++i) {
        gpd.RTVFormats[i] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        D3D12_RENDER_TARGET_BLEND_DESC& rtb = gpd.BlendState.RenderTarget[i];
        rtb.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        // Standard over-operator alpha blend: out.rgb = src.rgb*src.a + dst.rgb*(1-src.a),
        // out.a = src.a + dst.a*(1-src.a). Off by default (overwrite), as before.
        if (enable_blend) {
            rtb.BlendEnable = TRUE;
            rtb.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            rtb.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rtb.BlendOp = D3D12_BLEND_OP_ADD;
            rtb.SrcBlendAlpha = D3D12_BLEND_ONE;
            rtb.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            rtb.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
    }
    gpd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&pso)))) {
        return fail("CreateGraphicsPipelineState rejected the VS/PS DXIL");
    }

    // `nrt` render target textures (cleared to 0) + an RTV heap holding one RTV each.
    D3D12_HEAP_PROPERTIES def_hp{};
    def_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rtd{};
    rtd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rtd.Width = rt_width;
    rtd.Height = rt_height;
    rtd.DepthOrArraySize = 1;
    rtd.MipLevels = 1;
    rtd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rtd.SampleDesc.Count = 1;
    rtd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rtd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;  // Color[] zero-initialized => clear to 0
    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{};
    rtv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_hd.NumDescriptors = nrt;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    if (FAILED(device->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(&rtv_heap)))) {
        return fail("CreateDescriptorHeap (RTV) failed");
    }
    const UINT rtv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_base = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    ComPtr<ID3D12Resource> rts[8];
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8] = {};
    for (UINT i = 0; i < nrt; ++i) {
        if (FAILED(device->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &rtd,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                   IID_PPV_ARGS(&rts[i])))) {
            return fail("CreateCommittedResource (render target) failed");
        }
        rtvs[i].ptr = rtv_base.ptr + static_cast<SIZE_T>(i) * rtv_inc;
        device->CreateRenderTargetView(rts[i].Get(), nullptr, rtvs[i]);
    }

    // Optional depth buffer (D32_FLOAT) + DSV, cleared to 1.0 and tested LESS below.
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12DescriptorHeap> dsv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    if (enable_depth) {
        D3D12_RESOURCE_DESC dd{};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = rt_width;
        dd.Height = rt_height;
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE dclear{};
        dclear.Format = DXGI_FORMAT_D32_FLOAT;
        dclear.DepthStencil.Depth = 1.0f;
        if (FAILED(device->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &dd,
                                                   D3D12_RESOURCE_STATE_DEPTH_WRITE, &dclear,
                                                   IID_PPV_ARGS(&depth)))) {
            return fail("CreateCommittedResource (depth buffer) failed");
        }
        D3D12_DESCRIPTOR_HEAP_DESC dsv_hd{};
        dsv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsv_hd.NumDescriptors = 1;
        if (FAILED(device->CreateDescriptorHeap(&dsv_hd, IID_PPV_ARGS(&dsv_heap)))) {
            return fail("CreateDescriptorHeap (DSV) failed");
        }
        dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format = DXGI_FORMAT_D32_FLOAT;
        dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depth.Get(), &dsvd, dsv);
    }

    // Vertex buffer: default-heap raw buffer, filled from an upload buffer, exposed as
    // a ByteAddressBuffer SRV at shader-visible heap slot 0 (ResourceDescriptorHeap[0]).
    ComPtr<ID3D12Resource> vbuf = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, vtx_bytes,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> vup = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, vtx_bytes,
                                            D3D12_RESOURCE_FLAG_NONE,
                                            D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!vbuf || !vup) return fail("CreateCommittedResource (vertex buffers) failed");
    {
        void* base = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(vup->Map(0, &none, &base)) || !base) return fail("vertex upload Map failed");
        std::memcpy(base, vtx_data, vtx_bytes);
        vup->Unmap(0, nullptr);
    }
    D3D12_DESCRIPTOR_HEAP_DESC srv_hd{};
    srv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_hd.NumDescriptors = 1;
    srv_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> srv_heap;
    if (FAILED(device->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(&srv_heap)))) {
        return fail("CreateDescriptorHeap (SRV) failed");
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = static_cast<UINT>(vtx_bytes / 4);
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device->CreateShaderResourceView(vbuf.Get(), &srv,
                                     srv_heap->GetCPUDescriptorHandleForHeapStart());

    // Optional index buffer (R32_UINT). With one bound the draw is indexed: the IA reads
    // indices and feeds each as SV_VertexID, so our SRV-based vertex fetch reads the
    // index-selected vertex — the same path real indexed meshes take (vertex reuse).
    const bool indexed = (indices != nullptr && index_count > 0);
    const size_t idx_bytes = static_cast<size_t>(index_count) * 4;
    ComPtr<ID3D12Resource> ibuf, iup;
    D3D12_INDEX_BUFFER_VIEW ibv{};
    if (indexed) {
        ibuf = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, idx_bytes,
                          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        iup = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, idx_bytes,
                         D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!ibuf || !iup) return fail("CreateCommittedResource (index buffers) failed");
        void* ibase = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(iup->Map(0, &none, &ibase)) || !ibase) return fail("index upload Map failed");
        std::memcpy(ibase, indices, idx_bytes);
        iup->Unmap(0, nullptr);
        ibv.BufferLocation = ibuf->GetGPUVirtualAddress();
        ibv.SizeInBytes = static_cast<UINT>(idx_bytes);
        ibv.Format = DXGI_FORMAT_R32_UINT;
    }

    // Readback staging: one buffer per render target (all share the same footprint).
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0;
    UINT64 row_bytes = 0, rb_total = 0;
    device->GetCopyableFootprints(&rtd, 0, 1, 0, &fp, &num_rows, &row_bytes, &rb_total);
    ComPtr<ID3D12Resource> readbacks[8];
    for (UINT i = 0; i < nrt; ++i) {
        readbacks[i] = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, rb_total,
                                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!readbacks[i]) return fail("CreateCommittedResource (readback) failed");
    }

    // Command list.
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        return fail("CreateCommandQueue failed");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                         pso.Get(), IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    // Upload the vertex buffer (and the index buffer, if any), then transition each to the
    // state its consumer needs: the vertex buffer to a shader resource (the VS reads it via
    // the SRV), the index buffer to INDEX_BUFFER (the IA reads it).
    cl->CopyResource(vbuf.Get(), vup.Get());
    if (indexed) cl->CopyResource(ibuf.Get(), iup.Get());
    D3D12_RESOURCE_BARRIER to_srv[2] = {};
    to_srv[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_srv[0].Transition.pResource = vbuf.Get();
    to_srv[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_srv[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    to_srv[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    UINT nbar = 1;
    if (indexed) {
        to_srv[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_srv[1].Transition.pResource = ibuf.Get();
        to_srv[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        to_srv[1].Transition.StateAfter = D3D12_RESOURCE_STATE_INDEX_BUFFER;
        to_srv[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ++nbar;
    }
    cl->ResourceBarrier(nbar, to_srv);

    ID3D12DescriptorHeap* heaps[] = {srv_heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    D3D12_VIEWPORT vp{};
    vp.Width = static_cast<float>(rt_width);
    vp.Height = static_cast<float>(rt_height);
    vp.MaxDepth = 1.0f;
    cl->RSSetViewports(1, &vp);
    D3D12_RECT scissor{0, 0, static_cast<LONG>(rt_width), static_cast<LONG>(rt_height)};
    cl->RSSetScissorRects(1, &scissor);
    cl->OMSetRenderTargets(nrt, rtvs, FALSE, enable_depth ? &dsv : nullptr);
    const float clear_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (UINT i = 0; i < nrt; ++i) cl->ClearRenderTargetView(rtvs[i], clear_col, 0, nullptr);
    if (enable_depth) cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (indexed) {
        cl->IASetIndexBuffer(&ibv);
        cl->DrawIndexedInstanced(index_count, 1, 0, 0, 0);
    } else {
        cl->DrawInstanced(vtx_count, 1, 0, 0);
    }

    // Transition every RT to copy-source, then copy each into its own readback buffer.
    D3D12_RESOURCE_BARRIER to_copy[8] = {};
    for (UINT i = 0; i < nrt; ++i) {
        to_copy[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy[i].Transition.pResource = rts[i].Get();
        to_copy[i].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        to_copy[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        to_copy[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    cl->ResourceBarrier(nrt, to_copy);
    for (UINT i = 0; i < nrt; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = readbacks[i].Get();
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = rts[i].Get();
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_loc.SubresourceIndex = 0;
        cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    }
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("CreateFence failed");
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) {
        CloseHandle(ev);
        return fail("queue Signal failed");
    }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    // Map each readback buffer and lift out the requested texel (16 bytes = float4) into
    // out_rgba[i*4..]. Same (read_x,read_y) and footprint across all render targets.
    const size_t px_off = fp.Offset + static_cast<size_t>(read_y) * fp.Footprint.RowPitch +
                          static_cast<size_t>(read_x) * 16;
    for (UINT i = 0; i < nrt; ++i) {
        uint8_t* base = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(rb_total)};
        if (FAILED(readbacks[i]->Map(0, &rr, reinterpret_cast<void**>(&base))) || !base) {
            return fail("readback Map failed");
        }
        std::memcpy(out_rgba + static_cast<size_t>(i) * 4, base + px_off, 16);
        D3D12_RANGE nw{0, 0};
        readbacks[i]->Unmap(0, &nw);
    }

    OBS_INFO("d3d12", "graphics draw (bindless, %u RT%s) + pixel readback; RT0 (%u,%u)="
             "(%.3f,%.3f,%.3f,%.3f)", nrt, indexed ? ", indexed" : "", read_x, read_y,
             out_rgba[0], out_rgba[1], out_rgba[2], out_rgba[3]);
    return true;
}

// Non-indexed draw: forward to the indexed path with no index buffer (DrawInstanced).
bool RunGraphics(const uint8_t* vs_dxil, size_t vs_size,
                 const uint8_t* ps_dxil, size_t ps_size,
                 const void* vtx_data, size_t vtx_bytes, uint32_t vtx_count,
                 uint32_t rt_width, uint32_t rt_height, uint32_t num_render_targets,
                 bool enable_depth, bool enable_blend, uint32_t read_x, uint32_t read_y,
                 float* out_rgba, std::string* error) {
    return RunGraphicsIndexed(vs_dxil, vs_size, ps_dxil, ps_size, vtx_data, vtx_bytes, vtx_count,
                              rt_width, rt_height, num_render_targets, enable_depth, enable_blend,
                              /*cull_back=*/false, nullptr, 0, read_x, read_y, out_rgba, error);
}

bool RunGraphicsTextured(const uint8_t* vs_dxil, size_t vs_size,
                         const uint8_t* ps_dxil, size_t ps_size,
                         const void* vtx_data, size_t vtx_bytes, uint32_t vtx_count,
                         const float* tex_texels, uint32_t tex_w, uint32_t tex_h,
                         uint32_t tex_mips,
                         uint32_t rt_width, uint32_t rt_height,
                         uint32_t read_x, uint32_t read_y,
                         float* out_rgba, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("d3d12", "graphics-tex: %s", m.c_str());
        return false;
    };
    if (!vs_dxil || vs_size == 0 || !ps_dxil || ps_size == 0) return fail("empty DXIL blob");
    if (!vtx_data || vtx_bytes == 0 || vtx_count == 0) return fail("no vertex data");
    if (!tex_texels || tex_w == 0 || tex_h == 0) return fail("no texture data");
    if (tex_mips == 0 || tex_mips > 16) return fail("tex_mips must be 1..16");
    if (!out_rgba || rt_width == 0 || rt_height == 0) return fail("no render target");
    if (read_x >= rt_width || read_y >= rt_height) return fail("readback pixel out of range");

    ComPtr<ID3D12Device> device = MakeDevice();
    if (!device) return fail("no D3D12 device (hardware or WARP)");

    // Capability gate: bindless only (same seam as the other resource paths).
    {
        bool bindless = false;
        D3D12_FEATURE_DATA_SHADER_MODEL sm{};
        sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(0x66);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            static_cast<int>(sm.HighestShaderModel) >= 0x66) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3) {
                bindless = true;
            }
        }
        if (!bindless) {
            return fail("device lacks SM6.6 + Binding Tier 3; "
                        "descriptor-table fallback (Model 1) not implemented yet");
        }
    }

    // Root signature: no root params; both the CBV/SRV/UAV heap (vertex + texture SRVs)
    // and the sampler heap are directly indexed. No IA input layout.
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 0;
    rs_desc.pParameters = nullptr;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                    D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> sig, sig_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err))) {
        return fail("SerializeRootSignature failed");
    }
    ComPtr<ID3D12RootSignature> root_sig;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                           IID_PPV_ARGS(&root_sig)))) {
        return fail("CreateRootSignature failed");
    }

    // Graphics PSO: VS + PS, one float4 render target, no cull / depth / input layout.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
    gpd.pRootSignature = root_sig.Get();
    gpd.VS.pShaderBytecode = vs_dxil;
    gpd.VS.BytecodeLength = vs_size;
    gpd.PS.pShaderBytecode = ps_dxil;
    gpd.PS.BytecodeLength = ps_size;
    gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gpd.SampleMask = 0xffffffffu;
    gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gpd.RasterizerState.DepthClipEnable = TRUE;
    gpd.DepthStencilState.DepthEnable = FALSE;
    gpd.DepthStencilState.StencilEnable = FALSE;
    gpd.InputLayout.pInputElementDescs = nullptr;
    gpd.InputLayout.NumElements = 0;
    gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpd.NumRenderTargets = 1;
    gpd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    gpd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&pso)))) {
        return fail("CreateGraphicsPipelineState rejected the VS/PS DXIL");
    }

    // Render target + RTV.
    D3D12_HEAP_PROPERTIES def_hp{};
    def_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rtd{};
    rtd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rtd.Width = rt_width;
    rtd.Height = rt_height;
    rtd.DepthOrArraySize = 1;
    rtd.MipLevels = 1;
    rtd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rtd.SampleDesc.Count = 1;
    rtd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rtd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE rt_clear{};
    rt_clear.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    ComPtr<ID3D12Resource> rt;
    if (FAILED(device->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &rtd,
                                               D3D12_RESOURCE_STATE_RENDER_TARGET, &rt_clear,
                                               IID_PPV_ARGS(&rt)))) {
        return fail("CreateCommittedResource (render target) failed");
    }
    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{};
    rtv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_hd.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    if (FAILED(device->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(&rtv_heap)))) {
        return fail("CreateDescriptorHeap (RTV) failed");
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(rt.Get(), nullptr, rtv);

    // Vertex buffer (default raw buffer + upload).
    ComPtr<ID3D12Resource> vbuf = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, vtx_bytes,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> vup = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, vtx_bytes,
                                            D3D12_RESOURCE_FLAG_NONE,
                                            D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!vbuf || !vup) return fail("CreateCommittedResource (vertex buffers) failed");
    {
        void* base = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(vup->Map(0, &none, &base)) || !base) return fail("vertex upload Map failed");
        std::memcpy(base, vtx_data, vtx_bytes);
        vup->Unmap(0, nullptr);
    }

    // Sampled texture (default Texture2D<float4> + row-wise upload).
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = tex_w;
    td.Height = tex_h;
    td.DepthOrArraySize = 1;
    td.MipLevels = static_cast<UINT16>(tex_mips);
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> tex;
    if (FAILED(device->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &td,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&tex)))) {
        return fail("CreateCommittedResource (texture) failed");
    }
    // One footprint per mip. `tex_texels` holds every level concatenated, finest first
    // (level L is max(1,tex_w>>L) x max(1,tex_h>>L), 4 floats/texel).
    const UINT nsub = tex_mips;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> tfp(nsub);
    std::vector<UINT> tnum_rows(nsub);
    std::vector<UINT64> trow_bytes(nsub);
    UINT64 tupload_total = 0;
    device->GetCopyableFootprints(&td, 0, nsub, 0, tfp.data(), tnum_rows.data(),
                                  trow_bytes.data(), &tupload_total);
    ComPtr<ID3D12Resource> tex_upload = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
                                                   tupload_total, D3D12_RESOURCE_FLAG_NONE,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!tex_upload) return fail("CreateCommittedResource (texture upload) failed");
    {
        uint8_t* base = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(tex_upload->Map(0, &none, reinterpret_cast<void**>(&base))) || !base) {
            return fail("texture upload Map failed");
        }
        size_t src_texel_off = 0;  // running offset into tex_texels, in floats
        for (UINT m = 0; m < nsub; ++m) {
            const UINT wL = (tex_w >> m) ? (tex_w >> m) : 1u;
            const UINT hL = (tex_h >> m) ? (tex_h >> m) : 1u;
            for (UINT row = 0; row < tnum_rows[m]; ++row) {
                std::memcpy(base + tfp[m].Offset +
                                static_cast<SIZE_T>(row) * tfp[m].Footprint.RowPitch,
                            tex_texels + src_texel_off + static_cast<size_t>(row) * wL * 4,
                            static_cast<size_t>(trow_bytes[m]));
            }
            src_texel_off += static_cast<size_t>(wL) * hL * 4;
        }
        tex_upload->Unmap(0, nullptr);
    }

    // Shared CBV/SRV/UAV heap: slot 0 = vertex raw SRV, slot 1 = texture SRV.
    D3D12_DESCRIPTOR_HEAP_DESC srv_hd{};
    srv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_hd.NumDescriptors = 2;
    srv_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> srv_heap;
    if (FAILED(device->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(&srv_heap)))) {
        return fail("CreateDescriptorHeap (SRV) failed");
    }
    const UINT srv_inc =
        device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE slot0 = srv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE slot1 = slot0;
    slot1.ptr += srv_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC vsrv{};
    vsrv.Format = DXGI_FORMAT_R32_TYPELESS;
    vsrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    vsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    vsrv.Buffer.NumElements = static_cast<UINT>(vtx_bytes / 4);
    vsrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device->CreateShaderResourceView(vbuf.Get(), &vsrv, slot0);
    D3D12_SHADER_RESOURCE_VIEW_DESC tsrv{};
    tsrv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    tsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    tsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    tsrv.Texture2D.MipLevels = tex_mips;
    device->CreateShaderResourceView(tex.Get(), &tsrv, slot1);

    // Sampler heap: one point/clamp sampler at slot 0.
    D3D12_DESCRIPTOR_HEAP_DESC smp_hd{};
    smp_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    smp_hd.NumDescriptors = 1;
    smp_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> smp_heap;
    if (FAILED(device->CreateDescriptorHeap(&smp_hd, IID_PPV_ARGS(&smp_heap)))) {
        return fail("CreateDescriptorHeap (sampler) failed");
    }
    D3D12_SAMPLER_DESC sd{};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    device->CreateSampler(&sd, smp_heap->GetCPUDescriptorHandleForHeapStart());

    // Readback staging for the render target.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0;
    UINT64 row_bytes = 0, rb_total = 0;
    device->GetCopyableFootprints(&rtd, 0, 1, 0, &fp, &num_rows, &row_bytes, &rb_total);
    ComPtr<ID3D12Resource> readback = MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, rb_total,
                                                 D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    if (!readback) return fail("CreateCommittedResource (readback) failed");

    // Command list.
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        return fail("CreateCommandQueue failed");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc)))) {
        return fail("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                         pso.Get(), IID_PPV_ARGS(&cl)))) {
        return fail("CreateCommandList failed");
    }

    // Upload vertex buffer + texture, then transition both to shader-resource.
    cl->CopyResource(vbuf.Get(), vup.Get());
    for (UINT m = 0; m < nsub; ++m) {
        D3D12_TEXTURE_COPY_LOCATION tdst{};
        tdst.pResource = tex.Get();
        tdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        tdst.SubresourceIndex = m;
        D3D12_TEXTURE_COPY_LOCATION tsrc{};
        tsrc.pResource = tex_upload.Get();
        tsrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        tsrc.PlacedFootprint = tfp[m];
        cl->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
    }

    D3D12_RESOURCE_BARRIER to_res[2] = {};
    to_res[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_res[0].Transition.pResource = vbuf.Get();
    to_res[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_res[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;  // VS reads
    to_res[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_res[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_res[1].Transition.pResource = tex.Get();
    to_res[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_res[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;  // PS samples
    to_res[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(2, to_res);

    ID3D12DescriptorHeap* heaps[] = {srv_heap.Get(), smp_heap.Get()};
    cl->SetDescriptorHeaps(2, heaps);
    cl->SetGraphicsRootSignature(root_sig.Get());
    cl->SetPipelineState(pso.Get());
    D3D12_VIEWPORT vp{};
    vp.Width = static_cast<float>(rt_width);
    vp.Height = static_cast<float>(rt_height);
    vp.MaxDepth = 1.0f;
    cl->RSSetViewports(1, &vp);
    D3D12_RECT scissor{0, 0, static_cast<LONG>(rt_width), static_cast<LONG>(rt_height)};
    cl->RSSetScissorRects(1, &scissor);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float clear_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    cl->ClearRenderTargetView(rtv, clear_col, 0, nullptr);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(vtx_count, 1, 0, 0);

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = rt.Get();
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1, &to_copy);

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = readback.Get();
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = rt.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    if (FAILED(cl->Close())) return fail("command list Close failed");

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("CreateFence failed");
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return fail("CreateEvent failed");
    if (FAILED(queue->Signal(fence.Get(), 1))) {
        CloseHandle(ev);
        return fail("queue Signal failed");
    }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    uint8_t* base = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(rb_total)};
    if (FAILED(readback->Map(0, &rr, reinterpret_cast<void**>(&base))) || !base) {
        return fail("readback Map failed");
    }
    const uint8_t* px = base + fp.Offset +
                        static_cast<size_t>(read_y) * fp.Footprint.RowPitch +
                        static_cast<size_t>(read_x) * 16;
    std::memcpy(out_rgba, px, 16);
    D3D12_RANGE nw{0, 0};
    readback->Unmap(0, &nw);

    OBS_INFO("d3d12", "graphics textured draw (bindless) + pixel readback; (%u,%u)="
             "(%.3f,%.3f,%.3f,%.3f)", read_x, read_y,
             out_rgba[0], out_rgba[1], out_rgba[2], out_rgba[3]);
    return true;
}

} // namespace gfx

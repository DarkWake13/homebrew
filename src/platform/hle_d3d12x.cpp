// platform/hle_d3d12x.cpp — Clean-room D3D12.X persistent RTX 3090 backend:
//   - Single persistent ID3D12Device + DIRECT queue + allocator/list + fence
//   - Disk-cached PipelineManager (PSO staleness/warmup + cache hit/miss stats)
//   - RDNA2 ISA -> CFG recovery -> HLSL lift -> DXC -> DXIL -> ID3D12PipelineState
//   - MEM_WRITE_WATCH dirty-page tracking: CopyBufferRegion uploads ONLY dirtied pages
//     from guest XMemAlloc buffers to DEFAULT-heap GPU VRAM buffers
#include "platform/hle_registry.h"
#include "platform/emu_config.h"
#include "platform/hle_hud_shader.h"
#include "platform/hle_input.h"
#include "platform/overlay_ui.h"
#include "platform/perf_monitor.h"
#include "platform/xbsx_abi.h"
#include "graphics/d3d12_device.h"
#include "graphics/pipeline_manager.h"
#include "memory/residency.h"
#include "observability/trace.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_decoder.h"
#include "shaders/rdna2_program.h"
#include "shaders/shader_lifter.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace platform {
namespace {

std::string Narrow(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::string KeepInstructions(const std::string& listing) {
    std::ostringstream out;
    std::istringstream in(listing);
    std::string line;
    while (std::getline(in, line)) {
        for (const char* c : {";", "//"}) {
            const size_t p = line.find(c);
            if (p != std::string::npos) line.erase(p);
        }
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        const size_t b = line.find_last_not_of(" \t\r");
        const std::string t = line.substr(a, b - a + 1);
        if (t.empty() || t[0] == '.' || t.back() == ':') continue;
        if (!std::isalpha(static_cast<unsigned char>(t[0]))) continue;
        const std::string first = t.substr(0, t.find_first_of(" \t"));
        if (first.find('.') != std::string::npos) continue;
        if (first == "s_code_end" || first == "v_illegal") continue;
        out << '\t' << t << '\n';
    }
    return out.str();
}

ComPtr<ID3D12Resource> MakeCommittedBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE heap,
                                           UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                                           D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes ? bytes : 256;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> res;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state,
                                            nullptr, IID_PPV_ARGS(&res)))) {
        return nullptr;
    }
    return res;
}

ComPtr<ID3D12Resource> MakeRenderTargetTex(ID3D12Device* dev, UINT w, UINT h) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    ComPtr<ID3D12Resource> rt;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                            IID_PPV_ARGS(&rt)))) {
        return nullptr;
    }
    return rt;
}

struct CompiledShaderObj {
    uint64_t                     pso_hash = 0;
    uint32_t                     stage = XBSX_STAGE_COMPUTE;
    std::vector<uint8_t>         dxil;
    ComPtr<ID3D12PipelineState>  compute_pso;
};

struct GpuBufferSlot {
    static constexpr size_t kRings = 3;
    memory::AllocId        id = memory::kInvalidAlloc;
    size_t                 bytes = 0;
    bool                   initialized = false;
    D3D12_RESOURCE_STATES  state = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> vram_buf;
    ComPtr<ID3D12Resource> upload_buf;
    ComPtr<ID3D12Resource> upload_ring[kRings];
    ComPtr<ID3D12Resource> readback_buf;
};

struct FrameInFlight {
    ComPtr<ID3D12CommandAllocator> alloc;
    UINT64                         fence_val = 0;
};

struct CachedIndexBuffer {
    uint32_t               count = 0;
    ComPtr<ID3D12Resource> gpu_ib;
    ComPtr<ID3D12Resource> up_ib;
};

static LRESULT CALLBACK XbsxWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static POINT s_last_pt = {-1, -1};
    if (msg == WM_CLOSE) {
        auto* closed = reinterpret_cast<std::atomic<bool>*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (closed) closed->store(true, std::memory_order_release);
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        auto* closed = reinterpret_cast<std::atomic<bool>*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (closed) closed->store(true, std::memory_order_release);
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        const int x = static_cast<short>(LOWORD(lp));
        const int y = static_cast<short>(HIWORD(lp));
        if (s_last_pt.x >= 0 && ((wp & MK_LBUTTON) || (wp & MK_RBUTTON) || GetActiveConfig().mouse_capture)) {
            FeedInputMouseDelta(x - s_last_pt.x, y - s_last_pt.y);
        }
        s_last_pt = {x, y};
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

struct D3D12XsState {
    static constexpr UINT kBackBuffers = 3;

    std::mutex mu;
    bool initialized = false;
    std::string gpu_name;
    bool gpu_upload_supported = false;
    uint32_t hw_dxr_tier = 0;

    ComPtr<IDXGIAdapter3>             adapter3;
    ComPtr<ID3D12Device>              device;
    ComPtr<ID3D12CommandQueue>        queue;
    ComPtr<ID3D12CommandAllocator>    alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence>               fence;
    HANDLE                            fence_event = nullptr;
    UINT64                            fence_val = 0;

    // Shared root signatures & descriptor heaps
    ComPtr<ID3D12RootSignature>       compute_rs;
    ComPtr<ID3D12RootSignature>       gfx_rs;
    ComPtr<ID3D12DescriptorHeap>      srv_uav_heap;  // 14 slots (compute u2..u7, t0..t7)
    ComPtr<ID3D12DescriptorHeap>      gfx_srv_heap;  // 1 slot (graphics bindless VB t0)
    ComPtr<ID3D12DescriptorHeap>      smp_heap;      // 4 samplers
    ComPtr<ID3D12DescriptorHeap>      rtv_heap;      // 1 offscreen RTV slot
    UINT                              srv_inc = 0;
    UINT                              rtv_inc = 0;

    // Reusable auxiliary compute & graphics scratch resources
    ComPtr<ID3D12Resource>            uav_out;
    ComPtr<ID3D12Resource>            rb_out;
    UINT64                            uav_out_bytes = 0;
    ComPtr<ID3D12Resource>            srv_cb;
    ComPtr<ID3D12Resource>            up_cb;
    UINT64                            srv_cb_bytes = 0;

    // Persistent 16x16 float4 RT + readback + VB for offscreen draw verification
    static constexpr UINT kRtW = 16;
    static constexpr UINT kRtH = 16;
    ComPtr<ID3D12Resource>            gfx_rt;
    ComPtr<ID3D12Resource>            gfx_rt_rb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT gfx_fp{};
    UINT64                            gfx_rb_bytes = 0;
    ComPtr<ID3D12Resource>            gfx_vb;
    ComPtr<ID3D12Resource>            gfx_vb_up;
    UINT64                            gfx_vb_bytes = 0;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> gfx_psos;

    // SwapChain + visible window + D32 depth + 3-in-flight frames + GPU timestamps + HUD
    HWND                              hwnd = nullptr;
    std::atomic<bool>                 win_closed{false};
    bool                              sc_ready = false;
    bool                              allow_tearing = false;
    bool                              sc_recording = false;
    UINT                              sc_width = 0;
    UINT                              sc_height = 0;
    UINT                              sc_cur_bb = 0;
    ComPtr<IDXGISwapChain3>           swapchain;
    ComPtr<ID3D12DescriptorHeap>      sc_rtv_heap;
    ComPtr<ID3D12Resource>            sc_rts[kBackBuffers];
    ComPtr<ID3D12DescriptorHeap>      sc_dsv_heap;
    ComPtr<ID3D12Resource>            sc_dsv;
    ComPtr<ID3D12GraphicsCommandList> sc_cmd;
    FrameInFlight                     sc_frames[kBackBuffers]{};
    ComPtr<ID3D12QueryHeap>           ts_heap;
    ComPtr<ID3D12Resource>            ts_rb;
    UINT64                            gpu_ts_freq = 0;
    ComPtr<ID3D12RootSignature>       hud_rs;
    ComPtr<ID3D12PipelineState>       hud_pso;
    ComPtr<ID3D12Resource>            hud_up[kBackBuffers];
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> sc_psos;
    std::unordered_map<const void*, CachedIndexBuffer>        cached_ibs;
    std::chrono::steady_clock::time_point last_present_tp{};
    std::chrono::steady_clock::time_point last_title_tp{};

    std::unique_ptr<gfx::PipelineManager> pm;
    std::unordered_map<void*, GpuBufferSlot> buffers;
    std::vector<std::unique_ptr<CompiledShaderObj>> shaders_owned;

    XbsxGpuStats     stats{};
    XbsxMonitorStats mon_stats{};
    uint64_t         prev_perf_tris = 0;
    uint64_t         prev_perf_comp = 0;

    ~D3D12XsState() {
        Shutdown();
    }

    void WaitForFenceValueLocked(UINT64 target_val) {
        if (!fence || !fence_event || target_val == 0) return;
        if (fence->GetCompletedValue() < target_val) {
            const auto wt0 = std::chrono::steady_clock::now();
            fence->SetEventOnCompletion(target_val, fence_event);
            WaitForSingleObject(fence_event, INFINITE);
            const double wms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - wt0).count();
            perf::RecordWaitGpu(wms);
        }
    }

    void WaitGpuLocked() {
        if (!queue || !fence || !fence_event) return;
        const UINT64 v = ++fence_val;
        if (SUCCEEDED(queue->Signal(fence.Get(), v))) {
            WaitForFenceValueLocked(v);
        }
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lk(mu);
        if (!initialized) return;
        WaitGpuLocked();
        sc_psos.clear();
        cached_ibs.clear();
        hud_pso.Reset();
        hud_rs.Reset();
        for (UINT i = 0; i < kBackBuffers; ++i) {
            hud_up[i].Reset();
            sc_rts[i].Reset();
            sc_frames[i].alloc.Reset();
            sc_frames[i].fence_val = 0;
        }
        ts_rb.Reset();
        ts_heap.Reset();
        sc_cmd.Reset();
        sc_dsv.Reset();
        sc_dsv_heap.Reset();
        sc_rtv_heap.Reset();
        swapchain.Reset();
        if (hwnd) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        sc_ready = false;
        sc_recording = false;

        buffers.clear();
        shaders_owned.clear();
        gfx_psos.clear();
        pm.reset();
        gfx_vb_up.Reset();
        gfx_vb.Reset();
        gfx_rt_rb.Reset();
        gfx_rt.Reset();
        up_cb.Reset();
        srv_cb.Reset();
        rb_out.Reset();
        uav_out.Reset();
        rtv_heap.Reset();
        smp_heap.Reset();
        gfx_srv_heap.Reset();
        srv_uav_heap.Reset();
        gfx_rs.Reset();
        compute_rs.Reset();
        if (fence_event) {
            CloseHandle(fence_event);
            fence_event = nullptr;
        }
        fence.Reset();
        cmd.Reset();
        alloc.Reset();
        queue.Reset();
        device.Reset();
        adapter3.Reset();
        initialized = false;
    }

    bool InitLocked() {
        if (initialized) return true;

        const gfx::DeviceInfo probe = gfx::CreateBestDevice();
        gpu_upload_supported = probe.gpu_upload_heaps;
        memory::SetGpuUploadSupported(gpu_upload_supported);

        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

        ComPtr<IDXGIAdapter1> chosen;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                            D3D_FEATURE_LEVEL_11_0};
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> a;
            if (factory->EnumAdapters1(idx, &a) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            for (D3D_FEATURE_LEVEL fl : levels) {
                if (SUCCEEDED(D3D12CreateDevice(a.Get(), fl, IID_PPV_ARGS(&device)))) {
                    chosen = a;
                    a.As(&adapter3);
                    gpu_name = Narrow(d.Description);
                    break;
                }
            }
            if (device) break;
        }
        if (!device) {
            ComPtr<IDXGIAdapter1> warp;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
                for (D3D_FEATURE_LEVEL fl : levels) {
                    if (SUCCEEDED(D3D12CreateDevice(warp.Get(), fl, IID_PPV_ARGS(&device)))) {
                        gpu_name = "Microsoft Basic Render Driver (WARP)";
                        break;
                    }
                }
            }
        }
        if (!device) return false;

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)))) return false;
        cmd->Close();
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event) return false;

        // Compute root signature matching shaders lifted by shader_lifter.
        {
            D3D12_DESCRIPTOR_RANGE uav_range{};
            uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uav_range.NumDescriptors = 6;
            uav_range.BaseShaderRegister = 2;  // u2..u7

            D3D12_DESCRIPTOR_RANGE srv_range{};
            srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srv_range.NumDescriptors = 8;
            srv_range.BaseShaderRegister = 0;  // t0..t7

            D3D12_DESCRIPTOR_RANGE smp_range{};
            smp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            smp_range.NumDescriptors = 4;
            smp_range.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER params[5]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[0].Descriptor.ShaderRegister = 0;  // u0 out
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].Descriptor.ShaderRegister = 1;  // u1 mem
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].DescriptorTable = {1, &uav_range};
            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[3].DescriptorTable = {1, &srv_range};
            params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[4].DescriptorTable = {1, &smp_range};

            D3D12_ROOT_SIGNATURE_DESC rs{};
            rs.NumParameters = 5;
            rs.pParameters = params;
            ComPtr<ID3DBlob> sig, serr;
            if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &serr))) {
                return false;
            }
            if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                                   IID_PPV_ARGS(&compute_rs)))) {
                return false;
            }
        }

        // Bindless graphics root signature (matches Stage::Vertex/Pixel bindless shaders).
        {
            D3D12_ROOT_SIGNATURE_DESC rs{};
            rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
            ComPtr<ID3DBlob> sig, serr;
            if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &serr))) {
                return false;
            }
            if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                                   IID_PPV_ARGS(&gfx_rs)))) {
                return false;
            }
        }

        // Descriptor heaps: [0..5]=u2..u7 UAV, [6..13]=t0..t7 SRV, [14]=gfx bindless vertex SRV
        srv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rtv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 16;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_uav_heap)))) return false;

            D3D12_CPU_DESCRIPTOR_HANDLE h0 = srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
            for (UINT i = 0; i < 6; ++i) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uvd{};
                uvd.Format = DXGI_FORMAT_R32_TYPELESS;
                uvd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uvd.Buffer.NumElements = 1;
                uvd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
                h.ptr += static_cast<SIZE_T>(i) * srv_inc;
                device->CreateUnorderedAccessView(nullptr, nullptr, &uvd, h);
            }
            for (UINT i = 0; i < 8; ++i) {
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE h = h0;
                h.ptr += static_cast<SIZE_T>(6 + i) * srv_inc;
                device->CreateShaderResourceView(nullptr, &sd, h);
            }

            D3D12_DESCRIPTOR_HEAP_DESC ghd{};
            ghd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ghd.NumDescriptors = 1;
            ghd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(device->CreateDescriptorHeap(&ghd, IID_PPV_ARGS(&gfx_srv_heap)))) return false;
        }
        {
            D3D12_DESCRIPTOR_HEAP_DESC shd{};
            shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            shd.NumDescriptors = 4;
            shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&smp_heap)))) return false;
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
        }
        {
            D3D12_DESCRIPTOR_HEAP_DESC rhd{};
            rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            rhd.NumDescriptors = 1;
            if (FAILED(device->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_heap)))) return false;
            gfx_rt = MakeRenderTargetTex(device.Get(), kRtW, kRtH);
            if (!gfx_rt) return false;
            device->CreateRenderTargetView(gfx_rt.Get(), nullptr, rtv_heap->GetCPUDescriptorHandleForHeapStart());
            D3D12_RESOURCE_DESC rtd = gfx_rt->GetDesc();
            device->GetCopyableFootprints(&rtd, 0, 1, 0, &gfx_fp, nullptr, nullptr, &gfx_rb_bytes);
            gfx_rt_rb = MakeCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, gfx_rb_bytes,
                                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!gfx_rt_rb) return false;
        }

        // PipelineManager with persistent disk cache
        gfx::PipelineConfig pcfg{};
        pcfg.bind_backstop_ms = 5000;
        pcfg.frame_stall_budget_ms = 1000;
        pm = gfx::CreatePipelineManager(pcfg, GetRuntimeConfig().pso_cache_dir);

        std::memset(&stats, 0, sizeof(stats));
        mon_stats = {};
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5)))) {
                hw_dxr_tier = static_cast<uint32_t>(o5.RaytracingTier);
            }
        }
        mon_stats.dxr_tier = GetActiveConfig().rt_enabled ? hw_dxr_tier : 0u;
        mon_stats.swap_width = sc_width;
        mon_stats.swap_height = sc_height;
        stats.gpu_upload_rebar = gpu_upload_supported ? 1u : 0u;
        const size_t n = (gpu_name.size() < sizeof(stats.gpu_name) - 1)
                             ? gpu_name.size()
                             : (sizeof(stats.gpu_name) - 1);
        std::memcpy(stats.gpu_name, gpu_name.data(), n);
        stats.gpu_name[n] = '\0';

        initialized = true;
        OBS_INFO("d3d12_xs", "persistent D3D12.X context ready on %s (rebar_upload=%d)",
                 stats.gpu_name, stats.gpu_upload_rebar);
        return true;
    }

    bool EnsureBufferSlotLocked(void* cpu_ptr, size_t bytes, GpuBufferSlot** out_slot) {
        auto it = buffers.find(cpu_ptr);
        if (it != buffers.end() && it->second.bytes >= bytes) {
            *out_slot = &it->second;
            return true;
        }
        GpuBufferSlot slot{};
        uint64_t off = 0;
        memory::FindByCpuPtr(cpu_ptr, &slot.id, &off);
        const uint64_t alloc_bytes = (slot.id != memory::kInvalidAlloc) ? memory::AllocSize(slot.id) : bytes;
        const size_t final_bytes = (alloc_bytes >= bytes) ? static_cast<size_t>(alloc_bytes) : bytes;
        slot.bytes = (final_bytes + 255ull) & ~255ull;
        slot.state = D3D12_RESOURCE_STATE_COMMON;
        slot.vram_buf = MakeCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slot.bytes,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_COMMON);
        if (!slot.vram_buf) return false;

        auto [ins_it, _] = buffers.insert_or_assign(cpu_ptr, std::move(slot));
        *out_slot = &ins_it->second;
        return true;
    }

    bool EnsureSlotReadbackLocked(GpuBufferSlot* slot) {
        if (slot->readback_buf) return true;
        slot->readback_buf = MakeCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, slot->bytes,
                                                 D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
        return slot->readback_buf != nullptr;
    }

    ID3D12Resource* EnsureSlotUploadRingLocked(GpuBufferSlot* slot, size_t ring_idx) {
        const size_t idx = ring_idx % GpuBufferSlot::kRings;
        if (!slot->upload_ring[idx]) {
            slot->upload_ring[idx] = MakeCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
                                                         slot->bytes, D3D12_RESOURCE_FLAG_NONE,
                                                         D3D12_RESOURCE_STATE_GENERIC_READ);
        }
        return slot->upload_ring[idx].Get();
    }

    bool SyncDirtyRangesToListLocked(ID3D12GraphicsCommandList* target_cmd,
                                     size_t ring_idx,
                                     void* cpu_ptr, size_t total_bytes, GpuBufferSlot* slot,
                                     D3D12_RESOURCE_STATES after_state,
                                     uint64_t* out_uploaded) {
        const auto sync_t0 = std::chrono::steady_clock::now();
        *out_uploaded = 0;
        std::vector<memory::DirtyRange> ranges;
        if (slot->id != memory::kInvalidAlloc) {
            ranges = memory::FlushDirtyRanges(slot->id, /*reset=*/true);
        }
        if (!slot->initialized) {
            ranges.clear();
            ranges.push_back({0, total_bytes});
        } else if (slot->id == memory::kInvalidAlloc && total_bytes > 0) {
            ranges.clear();
            ranges.push_back({0, total_bytes});
        }

        if (ranges.empty()) {
            stats.bytes_skipped_clean += total_bytes;
            if (slot->state != after_state) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {slot->vram_buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                slot->state, after_state};
                target_cmd->ResourceBarrier(1, &b);
                slot->state = after_state;
            }
            const double sync_ms = std::chrono::duration<double, std::milli>(
                                       std::chrono::steady_clock::now() - sync_t0).count();
            perf::RecordPcieSync(sync_ms, 0, total_bytes);
            return true;
        }

        ID3D12Resource* up = EnsureSlotUploadRingLocked(slot, ring_idx);
        if (!up) return false;

        uint8_t* mapped = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(up->Map(0, &none, reinterpret_cast<void**>(&mapped))) || !mapped) {
            return false;
        }
        uint64_t uploaded = 0;
        for (const auto& r : ranges) {
            if (r.offset >= total_bytes) continue;
            const size_t copy_len = (r.offset + r.size <= total_bytes)
                                        ? r.size
                                        : (total_bytes - r.offset);
            std::memcpy(mapped + r.offset,
                        static_cast<const uint8_t*>(cpu_ptr) + r.offset, copy_len);
            uploaded += copy_len;
        }
        up->Unmap(0, nullptr);

        if (slot->state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {slot->vram_buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            slot->state, D3D12_RESOURCE_STATE_COPY_DEST};
            target_cmd->ResourceBarrier(1, &b);
            slot->state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        for (const auto& r : ranges) {
            if (r.offset >= total_bytes) continue;
            const UINT64 copy_len = (r.offset + r.size <= total_bytes)
                                        ? r.size
                                        : (total_bytes - r.offset);
            target_cmd->CopyBufferRegion(slot->vram_buf.Get(), r.offset, up, r.offset, copy_len);
        }
        if (after_state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {slot->vram_buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, after_state};
            target_cmd->ResourceBarrier(1, &b);
            slot->state = after_state;
        }

        slot->initialized = true;
        stats.dirty_flushes++;
        stats.bytes_uploaded += uploaded;
        const uint64_t skipped = (total_bytes > uploaded) ? (total_bytes - uploaded) : 0ull;
        stats.bytes_skipped_clean += skipped;
        *out_uploaded = uploaded;
        const double sync_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - sync_t0).count();
        perf::RecordPcieSync(sync_ms, uploaded, skipped);
        return true;
    }

    bool SyncDirtyRangesLocked(void* cpu_ptr, size_t total_bytes, GpuBufferSlot* slot,
                               uint64_t* out_uploaded) {
        if (FAILED(alloc->Reset()) || FAILED(cmd->Reset(alloc.Get(), nullptr))) return false;
        if (!SyncDirtyRangesToListLocked(cmd.Get(), 0, cpu_ptr, total_bytes, slot,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, out_uploaded)) {
            return false;
        }
        if (FAILED(cmd->Close())) return false;
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        WaitGpuLocked();
        return true;
    }

    bool EnsureSwapFrameOpenLocked() {
        if (!sc_ready || !swapchain) return false;
        if (sc_recording) return true;
        sc_cur_bb = swapchain->GetCurrentBackBufferIndex();
        auto& f = sc_frames[sc_cur_bb];
        WaitForFenceValueLocked(f.fence_val);

        // Collect completed GPU timestamp from this backbuffer's prior frame.
        if (f.fence_val > 0 && ts_rb && gpu_ts_freq > 0) {
            uint64_t* ts = nullptr;
            D3D12_RANGE rr{sc_cur_bb * 16ull, (sc_cur_bb + 1ull) * 16ull};
            if (SUCCEEDED(ts_rb->Map(0, &rr, reinterpret_cast<void**>(&ts))) && ts) {
                const uint64_t t0 = ts[sc_cur_bb * 2u + 0u];
                const uint64_t t1 = ts[sc_cur_bb * 2u + 1u];
                if (t1 > t0) {
                    mon_stats.gpu_pass_ms =
                        1000.0 * static_cast<double>(t1 - t0) / static_cast<double>(gpu_ts_freq);
                }
                D3D12_RANGE nw{0, 0};
                ts_rb->Unmap(0, &nw);
            }
        }

        const HRESULT ahr = f.alloc->Reset();
        const HRESULT chr = SUCCEEDED(ahr) ? sc_cmd->Reset(f.alloc.Get(), nullptr) : ahr;
        if (FAILED(ahr) || FAILED(chr)) {
            OBS_ERROR("d3d12_xs", "EnsureSwapFrameOpenLocked reset failed ahr=0x%08lx chr=0x%08lx removed=0x%08lx",
                      static_cast<unsigned long>(ahr), static_cast<unsigned long>(chr),
                      static_cast<unsigned long>(device->GetDeviceRemovedReason()));
            return false;
        }
        sc_cmd->EndQuery(ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, sc_cur_bb * 2u);
        sc_recording = true;
        return true;
    }
};

D3D12XsState& GetState() {
    static D3D12XsState s;
    return s;
}

// ============================================================================
// Exported clean-room D3D12.X C API
// ============================================================================

HRESULT WINAPI Hle_D3D12XsCreateDevice(const void* params, void** out_dev) {
    (void)params;
    if (!out_dev) return E_POINTER;
    auto& s = GetState();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.InitLocked()) return E_FAIL;
    *out_dev = &s;
    return S_OK;
}

void WINAPI Hle_D3D12XsDestroyDevice(void* dev) {
    if (dev == &GetState()) {
        GetState().Shutdown();
    }
}

void WINAPI Hle_D3D12XsBeginFrame(void* dev) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->pm) s->pm->BeginFrame();
}

HRESULT WINAPI Hle_D3D12XsCompileRdna2Shader(void* dev, const char* asm_text,
                                              uint32_t stage, uint32_t flags,
                                              uint64_t pso_hash, void** out_shader) {
    if (!asm_text || !out_shader) return E_INVALIDARG;
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return E_FAIL;

    const auto pso_t0 = std::chrono::steady_clock::now();
    const auto before = s->pm->Stats();
    std::string asm_copy(asm_text);

    auto cb = [asm_copy, stage, flags](std::vector<uint8_t>* out_dxil, std::string* err) -> bool {
        shaders::Rdna2Program prog;
        if (!shaders::ParseDisassemblyText(KeepInstructions(asm_copy), &prog, err)) {
            return false;
        }
        std::vector<int> widths;
        std::string werr;
        if (shaders::ComputeInstWidths(prog, &widths, &werr)) {
            shaders::ResolveNumericBranchTargets(&prog, widths, &werr);
        }
        shaders::LiftResult lr;
        const char* target = "cs_6_6";
        if (stage == XBSX_STAGE_COMPUTE) {
            if (flags & XBSX_COMPILE_WAVE64) {
                lr = shaders::LiftProgramToHlslWave(prog, 64);
            } else {
                lr = shaders::LiftProgramToHlslWaveNative(prog, 32);
            }
            target = "cs_6_6";
        } else {
            shaders::LiftOptions opts{};
            opts.stage = (stage == XBSX_STAGE_VERTEX) ? shaders::Stage::Vertex
                                                      : shaders::Stage::Pixel;
            opts.bindless = true;
            lr = shaders::LiftProgramToHlsl(prog, opts);
            target = (stage == XBSX_STAGE_VERTEX) ? "vs_6_6" : "ps_6_6";
        }
        if (!lr.ok) {
            if (err) *err = lr.error;
            return false;
        }
        return shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", target, out_dxil, err);
    };

    const gfx::PipelineHandle h = s->pm->RequestAsync(pso_hash, gfx::PipelineKind::Compute, cb);
    const gfx::BindResult br = s->pm->Bind(h);
    std::vector<uint8_t> dxil;
    if ((br != gfx::BindResult::Ready && br != gfx::BindResult::Waited) ||
        !s->pm->GetDxil(h, &dxil) || dxil.empty()) {
        return E_FAIL;
    }
    const auto after = s->pm->Stats();
    if (after.cache_hits > before.cache_hits) ++s->stats.pso_cache_hits;
    if (after.cache_misses > before.cache_misses) ++s->stats.pso_cache_misses;

    auto obj = std::make_unique<CompiledShaderObj>();
    obj->pso_hash = pso_hash;
    obj->stage = stage;
    obj->dxil = std::move(dxil);
    if (stage == XBSX_STAGE_COMPUTE) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s->compute_rs.Get();
        pd.CS.pShaderBytecode = obj->dxil.data();
        pd.CS.BytecodeLength = obj->dxil.size();
        if (FAILED(s->device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&obj->compute_pso)))) {
            return E_FAIL;
        }
    }
    *out_shader = obj.get();
    s->shaders_owned.push_back(std::move(obj));
    const double pso_ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - pso_t0).count();
    perf::RecordPsoCompile(pso_ms);
    return S_OK;
}

uint64_t WINAPI Hle_D3D12XsSyncBuffer(void* dev, void* cpu_ptr, uint64_t total_bytes) {
    if (!cpu_ptr || total_bytes == 0) return 0;
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return 0;
    GpuBufferSlot* slot = nullptr;
    if (!s->EnsureBufferSlotLocked(cpu_ptr, static_cast<size_t>(total_bytes), &slot)) return 0;
    uint64_t uploaded = 0;
    s->SyncDirtyRangesLocked(cpu_ptr, static_cast<size_t>(total_bytes), slot, &uploaded);
    return uploaded;
}

HRESULT WINAPI Hle_D3D12XsDispatchCompute(void* dev, void* shader, void* io_cpu_ptr,
                                          uint64_t io_bytes, const uint32_t* cb_u32,
                                          uint32_t cb_count, uint32_t tg_x, uint32_t flags) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    auto* sh = static_cast<CompiledShaderObj*>(shader);
    if (!sh || !sh->compute_pso || !io_cpu_ptr || io_bytes == 0) return E_INVALIDARG;

    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return E_FAIL;

    GpuBufferSlot* slot = nullptr;
    if (!s->EnsureBufferSlotLocked(io_cpu_ptr, static_cast<size_t>(io_bytes), &slot)) return E_FAIL;

    uint64_t uploaded = 0;
    if (!s->SyncDirtyRangesLocked(io_cpu_ptr, static_cast<size_t>(io_bytes), slot, &uploaded)) {
        return E_FAIL;
    }

    // Ensure uav_out + srv_cb exist
    const UINT gx = (tg_x > 65535u) ? 65535u : (tg_x ? tg_x : 1u);
    const UINT64 need_out = static_cast<UINT64>(gx) * 32ull * sizeof(uint32_t);
    const UINT64 obytes = need_out > 4096ull ? need_out : 4096ull;
    if (!s->uav_out || s->uav_out_bytes < obytes) {
        s->uav_out = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_DEFAULT, obytes,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        s->uav_out_bytes = obytes;
    }
    const UINT cc = cb_count > 0 ? cb_count : 4;
    const UINT64 cbytes = (static_cast<UINT64>(cc) * 4ull + 255ull) & ~255ull;
    if (!s->srv_cb || s->srv_cb_bytes < cbytes) {
        s->srv_cb = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_DEFAULT, cbytes,
                                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        s->up_cb = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_UPLOAD, cbytes,
                                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        s->srv_cb_bytes = cbytes;
    }
    if (!s->uav_out || !s->srv_cb || !s->up_cb) return E_OUTOFMEMORY;

    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(s->up_cb->Map(0, &none, &p)) || !p) return E_FAIL;
        std::memset(p, 0, static_cast<size_t>(cbytes));
        if (cb_u32 && cb_count > 0) {
            std::memcpy(p, cb_u32, static_cast<size_t>(cb_count) * sizeof(uint32_t));
        }
        s->up_cb->Unmap(0, nullptr);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE h_cb = s->srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
    h_cb.ptr += static_cast<SIZE_T>(6) * s->srv_inc;  // t0 at slot 6
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.NumElements = cc;
    sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    s->device->CreateShaderResourceView(s->srv_cb.Get(), &sd, h_cb);

    if (FAILED(s->alloc->Reset()) || FAILED(s->cmd->Reset(s->alloc.Get(), sh->compute_pso.Get()))) {
        return E_FAIL;
    }

    // Copy updated CB + ensure states
    s->cmd->CopyResource(s->srv_cb.Get(), s->up_cb.Get());
    {
        std::vector<D3D12_RESOURCE_BARRIER> bars;
        D3D12_RESOURCE_BARRIER cb_b{};
        cb_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        cb_b.Transition = {s->srv_cb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        bars.push_back(cb_b);
        if (slot->state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            D3D12_RESOURCE_BARRIER mb{};
            mb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            mb.Transition = {slot->vram_buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             slot->state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            bars.push_back(mb);
            slot->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        s->cmd->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
    }

    ID3D12DescriptorHeap* heaps[] = {s->srv_uav_heap.Get(), s->smp_heap.Get()};
    s->cmd->SetDescriptorHeaps(2, heaps);
    s->cmd->SetComputeRootSignature(s->compute_rs.Get());
    s->cmd->SetPipelineState(sh->compute_pso.Get());
    s->cmd->SetComputeRootUnorderedAccessView(0, s->uav_out->GetGPUVirtualAddress());
    s->cmd->SetComputeRootUnorderedAccessView(1, slot->vram_buf->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE gh_uav = s->srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gh_srv = gh_uav;
    gh_srv.ptr += static_cast<SIZE_T>(6) * s->srv_inc;
    s->cmd->SetComputeRootDescriptorTable(2, gh_uav);
    s->cmd->SetComputeRootDescriptorTable(3, gh_srv);
    s->cmd->SetComputeRootDescriptorTable(4, s->smp_heap->GetGPUDescriptorHandleForHeapStart());
    s->cmd->Dispatch(tg_x ? tg_x : 1u, 1, 1);

    // Transition srv_cb back to COPY_DEST for next dispatch; optionally copy mem for readback.
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {s->srv_cb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COPY_DEST};
        s->cmd->ResourceBarrier(1, &b);
    }

    const bool want_rb = (flags & XBSX_DISPATCH_READBACK) != 0;
    if (want_rb) {
        if (!s->EnsureSlotReadbackLocked(slot)) return E_OUTOFMEMORY;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {slot->vram_buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        s->cmd->ResourceBarrier(1, &b);
        slot->state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s->cmd->CopyBufferRegion(slot->readback_buf.Get(), 0, slot->vram_buf.Get(), 0, io_bytes);
    }

    if (FAILED(s->cmd->Close())) return E_FAIL;
    ID3D12CommandList* lists[] = {s->cmd.Get()};
    s->queue->ExecuteCommandLists(1, lists);
    s->WaitGpuLocked();
    ++s->stats.dispatches;

    if (want_rb) {
        void* rb_mapped = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(io_bytes)};
        if (FAILED(slot->readback_buf->Map(0, &rr, &rb_mapped)) || !rb_mapped) return E_FAIL;
        std::memcpy(io_cpu_ptr, rb_mapped, static_cast<size_t>(io_bytes));
        D3D12_RANGE nw{0, 0};
        slot->readback_buf->Unmap(0, &nw);
        // Emulator-owned writeback shouldn't look like a guest dirty write next frame.
        if (slot->id != memory::kInvalidAlloc) {
            (void)memory::FlushDirtyRanges(slot->id, /*reset=*/true);
        }
        ++s->stats.gpu_readbacks;
    }
    return S_OK;
}

HRESULT WINAPI Hle_D3D12XsDrawTriangle(void* dev, void* vs_shader, void* ps_shader,
                                       const float* vertices, uint32_t vtx_bytes,
                                       uint32_t vert_count, float* out_center_rgba4) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    auto* vs = static_cast<CompiledShaderObj*>(vs_shader);
    auto* ps = static_cast<CompiledShaderObj*>(ps_shader);
    if (!vs || !ps || !vertices || vtx_bytes == 0 || vert_count == 0) return E_INVALIDARG;

    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return E_FAIL;

    const uint64_t pso_key = vs->pso_hash ^ (ps->pso_hash * 0x9e3779b97f4a7c15ull);
    ComPtr<ID3D12PipelineState> pso;
    auto pit = s->gfx_psos.find(pso_key);
    if (pit != s->gfx_psos.end()) {
        pso = pit->second;
    } else {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s->gfx_rs.Get();
        pd.VS = {vs->dxil.data(), vs->dxil.size()};
        pd.PS = {ps->dxil.data(), ps->dxil.size()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        pd.SampleDesc.Count = 1;
        if (FAILED(s->device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) {
            return E_FAIL;
        }
        s->gfx_psos[pso_key] = pso;
    }

    const UINT64 vbytes = static_cast<UINT64>(vtx_bytes);
    const UINT64 aligned_vbytes = (vbytes + 255ull) & ~255ull;
    if (!s->gfx_vb || s->gfx_vb_bytes < aligned_vbytes) {
        s->gfx_vb = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_DEFAULT, aligned_vbytes,
                                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        s->gfx_vb_up = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_UPLOAD, aligned_vbytes,
                                           D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        s->gfx_vb_bytes = aligned_vbytes;
    }
    if (!s->gfx_vb || !s->gfx_vb_up) return E_OUTOFMEMORY;

    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(s->gfx_vb_up->Map(0, &none, &p)) || !p) return E_FAIL;
        std::memcpy(p, vertices, static_cast<size_t>(vbytes));
        s->gfx_vb_up->Unmap(0, nullptr);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE slot0 = s->gfx_srv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC vsrv{};
    vsrv.Format = DXGI_FORMAT_R32_TYPELESS;
    vsrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    vsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    vsrv.Buffer.NumElements = static_cast<UINT>(vbytes / 4ull);
    vsrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    s->device->CreateShaderResourceView(s->gfx_vb.Get(), &vsrv, slot0);

    if (FAILED(s->alloc->Reset()) || FAILED(s->cmd->Reset(s->alloc.Get(), pso.Get()))) {
        return E_FAIL;
    }
    s->cmd->CopyBufferRegion(s->gfx_vb.Get(), 0, s->gfx_vb_up.Get(), 0, vbytes);
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {s->gfx_vb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        s->cmd->ResourceBarrier(1, &b);
    }

    ID3D12DescriptorHeap* heaps[] = {s->gfx_srv_heap.Get()};
    s->cmd->SetDescriptorHeaps(1, heaps);
    s->cmd->SetGraphicsRootSignature(s->gfx_rs.Get());
    s->cmd->SetPipelineState(pso.Get());

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = s->rtv_heap->GetCPUDescriptorHandleForHeapStart();
    const float clear[4] = {0.f, 0.f, 0.f, 0.f};
    s->cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    s->cmd->ClearRenderTargetView(rtv, clear, 0, nullptr);
    D3D12_VIEWPORT vp{0.f, 0.f, static_cast<float>(D3D12XsState::kRtW),
                      static_cast<float>(D3D12XsState::kRtH), 0.f, 1.f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(D3D12XsState::kRtW),
                  static_cast<LONG>(D3D12XsState::kRtH)};
    s->cmd->RSSetViewports(1, &vp);
    s->cmd->RSSetScissorRects(1, &sc);
    s->cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s->cmd->DrawInstanced(vert_count, 1, 0, 0);

    // Transition vertex buffer back to COPY_DEST; optionally copy RT for readback
    {
        std::vector<D3D12_RESOURCE_BARRIER> bars;
        D3D12_RESOURCE_BARRIER vb{};
        vb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        vb.Transition = {s->gfx_vb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_COPY_DEST};
        bars.push_back(vb);
        if (out_center_rgba4) {
            D3D12_RESOURCE_BARRIER rtb{};
            rtb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            rtb.Transition = {s->gfx_rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
            bars.push_back(rtb);
        }
        s->cmd->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
    }
    if (out_center_rgba4) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = s->gfx_rt.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = s->gfx_rt_rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = s->gfx_fp;
        s->cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        D3D12_RESOURCE_BARRIER rtb{};
        rtb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rtb.Transition = {s->gfx_rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_RENDER_TARGET};
        s->cmd->ResourceBarrier(1, &rtb);
    }

    if (FAILED(s->cmd->Close())) return E_FAIL;
    ID3D12CommandList* lists[] = {s->cmd.Get()};
    s->queue->ExecuteCommandLists(1, lists);
    s->WaitGpuLocked();
    ++s->stats.draws;

    if (out_center_rgba4) {
        uint8_t* p = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(s->gfx_rb_bytes)};
        if (FAILED(s->gfx_rt_rb->Map(0, &rr, reinterpret_cast<void**>(&p))) || !p) return E_FAIL;
        const UINT cx = D3D12XsState::kRtW / 2;
        const UINT cy = D3D12XsState::kRtH / 2;
        const uint8_t* px = p + s->gfx_fp.Offset +
                            static_cast<size_t>(cy) * s->gfx_fp.Footprint.RowPitch +
                            static_cast<size_t>(cx) * 16;
        std::memcpy(out_center_rgba4, px, 16);
        D3D12_RANGE nw{0, 0};
        s->gfx_rt_rb->Unmap(0, &nw);
        ++s->stats.gpu_readbacks;
    }
    return S_OK;
}

void WINAPI Hle_D3D12XsQueryStats(void* dev, XbsxGpuStats* out_stats) {
    if (!out_stats) return;
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    *out_stats = s->stats;
}

HRESULT WINAPI Hle_D3D12XsCreateSwapChainWindow(void* dev, uint32_t width, uint32_t height,
                                                 const char* title) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return E_FAIL;
    if (s->sc_ready) return S_OK;
    const EmuConfig acfg = GetActiveConfig();
    if (width == 0 || height == 0) {
        width = static_cast<uint32_t>(acfg.width * acfg.render_scale);
        height = static_cast<uint32_t>(acfg.height * acfg.render_scale);
        if (width < 320u) width = 320u;
        if (height < 240u) height = 240u;
    }

    // Create Win32 window comfortably sized within the desktop (or borderless fullscreen).
    HINSTANCE hi = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &XbsxWndProc;
    wc.hInstance = hi;
    wc.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"XbsxEmuViewportClass";
    ::RegisterClassExW(&wc);

    RECT wa{0, 0, 1920, 1080};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int wa_w = wa.right - wa.left;
    const int wa_h = wa.bottom - wa.top;
    int win_x = wa.left, win_y = wa.top;
    int win_w = static_cast<int>(width);
    int win_h = static_cast<int>(height);
    DWORD wstyle = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    if (acfg.fullscreen) {
        wstyle = WS_POPUP | WS_VISIBLE;
        win_x = 0; win_y = 0;
        win_w = ::GetSystemMetrics(SM_CXSCREEN);
        win_h = ::GetSystemMetrics(SM_CYSCREEN);
    } else {
        if (win_w > wa_w - 80 || win_h > wa_h - 80) {
            const double sx = static_cast<double>(wa_w - 80) / static_cast<double>(win_w);
            const double sy = static_cast<double>(wa_h - 80) / static_cast<double>(win_h);
            const double sc = (sx < sy) ? sx : sy;
            win_w = static_cast<int>(win_w * sc);
            win_h = static_cast<int>(win_h * sc);
        }
        RECT wr{0, 0, win_w, win_h};
        ::AdjustWindowRect(&wr, wstyle, FALSE);
        win_w = wr.right - wr.left;
        win_h = wr.bottom - wr.top;
        win_x = wa.left + (wa_w - win_w) / 2;
        win_y = wa.top + (wa_h - win_h) / 2;
    }

    const std::string tstr = title ? title : "XBSX Clean-Room Emulator";
    const int wn = ::MultiByteToWideChar(CP_UTF8, 0, tstr.c_str(), -1, nullptr, 0);
    std::wstring wtitle(static_cast<size_t>(wn > 1 ? wn - 1 : 0), L'\0');
    if (wn > 1) ::MultiByteToWideChar(CP_UTF8, 0, tstr.c_str(), -1, wtitle.data(), wn);

    s->win_closed.store(false, std::memory_order_release);
    s->hwnd = ::CreateWindowExW(
        0, wc.lpszClassName, wtitle.empty() ? L"XBSX Emulator" : wtitle.c_str(),
        wstyle, win_x, win_y, win_w, win_h, nullptr, nullptr, hi, nullptr);
    if (!s->hwnd) return E_FAIL;
    ::SetWindowLongPtrW(s->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&s->win_closed));
    overlay::SetTargetGameWindow(s->hwnd, true);

    ComPtr<IDXGIFactory4> factory4;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4)))) return E_FAIL;
    ComPtr<IDXGIFactory5> factory5;
    BOOL tearing_ok = FALSE;
    if (SUCCEEDED(factory4.As(&factory5))) {
        factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing_ok, sizeof(tearing_ok));
    }
    s->allow_tearing = (tearing_ok != FALSE);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = width;
    sd.Height = height;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = D3D12XsState::kBackBuffers;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = s->allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory4->CreateSwapChainForHwnd(s->queue.Get(), s->hwnd, &sd,
                                                nullptr, nullptr, &sc1))) {
        return E_FAIL;
    }
    factory4->MakeWindowAssociation(s->hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(sc1.As(&s->swapchain))) return E_FAIL;

    // RTVs for 3 swapchain backbuffers
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = D3D12XsState::kBackBuffers;
        if (FAILED(s->device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s->sc_rtv_heap)))) return E_FAIL;
        D3D12_CPU_DESCRIPTOR_HANDLE h = s->sc_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < D3D12XsState::kBackBuffers; ++i) {
            if (FAILED(s->swapchain->GetBuffer(i, IID_PPV_ARGS(&s->sc_rts[i])))) return E_FAIL;
            s->device->CreateRenderTargetView(s->sc_rts[i].Get(), nullptr, h);
            h.ptr += s->rtv_inc;
        }
    }

    // D32_FLOAT Depth buffer + DSV
    {
        D3D12_DESCRIPTOR_HEAP_DESC dhd{};
        dhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dhd.NumDescriptors = 1;
        if (FAILED(s->device->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&s->sc_dsv_heap)))) return E_FAIL;

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dd{};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = width;
        dd.Height = height;
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.SampleDesc.Count = 1;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT;
        cv.DepthStencil.Depth = 1.0f;
        if (FAILED(s->device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                &cv, IID_PPV_ARGS(&s->sc_dsv)))) {
            return E_FAIL;
        }
        s->device->CreateDepthStencilView(s->sc_dsv.Get(), nullptr,
                                          s->sc_dsv_heap->GetCPUDescriptorHandleForHeapStart());
    }

    // Per-frame command allocators + timestamp query heap
    for (UINT i = 0; i < D3D12XsState::kBackBuffers; ++i) {
        if (FAILED(s->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(&s->sc_frames[i].alloc)))) {
            return E_FAIL;
        }
        s->sc_frames[i].fence_val = 0;
        s->hud_up[i] = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4096,
                                           D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!s->hud_up[i]) return E_FAIL;
    }
    if (FAILED(s->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            s->sc_frames[0].alloc.Get(), nullptr,
                                            IID_PPV_ARGS(&s->sc_cmd)))) {
        return E_FAIL;
    }
    s->sc_cmd->Close();

    s->queue->GetTimestampFrequency(&s->gpu_ts_freq);
    {
        D3D12_QUERY_HEAP_DESC qhd{};
        qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhd.Count = D3D12XsState::kBackBuffers * 2u;
        if (FAILED(s->device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&s->ts_heap)))) return E_FAIL;
        s->ts_rb = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_READBACK,
                                       D3D12XsState::kBackBuffers * 16ull,
                                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s->ts_rb) return E_FAIL;
    }

    // Build on-GPU Monitoring HUD Root Signature + Alpha-blended Graphics PSO
    {
        std::vector<uint8_t> hvs, hps;
        std::string herr;
        if (shaders::CompileHlslToDxilViaDxc(kHudVsHlsl, "main", "vs_6_6", &hvs, &herr) &&
            shaders::CompileHlslToDxilViaDxc(kHudPsHlsl, "main", "ps_6_6", &hps, &herr)) {
            D3D12_ROOT_PARAMETER hp[2]{};
            hp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            hp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            hp[0].Constants = {0, 0, 4};  // b0: float4 dims
            hp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            hp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            hp[1].Descriptor = {0, 0};    // t0: ByteAddressBuffer g_hud

            D3D12_ROOT_SIGNATURE_DESC hrs{};
            hrs.NumParameters = 2;
            hrs.pParameters = hp;
            ComPtr<ID3DBlob> sig, serr;
            if (SUCCEEDED(D3D12SerializeRootSignature(&hrs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &serr)) &&
                SUCCEEDED(s->device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                                         IID_PPV_ARGS(&s->hud_rs)))) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
                gpd.pRootSignature = s->hud_rs.Get();
                gpd.VS = {hvs.data(), hvs.size()};
                gpd.PS = {hps.data(), hps.size()};
                gpd.BlendState.RenderTarget[0].BlendEnable = TRUE;
                gpd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
                gpd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                gpd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
                gpd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
                gpd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                gpd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
                gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                gpd.SampleMask = UINT_MAX;
                gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                gpd.NumRenderTargets = 1;
                gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                gpd.SampleDesc.Count = 1;
                s->device->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&s->hud_pso));
            }
        } else {
            OBS_WARN("d3d12_xs", "HUD shader compile failed: %s", herr.c_str());
        }
    }

    s->sc_width = width;
    s->sc_height = height;
    s->mon_stats.swap_width = width;
    s->mon_stats.swap_height = height;
    s->last_present_tp = std::chrono::steady_clock::now();
    s->last_title_tp = s->last_present_tp;
    s->sc_ready = true;
    OBS_INFO("d3d12_xs", "SwapChain window %ux%u ready (tearing=%d hud_pso=%d)",
             width, height, s->allow_tearing ? 1 : 0, s->hud_pso ? 1 : 0);
    return S_OK;
}

int32_t WINAPI Hle_D3D12XsPumpWindowEvents(void* dev) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
        if (msg.message == WM_QUIT) {
            s->win_closed.store(true, std::memory_order_release);
        }
    }
    return s->win_closed.load(std::memory_order_acquire) ? 1 : 0;
}

HRESULT WINAPI Hle_D3D12XsDispatchComputeRange(void* dev, void* shader, void* io_cpu_ptr,
                                               uint64_t io_bytes, const uint32_t* cb_u32,
                                               uint32_t cb_count, uint32_t tg_x,
                                               uint32_t repeat_passes) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    auto* sh = static_cast<CompiledShaderObj*>(shader);
    if (!sh || !sh->compute_pso || !io_cpu_ptr || io_bytes == 0) return E_INVALIDARG;

    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return E_FAIL;

    const bool use_sc = s->sc_ready && s->EnsureSwapFrameOpenLocked();
    ID3D12GraphicsCommandList* target_cmd = use_sc ? s->sc_cmd.Get() : s->cmd.Get();
    const size_t ring_idx = use_sc ? s->sc_cur_bb : 0u;

    GpuBufferSlot* slot = nullptr;
    if (!s->EnsureBufferSlotLocked(io_cpu_ptr, static_cast<size_t>(io_bytes), &slot)) return E_FAIL;

    if (repeat_passes == 0) return S_OK;
    const UINT gx = (tg_x > 65535u) ? 65535u : (tg_x ? tg_x : 1u);
    const UINT64 need_out = static_cast<UINT64>(gx) * 32ull * sizeof(uint32_t);
    const UINT64 obytes = need_out > 4096ull ? need_out : 4096ull;
    if (!s->uav_out || s->uav_out_bytes < obytes) {
        s->uav_out = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_DEFAULT, obytes,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        s->uav_out_bytes = obytes;
    }
    const UINT cc = cb_count > 0 ? cb_count : 4;
    const UINT64 cbytes = (static_cast<UINT64>(cc) * 4ull + 255ull) & ~255ull;
    if (!s->srv_cb || s->srv_cb_bytes < cbytes) {
        s->srv_cb = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_DEFAULT, cbytes,
                                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        s->up_cb = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_UPLOAD, cbytes,
                                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        s->srv_cb_bytes = cbytes;
    }
    if (!s->uav_out || !s->srv_cb || !s->up_cb) return E_OUTOFMEMORY;

    if (!use_sc) {
        if (FAILED(s->alloc->Reset()) || FAILED(target_cmd->Reset(s->alloc.Get(), nullptr))) {
            return E_FAIL;
        }
    }

    uint64_t uploaded = 0;
    if (!s->SyncDirtyRangesToListLocked(target_cmd, ring_idx, io_cpu_ptr,
                                        static_cast<size_t>(io_bytes), slot,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &uploaded)) {
        return E_FAIL;
    }

    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(s->up_cb->Map(0, &none, &p)) || !p) return E_FAIL;
        std::memset(p, 0, static_cast<size_t>(cbytes));
        if (cb_u32 && cb_count > 0) {
            std::memcpy(p, cb_u32, static_cast<size_t>(cb_count) * sizeof(uint32_t));
        }
        s->up_cb->Unmap(0, nullptr);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE h_cb = s->srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
    h_cb.ptr += static_cast<SIZE_T>(6) * s->srv_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.NumElements = cc;
    sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    s->device->CreateShaderResourceView(s->srv_cb.Get(), &sd, h_cb);

    target_cmd->CopyResource(s->srv_cb.Get(), s->up_cb.Get());
    {
        D3D12_RESOURCE_BARRIER cb_b{};
        cb_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        cb_b.Transition = {s->srv_cb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        target_cmd->ResourceBarrier(1, &cb_b);
    }

    ID3D12DescriptorHeap* heaps[] = {s->srv_uav_heap.Get(), s->smp_heap.Get()};
    target_cmd->SetDescriptorHeaps(2, heaps);
    target_cmd->SetComputeRootSignature(s->compute_rs.Get());
    target_cmd->SetPipelineState(sh->compute_pso.Get());
    target_cmd->SetComputeRootUnorderedAccessView(0, s->uav_out->GetGPUVirtualAddress());
    target_cmd->SetComputeRootUnorderedAccessView(1, slot->vram_buf->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE gh_uav = s->srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gh_srv = gh_uav;
    gh_srv.ptr += static_cast<SIZE_T>(6) * s->srv_inc;
    target_cmd->SetComputeRootDescriptorTable(2, gh_uav);
    target_cmd->SetComputeRootDescriptorTable(3, gh_srv);
    target_cmd->SetComputeRootDescriptorTable(4, s->smp_heap->GetGPUDescriptorHandleForHeapStart());

    const uint32_t passes = repeat_passes;
    for (uint32_t p = 0; p < passes; ++p) {
        target_cmd->Dispatch(gx, 1, 1);
        if (p + 1 < passes) {
            D3D12_RESOURCE_BARRIER uavb{};
            uavb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavb.UAV.pResource = slot->vram_buf.Get();
            target_cmd->ResourceBarrier(1, &uavb);
        }
    }

    {
        D3D12_RESOURCE_BARRIER cb_b{};
        cb_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        cb_b.Transition = {s->srv_cb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                           D3D12_RESOURCE_STATE_COPY_DEST};
        target_cmd->ResourceBarrier(1, &cb_b);
    }

    s->stats.dispatches += passes;
    s->mon_stats.compute_threads += static_cast<uint64_t>(gx) * 32ull * passes;

    if (!use_sc) {
        if (FAILED(target_cmd->Close())) return E_FAIL;
        ID3D12CommandList* lists[] = {target_cmd};
        s->queue->ExecuteCommandLists(1, lists);
        s->WaitGpuLocked();
    }
    return S_OK;
}

HRESULT WINAPI Hle_D3D12XsRenderSceneAndPresent(
    void* dev, void* vs_shader, void* ps_shader, void* vtx_cpu_ptr, uint64_t vtx_bytes,
    uint32_t vtx_count, const uint32_t* indices, uint32_t idx_count, uint32_t layers,
    const char* hud_text, const float* hist_ms, uint32_t hist_count, uint32_t flags) {
    (void)vtx_count;
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    auto* vs = static_cast<CompiledShaderObj*>(vs_shader);
    auto* ps = static_cast<CompiledShaderObj*>(ps_shader);
    if (!vs || !ps || !vtx_cpu_ptr || vtx_bytes == 0 || !indices || idx_count == 0) {
        return E_INVALIDARG;
    }

    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked() || !s->sc_ready || !s->EnsureSwapFrameOpenLocked()) return E_FAIL;

    const UINT bb = s->sc_cur_bb;
    ID3D12GraphicsCommandList* cl = s->sc_cmd.Get();

    const uint64_t pso_key = vs->pso_hash ^ (ps->pso_hash * 0x9e3779b97f4a7c15ull);
    ComPtr<ID3D12PipelineState> pso;
    auto pit = s->sc_psos.find(pso_key);
    if (pit != s->sc_psos.end()) {
        pso = pit->second;
    } else {
        const auto pso_t0 = std::chrono::steady_clock::now();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
        gpd.pRootSignature = s->gfx_rs.Get();
        gpd.VS = {vs->dxil.data(), vs->dxil.size()};
        gpd.PS = {ps->dxil.data(), ps->dxil.size()};
        gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.SampleMask = UINT_MAX;
        gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpd.RasterizerState.DepthClipEnable = TRUE;
        gpd.DepthStencilState.DepthEnable = TRUE;
        gpd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        gpd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        gpd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpd.NumRenderTargets = 1;
        gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpd.SampleDesc.Count = 1;
        if (FAILED(s->device->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&pso)))) {
            return E_FAIL;
        }
        s->sc_psos[pso_key] = pso;
        const double pso_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - pso_t0).count();
        perf::RecordPsoCompile(pso_ms);
    }

    GpuBufferSlot* vslot = nullptr;
    if (!s->EnsureBufferSlotLocked(vtx_cpu_ptr, static_cast<size_t>(vtx_bytes), &vslot)) {
        return E_FAIL;
    }
    uint64_t uploaded = 0;
    if (!s->SyncDirtyRangesToListLocked(cl, bb, vtx_cpu_ptr, static_cast<size_t>(vtx_bytes),
                                        vslot, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                        &uploaded)) {
        return E_FAIL;
    }

    // Cache index buffer once
    CachedIndexBuffer* cib = nullptr;
    {
        auto iit = s->cached_ibs.find(indices);
        if (iit != s->cached_ibs.end() && iit->second.count == idx_count) {
            cib = &iit->second;
        } else {
            const UINT64 ib_bytes = (static_cast<UINT64>(idx_count) * 4ull + 255ull) & ~255ull;
            CachedIndexBuffer nb{};
            nb.count = idx_count;
            nb.gpu_ib = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_DEFAULT, ib_bytes,
                                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
            nb.up_ib = MakeCommittedBuffer(s->device.Get(), D3D12_HEAP_TYPE_UPLOAD, ib_bytes,
                                           D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!nb.gpu_ib || !nb.up_ib) return E_OUTOFMEMORY;
            void* p = nullptr;
            D3D12_RANGE none{0, 0};
            if (FAILED(nb.up_ib->Map(0, &none, &p)) || !p) return E_FAIL;
            std::memcpy(p, indices, static_cast<size_t>(idx_count) * 4ull);
            nb.up_ib->Unmap(0, nullptr);
            cl->CopyBufferRegion(nb.gpu_ib.Get(), 0, nb.up_ib.Get(), 0,
                                 static_cast<UINT64>(idx_count) * 4ull);
            D3D12_RESOURCE_BARRIER ib_b{};
            ib_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            ib_b.Transition = {nb.gpu_ib.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER};
            cl->ResourceBarrier(1, &ib_b);
            auto [ins, _] = s->cached_ibs.insert_or_assign(indices, std::move(nb));
            cib = &ins->second;
        }
    }

    // Bindless vertex buffer SRV at slot 0
    D3D12_CPU_DESCRIPTOR_HANDLE slot0 = s->gfx_srv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC vsrv{};
    vsrv.Format = DXGI_FORMAT_R32_TYPELESS;
    vsrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    vsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    vsrv.Buffer.NumElements = static_cast<UINT>(vtx_bytes / 4ull);
    vsrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    s->device->CreateShaderResourceView(vslot->vram_buf.Get(), &vsrv, slot0);

    // Transition backbuffer PRESENT -> RENDER_TARGET
    {
        D3D12_RESOURCE_BARRIER rtb{};
        rtb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rtb.Transition = {s->sc_rts[bb].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        cl->ResourceBarrier(1, &rtb);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = s->sc_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(bb) * s->rtv_inc;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = s->sc_dsv_heap->GetCPUDescriptorHandleForHeapStart();
    const float clear_col[4] = {0.03f, 0.045f, 0.08f, 1.0f};
    cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    cl->ClearRenderTargetView(rtv, clear_col, 0, nullptr);
    cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    D3D12_VIEWPORT vp{0.f, 0.f, static_cast<float>(s->sc_width),
                      static_cast<float>(s->sc_height), 0.f, 1.f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(s->sc_width), static_cast<LONG>(s->sc_height)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);

    ID3D12DescriptorHeap* heaps[] = {s->gfx_srv_heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(s->gfx_rs.Get());
    cl->SetPipelineState(pso.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D12_INDEX_BUFFER_VIEW ibv{};
    ibv.BufferLocation = cib->gpu_ib->GetGPUVirtualAddress();
    ibv.SizeInBytes = idx_count * 4u;
    ibv.Format = DXGI_FORMAT_R32_UINT;
    cl->IASetIndexBuffer(&ibv);

    const uint32_t draw_layers = layers ? layers : 1u;
    for (uint32_t L = 0; L < draw_layers; ++L) {
        cl->DrawIndexedInstanced(idx_count, 1, 0, 0, 0);
        ++s->stats.draws;
    }
    s->mon_stats.triangles_rendered += static_cast<uint64_t>(idx_count / 3u) * draw_layers;

    // Draw HUD overlay onto swapchain RT
    const EmuConfig acfg = GetActiveConfig();
    if (hud_text && s->hud_pso && overlay::IsMonitorVisible() && acfg.stats_hud && !(flags & XBSX_PRESENT_NO_HUD)) {
        uint8_t* hp = nullptr;
        D3D12_RANGE none{0, 0};
        if (SUCCEEDED(s->hud_up[bb]->Map(0, &none, reinterpret_cast<void**>(&hp))) && hp) {
            std::memset(hp, 0, 1280);
            uint32_t* u = reinterpret_cast<uint32_t*>(hp);
            constexpr uint32_t kCols = 88u;
            constexpr uint32_t kWordsPerLine = (kCols + 3u) / 4u;
            uint32_t line_idx = 0;
            char* text_dst = reinterpret_cast<char*>(u + 4);
            std::memset(text_dst, ' ', 8u * kCols);

            const char* cur = hud_text;
            while (*cur && line_idx < 8u) {
                uint32_t col = 0;
                char* row_ptr = text_dst + line_idx * (kWordsPerLine * 4u);
                while (*cur && *cur != '\n') {
                    if (col < kCols) row_ptr[col++] = *cur;
                    ++cur;
                }
                if (*cur == '\n') ++cur;
                ++line_idx;
            }
            const uint32_t hc = (hist_count > 120u) ? 120u : hist_count;
            float max_ms = 8.0f;
            for (uint32_t i = 0; i < hc; ++i) {
                if (hist_ms && hist_ms[i] > max_ms) max_ms = hist_ms[i];
            }
            u[0] = line_idx;
            u[1] = kCols;
            u[2] = hc;
            std::memcpy(&u[3], &max_ms, 4);
            if (hist_ms && hc > 0) {
                std::memcpy(u + 180, hist_ms, static_cast<size_t>(hc) * 4ull);
            }
            s->hud_up[bb]->Unmap(0, nullptr);

            const float dims[4] = {
                static_cast<float>(s->sc_width),
                static_cast<float>(s->sc_height),
                1080.0f,
                static_cast<float>(28 + line_idx * 20 + 84)
            };
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetGraphicsRootSignature(s->hud_rs.Get());
            cl->SetPipelineState(s->hud_pso.Get());
            cl->SetGraphicsRoot32BitConstants(0, 4, dims, 0);
            cl->SetGraphicsRootShaderResourceView(1, s->hud_up[bb]->GetGPUVirtualAddress());
            cl->DrawInstanced(3, 1, 0, 0);
        }
    }

    // Transition backbuffer -> PRESENT + resolve GPU timestamp queries
    {
        D3D12_RESOURCE_BARRIER rtb{};
        rtb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rtb.Transition = {s->sc_rts[bb].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT};
        cl->ResourceBarrier(1, &rtb);
    }
    cl->EndQuery(s->ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bb * 2u + 1u);
    cl->ResolveQueryData(s->ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bb * 2u, 2u,
                         s->ts_rb.Get(), bb * 16ull);

    const HRESULT close_hr = cl->Close();
    if (FAILED(close_hr)) {
        OBS_ERROR("d3d12_xs", "RenderScene: cl->Close() failed hr=0x%08lx removed=0x%08lx",
                  static_cast<unsigned long>(close_hr),
                  static_cast<unsigned long>(s->device->GetDeviceRemovedReason()));
        return E_FAIL;
    }
    ID3D12CommandList* lists[] = {cl};
    s->queue->ExecuteCommandLists(1, lists);
    s->sc_recording = false;

    const bool want_vsync = acfg.vsync || ((flags & XBSX_PRESENT_VSYNC) != 0);
    const UINT pflags = (!want_vsync && s->allow_tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    const auto pres_t0 = std::chrono::steady_clock::now();
    const HRESULT pres_hr = s->swapchain->Present(want_vsync ? 1u : 0u, pflags);
    const double present_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - pres_t0).count();
    if (FAILED(pres_hr)) {
        OBS_ERROR("d3d12_xs", "RenderScene: Present failed hr=0x%08lx removed=0x%08lx",
                  static_cast<unsigned long>(pres_hr),
                  static_cast<unsigned long>(s->device->GetDeviceRemovedReason()));
        return E_FAIL;
    }

    const UINT64 fv = ++s->fence_val;
    s->queue->Signal(s->fence.Get(), fv);
    s->sc_frames[bb].fence_val = fv;

    // Optional high-precision frame-rate cap pacing (avoids Win32 Sleep(1) 15.6 ms quantum).
    if (acfg.fps_cap > 0) {
        const double target_ms = 1000.0 / static_cast<double>(acfg.fps_cap);
        for (;;) {
            const double cur_ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - s->last_present_tp).count();
            if (cur_ms >= target_ms) break;
            if (target_ms - cur_ms > 1.5) ::SwitchToThread();
        }
    }

    // Update live monitoring telemetry
    const auto now = std::chrono::steady_clock::now();
    const double dt_ms = std::chrono::duration<double, std::milli>(now - s->last_present_tp).count();
    s->last_present_tp = now;
    s->mon_stats.frame_ms = dt_ms;
    ++s->mon_stats.present_count;

    if (s->adapter3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
        if (SUCCEEDED(s->adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
            s->mon_stats.vram_used_bytes = vmi.CurrentUsage;
            s->mon_stats.vram_budget_bytes = vmi.Budget;
        }
    }
    QueryHostCpuAndRam(&s->mon_stats.cpu_usage_pct, &s->mon_stats.host_rss_bytes);

    {
        FramePerfSample fps_sample{};
        fps_sample.wall_frame_ms = dt_ms;
        fps_sample.gpu_exec_ms = s->mon_stats.gpu_pass_ms;
        fps_sample.present_ms = present_ms;
        fps_sample.triangles = s->mon_stats.triangles_rendered - s->prev_perf_tris;
        fps_sample.compute_threads = s->mon_stats.compute_threads - s->prev_perf_comp;
        s->prev_perf_tris = s->mon_stats.triangles_rendered;
        s->prev_perf_comp = s->mon_stats.compute_threads;
        fps_sample.vram_used_gb = static_cast<double>(s->mon_stats.vram_used_bytes) /
                                  (1024.0 * 1024.0 * 1024.0);
        fps_sample.cpu_pct = s->mon_stats.cpu_usage_pct;
        fps_sample.rss_mb = s->mon_stats.host_rss_bytes / (1024ull * 1024ull);
        perf::EndFrame(fps_sample);
    }

    if (std::chrono::duration<double>(now - s->last_title_tp).count() >= 0.25 && s->hwnd) {
        s->last_title_tp = now;
        const double fps = (dt_ms > 0.001) ? (1000.0 / dt_ms) : 0.0;
        const double vram_gb = static_cast<double>(s->mon_stats.vram_used_bytes) / (1024.0 * 1024.0 * 1024.0);
        const double bud_gb = static_cast<double>(s->mon_stats.vram_budget_bytes) / (1024.0 * 1024.0 * 1024.0);
        char title_buf[256]{};
        std::snprintf(title_buf, sizeof(title_buf),
                      "XBSX Emulator | %s | %ux%u | %.1f FPS (GPU %.2f ms) | VRAM %.2f/%.2f GB | CPU %.1f%%",
                      s->stats.gpu_name, s->sc_width, s->sc_height, fps,
                      s->mon_stats.gpu_pass_ms, vram_gb, bud_gb, s->mon_stats.cpu_usage_pct);
        const int wn = ::MultiByteToWideChar(CP_UTF8, 0, title_buf, -1, nullptr, 0);
        std::wstring wt(static_cast<size_t>(wn > 1 ? wn - 1 : 0), L'\0');
        if (wn > 1) ::MultiByteToWideChar(CP_UTF8, 0, title_buf, -1, wt.data(), wn);
        ::SetWindowTextW(s->hwnd, wt.c_str());
    }
    return S_OK;
}

void WINAPI Hle_D3D12XsQueryMonitorStats(void* dev, XbsxMonitorStats* out_stats) {
    if (!out_stats) return;
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->adapter3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
        if (SUCCEEDED(s->adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
            s->mon_stats.vram_used_bytes = vmi.CurrentUsage;
            s->mon_stats.vram_budget_bytes = vmi.Budget;
        }
    }
    QueryHostCpuAndRam(&s->mon_stats.cpu_usage_pct, &s->mon_stats.host_rss_bytes);
    s->mon_stats.dxr_tier = GetActiveConfig().rt_enabled ? s->hw_dxr_tier : 0u;
    *out_stats = s->mon_stats;
}

void WINAPI Hle_D3D12XsQuerySettings(void* dev, XbsxRuntimeSettings* out_settings) {
    if (!out_settings) return;
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    s->InitLocked();
    const EmuConfig acfg = GetActiveConfig();
    *out_settings = ToRuntimeSettingsAbi(acfg, acfg.rt_enabled ? s->hw_dxr_tier : 0u);
}

HRESULT WINAPI Hle_D3D12XsCheckRayTracingSupport(void* dev, uint32_t* out_dxr_tier) {
    auto* s = static_cast<D3D12XsState*>(dev ? dev : &GetState());
    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->InitLocked()) return E_FAIL;
    const uint32_t eff = GetActiveConfig().rt_enabled ? s->hw_dxr_tier : 0u;
    if (out_dxr_tier) *out_dxr_tier = eff;
    return S_OK;
}

HRESULT WINAPI Hle_D3D12XboxCreateDevice(IUnknown* adapter, const void* params,
                                         REFIID riid, void** ppv) {
    (void)adapter;
    (void)params;
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    auto& s = GetState();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.InitLocked() || !s.device) return E_FAIL;
    const HRESULT hr = s.device->QueryInterface(riid, ppv);
    OBS_INFO("d3d12_xs", "D3D12XboxCreateDevice -> hr=0x%08lx (%s)",
             static_cast<unsigned long>(hr), s.stats.gpu_name);
    return hr;
}

HRESULT WINAPI Hle_D3D12ConfigureVirtualMemoryX(const void* desc) {
    uint64_t d0 = 0, d1 = 0;
    if (desc && reinterpret_cast<uintptr_t>(desc) > 0x10000ull) {
        __try {
            const auto* q = static_cast<const uint64_t*>(desc);
            d0 = q[0];
            d1 = q[1];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            d0 = reinterpret_cast<uintptr_t>(desc);
        }
    } else {
        d0 = reinterpret_cast<uintptr_t>(desc);
    }
    OBS_INFO("d3d12_xs", "D3D12ConfigureVirtualMemoryX(desc=%p d0=0x%llx d1=0x%llx) -> S_OK",
             desc, static_cast<unsigned long long>(d0), static_cast<unsigned long long>(d1));
    return S_OK;
}

} // namespace

void RegisterD3D12XsShims() {
    RegisterHleExport("d3d12_xs.dll", "D3D12XsCreateDevice", reinterpret_cast<void*>(&Hle_D3D12XsCreateDevice));
    RegisterHleExport("d3d12_xs.dll", "D3D12CreateDeviceX", reinterpret_cast<void*>(&Hle_D3D12XboxCreateDevice));
    RegisterHleExport("d3d12_xs.dll", "D3D12XboxCreateDevice", reinterpret_cast<void*>(&Hle_D3D12XboxCreateDevice));
    RegisterHleExport("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX", reinterpret_cast<void*>(&Hle_D3D12ConfigureVirtualMemoryX));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsDestroyDevice", reinterpret_cast<void*>(&Hle_D3D12XsDestroyDevice));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsBeginFrame", reinterpret_cast<void*>(&Hle_D3D12XsBeginFrame));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsCompileRdna2Shader", reinterpret_cast<void*>(&Hle_D3D12XsCompileRdna2Shader));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsSyncBuffer", reinterpret_cast<void*>(&Hle_D3D12XsSyncBuffer));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsDispatchCompute", reinterpret_cast<void*>(&Hle_D3D12XsDispatchCompute));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsDrawTriangle", reinterpret_cast<void*>(&Hle_D3D12XsDrawTriangle));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsQueryStats", reinterpret_cast<void*>(&Hle_D3D12XsQueryStats));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsCreateSwapChainWindow", reinterpret_cast<void*>(&Hle_D3D12XsCreateSwapChainWindow));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsPumpWindowEvents", reinterpret_cast<void*>(&Hle_D3D12XsPumpWindowEvents));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsDispatchComputeRange", reinterpret_cast<void*>(&Hle_D3D12XsDispatchComputeRange));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsRenderSceneAndPresent", reinterpret_cast<void*>(&Hle_D3D12XsRenderSceneAndPresent));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsQueryMonitorStats", reinterpret_cast<void*>(&Hle_D3D12XsQueryMonitorStats));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsQuerySettings", reinterpret_cast<void*>(&Hle_D3D12XsQuerySettings));
    RegisterHleExport("d3d12_xs.dll", "D3D12XsCheckRayTracingSupport", reinterpret_cast<void*>(&Hle_D3D12XsCheckRayTracingSupport));

    if (HMODULE hd12 = ::LoadLibraryW(L"d3d12.dll")) {
        for (const char* fn : {"D3D12SerializeRootSignature",
                               "D3D12SerializeVersionedRootSignature",
                               "D3D12CreateRootSignatureDeserializer",
                               "D3D12GetInterface"}) {
            if (FARPROC p = ::GetProcAddress(hd12, fn)) {
                RegisterHleExport("d3d12_xs.dll", fn, reinterpret_cast<void*>(p));
            }
        }
    }
}

void ShutdownD3D12Xs() {
    GetState().Shutdown();
}

} // namespace platform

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
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

        OBS_INFO("d3d12_xs", "InitLocked: probing best GPU...");
        const gfx::DeviceInfo probe = gfx::CreateBestDevice();
        gpu_upload_supported = probe.gpu_upload_heaps;
        memory::SetGpuUploadSupported(gpu_upload_supported);
        OBS_INFO("d3d12_xs", "InitLocked: probe done (%s), creating DXGIFactory...", probe.adapter.c_str());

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
        OBS_INFO("d3d12_xs", "InitLocked: D3D12CreateDevice OK (%s)", gpu_name.c_str());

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

struct ComProxy {
    void** vtbl;        // +0x00
    IUnknown* real;     // +0x08
    void** real_vtbl;   // +0x10
    uint32_t max_slots; // +0x18
    const char* iface;  // +0x20
};

std::mutex g_proxy_set_mu;
std::unordered_set<uintptr_t> g_proxy_set;

// Xbox page-pool registry (device slot 74 RegisterPagePoolX / 75 UnregisterPagePoolX).
// Registration locks a pool's physical pages (already mapped by the guest via XMem)
// and returns an opaque handle whose only documented use is unregistration. We don't
// own the pages, so we just remember the pool and hand back a non-null handle; the
// pool base doubles as the handle (valid address, unique, idempotent on re-register).
struct XbPagePool { uint64_t addr; uint64_t pageCount; };
std::mutex g_pagepool_mu;
std::unordered_map<uint64_t /*handle==addr*/, XbPagePool> g_pagepools;
static bool PagePoolRegistered(uint64_t handle) {
    std::lock_guard<std::mutex> lk(g_pagepool_mu);
    return g_pagepools.find(handle) != g_pagepools.end();
}

// --- Placed-resource GPU-VA virtualization (device slot 133 CreatePlacedResourceX1) ---
// The guest assigns each placed resource a GPU virtual address and tracks resources by
// that VA; PC D3D12 assigns its own VAs. We register {guestVA -> resource,size}, return
// the guest VA from GetGPUVirtualAddress (resource vtable slot 11), and translate guest
// VAs back to PC VAs wherever the guest feeds one to the API (buffer views, root CBV/
// SRV/UAV, etc.). Textures carry a guest VA too (returned by GGVA) but are addressed via
// descriptors, so only buffers get a pcVA for range translation.
struct PlacedRes { uint64_t guestVA; uint64_t size; ID3D12Resource* res; uint64_t pcVA; };
std::mutex g_va_mu;
std::map<uint64_t /*guestVA*/, PlacedRes> g_va_map;
std::unordered_map<ID3D12Resource*, uint64_t> g_res_to_guestva;

static void RegisterPlacedResource(uint64_t guestVA, ID3D12Resource* res) {
    if (!res || !guestVA) return;
    uint64_t size = 0x10000, pcVA = 0;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        size = d.Width ? d.Width : 0x10000;
        pcVA = res->GetGPUVirtualAddress();
    } else {
        const uint64_t h = d.Height ? d.Height : 1;
        const uint64_t a = d.DepthOrArraySize ? d.DepthOrArraySize : 1;
        size = d.Width * h * a * 4ull; // rough footprint; textures aren't VA-addressed
        if (!size) size = 0x10000;
    }
    std::lock_guard<std::mutex> lk(g_va_mu);
    g_va_map[guestVA] = PlacedRes{guestVA, size, res, pcVA};
    g_res_to_guestva[res] = guestVA;
}
static uint64_t LookupGuestVa(ID3D12Resource* res) {
    std::lock_guard<std::mutex> lk(g_va_mu);
    const auto it = g_res_to_guestva.find(res);
    return (it != g_res_to_guestva.end()) ? it->second : 0;
}
// guest GPU VA -> PC GPU VA; passthrough if the VA isn't a known placed buffer.
static uint64_t TranslateGuestGpuVa(uint64_t guestVA) {
    if (!guestVA) return 0;
    std::lock_guard<std::mutex> lk(g_va_mu);
    if (g_va_map.empty()) return guestVA;
    auto it = g_va_map.upper_bound(guestVA);
    if (it == g_va_map.begin()) return guestVA;
    --it;
    const PlacedRes& e = it->second;
    if (e.pcVA && guestVA >= e.guestVA && guestVA < e.guestVA + e.size)
        return e.pcVA + (guestVA - e.guestVA);
    return guestVA;
}
// resource vtable slot 11 (ID3D12Resource::GetGPUVirtualAddress): return the guest VA
// for placed resources, else the real PC VA.
D3D12_GPU_VIRTUAL_ADDRESS WINAPI Hle_Resource_GetGPUVirtualAddress(IUnknown* real_res) {
    auto* r = static_cast<ID3D12Resource*>(real_res);
    const uint64_t gva = LookupGuestVa(r);
    return gva ? gva : r->GetGPUVirtualAddress();
}

ComProxy* AsComProxy(uint64_t addr) {
    if (addr < 0x10000ull || (addr & 7u) != 0) return nullptr;
    std::lock_guard<std::mutex> lk(g_proxy_set_mu);
    if (g_proxy_set.find(static_cast<uintptr_t>(addr)) != g_proxy_set.end()) {
        return reinterpret_cast<ComProxy*>(static_cast<uintptr_t>(addr));
    }
    return nullptr;
}

HRESULT WINAPI ComProxyNoopStub(IUnknown* self) {
    (void)self;
    return S_OK;
}

constexpr size_t kMaxDeviceProxySlots = 200;
void* g_device_proxy_vtbl[kMaxDeviceProxySlots]{};

void* WrapComProxy(void* raw_obj, const char* iface_name, uint32_t max_slots);

static bool SafeReadMem(uint64_t addr, void* out, size_t n);
static bool PtrWritable(uint64_t p);

struct DescHeapMeta {
    IUnknown* real_heap = nullptr;
    uint64_t  guest_cpu_base = 0;
    uint64_t  real_cpu_base = 0;
    uint64_t  real_gpu_base = 0;
    uint64_t  span_bytes = 0;
};

std::mutex g_desc_heap_mu;
std::vector<DescHeapMeta> g_desc_heaps;

uint64_t TranslateGuestCpuHandle(uint64_t h) {
    if (h < 0x10000ull) return h;
    std::lock_guard<std::mutex> lk(g_desc_heap_mu);
    for (const auto& m : g_desc_heaps) {
        if (m.guest_cpu_base != 0 && h >= m.guest_cpu_base && h < m.guest_cpu_base + m.span_bytes) {
            return m.real_cpu_base + (h - m.guest_cpu_base);
        }
    }
    return h;
}

// Device slot 61 = CreateSamplerX(const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE).
// dest is already guest->host translated by the dispatcher. Forward to real CreateSampler.
HRESULT WINAPI Hle_Device_CreateSamplerX(IUnknown* real_dev,
                                         const D3D12_SAMPLER_DESC* desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    if (desc) static_cast<ID3D12Device*>(real_dev)->CreateSampler(desc, dest);
    return S_OK;
}

// Device slot 17 = CreateConstantBufferView(pDesc{BufferLocation (GPU VA), SizeInBytes}, dest).
// Consumer-point VA translation: the guest's BufferLocation is a guest GPU VA (what we hand back
// from GetGPUVirtualAddress), so translate it to the real PC VA before the driver records the
// descriptor. Passing an unmapped guest VA to the real driver removes/hangs the device.
void WINAPI Hle_Device_CreateConstantBufferView(IUnknown* real_dev,
                                                const D3D12_CONSTANT_BUFFER_VIEW_DESC* guest_desc,
                                                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    D3D12_CONSTANT_BUFFER_VIEW_DESC d{};
    if (guest_desc && SafeReadMem(reinterpret_cast<uint64_t>(guest_desc), &d, sizeof(d))) {
        const uint64_t gva = d.BufferLocation;
        const uint64_t pva = TranslateGuestGpuVa(gva);
        // If the VA is unknown (translation passed it through unchanged and it isn't already a
        // real VA), bind a null CBV instead of a bogus one — safer than hanging the device.
        if (pva == gva && gva != 0) { dev->CreateConstantBufferView(nullptr, dest); return; }
        d.BufferLocation = pva;
        dev->CreateConstantBufferView(&d, dest);
    } else {
        dev->CreateConstantBufferView(nullptr, dest);
    }
}

HRESULT WINAPI Hle_Device_CreateShaderResourceViewX(IUnknown* real_dev,
                                                   const D3D12_RESOURCE_DESC* res_desc,
                                                   const D3D12_SHADER_RESOURCE_VIEW_DESC* srv_desc,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    (void)res_desc;
    D3D12_CPU_DESCRIPTOR_HANDLE tx{};
    tx.ptr = TranslateGuestCpuHandle(dest.ptr);
    static_cast<ID3D12Device*>(real_dev)->CreateShaderResourceView(nullptr, srv_desc, tx);
    OBS_INFO("d3d12_xs", "CreateShaderResourceViewX(fmt=%d dim=%d dest=0x%llx->0x%llx) -> 0",
             srv_desc ? static_cast<int>(srv_desc->Format) : -1,
             srv_desc ? static_cast<int>(srv_desc->ViewDimension) : -1,
             static_cast<unsigned long long>(dest.ptr),
             static_cast<unsigned long long>(tx.ptr));
    return S_OK;
}

HRESULT WINAPI Hle_Device_CreateDescriptorHeap(IUnknown* real_dev,
                                                const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    D3D12_DESCRIPTOR_HEAP_DESC clean_desc{};
    if (desc) {
        clean_desc = *desc;
        if (clean_desc.NodeMask == 0) clean_desc.NodeMask = 1;
    }
    void* raw = nullptr;
    HRESULT hr = dev->CreateDescriptorHeap(desc ? &clean_desc : nullptr, riid, &raw);
    if (hr == E_INVALIDARG && desc && clean_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (clean_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && clean_desc.NumDescriptors > 1000000u) {
        clean_desc.NumDescriptors = 1000000u;
        hr = dev->CreateDescriptorHeap(&clean_desc, riid, &raw);
        if (hr == E_INVALIDARG) {
            clean_desc.NumDescriptors = 500000u;
            hr = dev->CreateDescriptorHeap(&clean_desc, riid, &raw);
        }
    }
    uint64_t guest_cpu = 0;
    uint64_t real_cpu = 0;
    uint64_t real_gpu = 0;
    uint64_t span = 0;
    if (SUCCEEDED(hr) && raw) {
        auto* dh = static_cast<ID3D12DescriptorHeap*>(raw);
        real_cpu = dh->GetCPUDescriptorHandleForHeapStart().ptr;
        if (clean_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
            real_gpu = dh->GetGPUDescriptorHandleForHeapStart().ptr;
        }
        if (desc) {
            uint64_t q[4]{};
            if (SafeReadMem(reinterpret_cast<uint64_t>(desc), q, sizeof(q))) {
                const UINT orig_num = desc->NumDescriptors;
                const UINT inc = dev->GetDescriptorHandleIncrementSize(clean_desc.Type);
                if (q[2] >= 0x10000ull && q[2] < 0x7FFF00000000ull &&
                    q[3] > 0 && q[3] == static_cast<uint64_t>(orig_num) * inc) {
                    guest_cpu = q[2];
                    span = static_cast<uint64_t>(clean_desc.NumDescriptors) * inc;
                    std::lock_guard<std::mutex> lk(g_desc_heap_mu);
                    g_desc_heaps.push_back(DescHeapMeta{
                        static_cast<IUnknown*>(raw), guest_cpu, real_cpu, real_gpu, span});
                }
            }
        }
        *ppv = WrapComProxy(raw, "ID3D12DescriptorHeap", 11);
    }
    InvokeGuestTlsSyncHook();
    OBS_INFO("d3d12_xs",
             "CreateDescriptorHeap(type=%d num=%u flags=0x%x) -> hr=0x%08lx real_cpu=0x%llx guest_cpu=0x%llx",
             static_cast<int>(clean_desc.Type), clean_desc.NumDescriptors,
             static_cast<unsigned>(clean_desc.Flags), static_cast<unsigned long>(hr),
             static_cast<unsigned long long>(real_cpu),
             static_cast<unsigned long long>(guest_cpu));
    return hr;
}

uint64_t WINAPI Hle_Device_GetAdapterLuid(IUnknown* real_dev) {
    const LUID l = static_cast<ID3D12Device*>(real_dev)->GetAdapterLuid();
    uint64_t u = 0;
    std::memcpy(&u, &l, sizeof(u));
    return u;
}

D3D12_RESOURCE_DESC SanitizeXboxResourceDesc(const D3D12_RESOURCE_DESC& in) {
    D3D12_RESOURCE_DESC out = in;
    if (out.MipLevels == 0 && out.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.MipLevels = 1;
    }
    if (out.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    } else if (static_cast<UINT>(out.Layout) > static_cast<UINT>(D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)) {
        out.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    // Strip Xbox-only extended flags above standard Desktop D3D12 bits; keep core desktop flags
    constexpr UINT kDesktopResourceFlagsMask =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
        D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
        D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
        D3D12_RESOURCE_FLAG_VIDEO_DECODE_REFERENCE_ONLY |
        D3D12_RESOURCE_FLAG_VIDEO_ENCODE_REFERENCE_ONLY;
    out.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<UINT>(out.Flags) & kDesktopResourceFlagsMask);
    if (out.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(out.Flags) & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                             D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
    }
    return out;
}

D3D12_RESOURCE_ALLOCATION_INFO* WINAPI Hle_Device_GetResourceAllocationInfo(
    IUnknown* real_dev, D3D12_RESOURCE_ALLOCATION_INFO* out_info,
    UINT visible_mask, UINT num_descs, const D3D12_RESOURCE_DESC* descs) {
    if (!out_info) return nullptr;
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    D3D12_RESOURCE_ALLOCATION_INFO info{UINT64_MAX, 0};
    if (descs && num_descs > 0 && num_descs <= 64) {
        std::vector<D3D12_RESOURCE_DESC> clean(num_descs);
        for (UINT i = 0; i < num_descs; ++i) {
            clean[i] = SanitizeXboxResourceDesc(descs[i]);
        }
        info = dev->GetResourceAllocationInfo(visible_mask, num_descs, clean.data());
        if (info.SizeInBytes == UINT64_MAX) {
            UINT64 total = 0;
            for (UINT i = 0; i < num_descs; ++i) {
                const auto& d = clean[i];
                const UINT64 w = d.Width ? d.Width : 1;
                const UINT64 h = d.Height ? d.Height : 1;
                const UINT64 z = (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.DepthOrArraySize)
                                     ? d.DepthOrArraySize : 1;
                const UINT64 slices = (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.DepthOrArraySize)
                                          ? d.DepthOrArraySize : 1;
                const UINT64 approx = (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                                          ? w : (w * h * z * slices * 4ull);
                total += (approx + 65535ull) & ~65535ull;
            }
            info.SizeInBytes = total ? total : 65536ull;
            info.Alignment = 65536ull;
        }
        OBS_INFO("d3d12_xs",
                 "GetResourceAllocationInfo(n=%u d0={dim=%d w=%llu h=%u dep=%u mip=%u fmt=%d lay=%d flags=0x%x}) -> size=0x%llx align=0x%llx",
                 num_descs, static_cast<int>(descs[0].Dimension),
                 static_cast<unsigned long long>(descs[0].Width), descs[0].Height,
                 descs[0].DepthOrArraySize, descs[0].MipLevels,
                 static_cast<int>(descs[0].Format), static_cast<int>(descs[0].Layout),
                 static_cast<unsigned>(descs[0].Flags),
                 static_cast<unsigned long long>(info.SizeInBytes),
                 static_cast<unsigned long long>(info.Alignment));
    } else {
        info = dev->GetResourceAllocationInfo(visible_mask, num_descs, descs);
    }
    *out_info = info;
    return out_info;
}

// Device slot 108 = ID3D12Device8::GetResourceAllocationInfo2 (Xbox C-style sret:
// RCX=retbuf, RDX=pDevice, R8=mask, R9=numDescs, [rsp+28]=pDescs1, [rsp+30]=pAllocInfo1).
// After the dispatcher's sret-swap the params land as (real_dev, out_info, mask,
// numDescs, descs, out_info1) — same shape as slot 25 plus the per-resource out-array.
// We size against the host device (correct for the host resources we actually create),
// laying resources out struct-style (each padded to its own alignment, in array order).
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI Hle_Device_GetResourceAllocationInfo2(
    IUnknown* real_dev, D3D12_RESOURCE_ALLOCATION_INFO* out_info,
    UINT visible_mask, UINT num_descs, const D3D12_RESOURCE_DESC* descs,
    D3D12_RESOURCE_ALLOCATION_INFO1* out_info1) {
    if (!out_info) return nullptr;
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    if (out_info1 && !PtrWritable(reinterpret_cast<uint64_t>(out_info1))) out_info1 = nullptr;
    D3D12_RESOURCE_ALLOCATION_INFO agg{0, 0};
    if (descs && num_descs > 0 && num_descs <= 64) {
        UINT64 offset = 0, maxAlign = 0;
        for (UINT i = 0; i < num_descs; ++i) {
            const D3D12_RESOURCE_DESC clean = SanitizeXboxResourceDesc(descs[i]); // reads DESC1 prefix
            D3D12_RESOURCE_ALLOCATION_INFO one = dev->GetResourceAllocationInfo(visible_mask, 1, &clean);
            if (one.SizeInBytes == UINT64_MAX || one.Alignment == 0) {
                const UINT64 w = clean.Width ? clean.Width : 1;
                const UINT64 h = clean.Height ? clean.Height : 1;
                const UINT64 z = (clean.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && clean.DepthOrArraySize)
                                     ? clean.DepthOrArraySize : 1;
                const UINT64 slices = (clean.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && clean.DepthOrArraySize)
                                          ? clean.DepthOrArraySize : 1;
                const UINT64 approx = (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                                          ? w : (w * h * z * slices * 4ull);
                one.SizeInBytes = (approx + 65535ull) & ~65535ull;
                one.Alignment = 65536ull;
            }
            if (one.Alignment > maxAlign) maxAlign = one.Alignment;
            offset = (offset + one.Alignment - 1) & ~(one.Alignment - 1);
            if (out_info1) {
                out_info1[i].Offset = offset;
                out_info1[i].Alignment = one.Alignment;
                out_info1[i].SizeInBytes = one.SizeInBytes;
            }
            offset += one.SizeInBytes;
        }
        agg.Alignment = maxAlign ? maxAlign : 65536ull;
        agg.SizeInBytes = (offset + agg.Alignment - 1) & ~(agg.Alignment - 1);
        OBS_INFO("d3d12_xs",
                 "GetResourceAllocationInfo2(n=%u d0={dim=%d w=%llu h=%u fmt=%d flags=0x%x} out1=%p) -> size=0x%llx align=0x%llx",
                 num_descs, static_cast<int>(descs[0].Dimension),
                 static_cast<unsigned long long>(descs[0].Width), descs[0].Height,
                 static_cast<int>(descs[0].Format), static_cast<unsigned>(descs[0].Flags),
                 static_cast<void*>(out_info1),
                 static_cast<unsigned long long>(agg.SizeInBytes),
                 static_cast<unsigned long long>(agg.Alignment));
    } else {
        agg = dev->GetResourceAllocationInfo(visible_mask, num_descs, descs);
    }
    *out_info = agg;
    return out_info;
}

uint64_t WINAPI Hle_DescHeap_GetCpuStart(IUnknown* real_heap) {
    {
        std::lock_guard<std::mutex> lk(g_desc_heap_mu);
        for (const auto& m : g_desc_heaps) {
            if (m.real_heap == real_heap && m.guest_cpu_base != 0) {
                return m.guest_cpu_base;
            }
        }
    }
    return static_cast<ID3D12DescriptorHeap*>(real_heap)->GetCPUDescriptorHandleForHeapStart().ptr;
}

uint64_t WINAPI Hle_DescHeap_GetGpuStart(IUnknown* real_heap) {
    return static_cast<ID3D12DescriptorHeap*>(real_heap)->GetGPUDescriptorHandleForHeapStart().ptr;
}

void WINAPI Hle_Device_CopyDescriptors(IUnknown* real_dev,
                                         UINT num_dest_ranges,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* dest_starts,
                                         const UINT* dest_sizes,
                                         UINT num_src_ranges,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* src_starts,
                                         const UINT* src_sizes,
                                         D3D12_DESCRIPTOR_HEAP_TYPE type) {
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> dst_tx(num_dest_ranges);
    for (UINT i = 0; i < num_dest_ranges; ++i) {
        dst_tx[i].ptr = TranslateGuestCpuHandle(dest_starts[i].ptr);
    }
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> src_tx(num_src_ranges);
    for (UINT i = 0; i < num_src_ranges; ++i) {
        src_tx[i].ptr = TranslateGuestCpuHandle(src_starts[i].ptr);
    }
    static_cast<ID3D12Device*>(real_dev)->CopyDescriptors(
        num_dest_ranges, num_dest_ranges ? dst_tx.data() : nullptr, dest_sizes,
        num_src_ranges, num_src_ranges ? src_tx.data() : nullptr, src_sizes, type);
}

void WINAPI Hle_CmdList_OMSetRenderTargets(IUnknown* real_list, UINT num_rtv,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                           BOOL rts_single_handle,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_tx[16]{};
    const UINT cnt = (num_rtv <= 16) ? num_rtv : 16;
    if (rtvs && cnt > 0) {
        const UINT n_read = rts_single_handle ? 1u : cnt;
        for (UINT i = 0; i < n_read; ++i) {
            rtv_tx[i].ptr = TranslateGuestCpuHandle(rtvs[i].ptr);
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_tx{};
    if (dsv) dsv_tx.ptr = TranslateGuestCpuHandle(dsv->ptr);
    static_cast<ID3D12GraphicsCommandList*>(real_list)->OMSetRenderTargets(
        cnt, (rtvs && cnt > 0) ? rtv_tx : nullptr, rts_single_handle, dsv ? &dsv_tx : nullptr);
}

void WINAPI Hle_CmdList_SetDescriptorHeaps(IUnknown* real_list, UINT num_heaps,
                                           ID3D12DescriptorHeap* const* heaps) {
    ID3D12DescriptorHeap* unwrapped[16]{};
    const UINT count = (num_heaps <= 16) ? num_heaps : 16;
    for (UINT i = 0; i < count; ++i) {
        ID3D12DescriptorHeap* h = heaps ? heaps[i] : nullptr;
        if (ComProxy* px = AsComProxy(reinterpret_cast<uintptr_t>(h))) {
            h = reinterpret_cast<ID3D12DescriptorHeap*>(px->real);
        }
        unwrapped[i] = h;
    }
    static_cast<ID3D12GraphicsCommandList*>(real_list)->SetDescriptorHeaps(count, unwrapped);
}

// Xbox ID3D12GraphicsCommandList slot 139 = ResetX(pAllocator, pInitialState /*opt*/, Flags).
// We must actually reset the underlying PC command list, else subsequent recording calls we
// forward run against a mis-stated (still-closed) list. Pass null initial state (valid for
// Reset) to avoid our dummy-PSO standins; the guest sets the real PSO later via SetPipelineState.
HRESULT WINAPI Hle_CmdList_ResetX(IUnknown* real_list, ID3D12CommandAllocator* alloc,
                                  ID3D12PipelineState* /*pso*/, uint64_t /*flags*/) {
    if (ComProxy* apx = AsComProxy(reinterpret_cast<uintptr_t>(alloc)))
        alloc = reinterpret_cast<ID3D12CommandAllocator*>(apx->real);
    HRESULT hr = static_cast<ID3D12GraphicsCommandList*>(real_list)->Reset(alloc, nullptr);
    if (FAILED(hr))
        OBS_WARN("d3d12_xs", "CmdList ResetX -> hr=0x%08lx (alloc=%p)",
                 static_cast<unsigned long>(hr), static_cast<void*>(alloc));
    return hr;
}

HRESULT WINAPI Hle_Device_SetFrameIntervalX(IUnknown* real_dev, void* pOutput, UINT frame_interval_us,
                                             UINT period, UINT flags) {
    (void)real_dev;
    OBS_INFO("d3d12_xs", "SetFrameIntervalX(out=%p, interval_us=%u, period=%u, flags=0x%x) -> S_OK",
             pOutput, frame_interval_us, period, flags);
    return S_OK;
}

HRESULT WINAPI Hle_Device_ScheduleFrameEventX(IUnknown* real_dev, UINT event_origin, UINT64 offset,
                                                HANDLE hEvent, UINT flags) {
    (void)real_dev;
    if (hEvent && hEvent != INVALID_HANDLE_VALUE) {
        ::SetEvent(hEvent);
    }
    OBS_INFO("d3d12_xs", "ScheduleFrameEventX(origin=%u, offset=%llu, hEvent=%p, flags=0x%x) -> S_OK",
             event_origin, static_cast<unsigned long long>(offset), hEvent, flags);
    return S_OK;
}

HRESULT WINAPI Hle_Device_WaitFrameEventX(IUnknown* real_dev, UINT event_origin, UINT64 offset,
                                            UINT timeout_ms, void* out_token) {
    (void)real_dev;
    (void)event_origin;
    (void)offset;
    (void)timeout_ms;
    if (out_token) std::memset(out_token, 0, 8);
    return S_OK;
}

class HleDxgiDevice final : public IDXGIDevice {
public:
    explicit HleDxgiDevice(IUnknown* dev) : dev_(dev) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDevice)) {
            *ppv = static_cast<IDXGIDevice*>(this);
            AddRef();
            return S_OK;
        }
        return dev_ ? dev_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT sz, const void* d) override {
        (void)n; (void)sz; (void)d; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override {
        (void)n; (void)u; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* sz, void* d) override {
        (void)n; (void)sz; (void)d; return DXGI_ERROR_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override {
        IDXGIAdapter* ad = nullptr;
        if (FAILED(GetAdapter(&ad)) || !ad) return E_FAIL;
        const HRESULT hr = ad->GetParent(riid, ppParent);
        ad->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter** pAdapter) override {
        if (!pAdapter) return E_POINTER;
        auto& s = GetState();
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.adapter3) return E_FAIL;
        return s.adapter3.CopyTo(pAdapter);
    }
    HRESULT STDMETHODCALLTYPE CreateSurface(const DXGI_SURFACE_DESC*, UINT, DXGI_USAGE,
                                            const DXGI_SHARED_RESOURCE*, IDXGISurface**) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE QueryResourceResidency(IUnknown* const*, DXGI_RESIDENCY* r, UINT n) override {
        for (UINT i = 0; i < n; ++i) r[i] = DXGI_RESIDENCY_FULLY_RESIDENT;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT p) override { priority_ = p; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* p) override {
        if (!p) return E_POINTER; *p = priority_; return S_OK;
    }
private:
    std::atomic<ULONG> ref_{1};
    ComPtr<IUnknown> dev_;
    INT priority_ = 0;
};

HRESULT WINAPI Hle_Device_QueryInterface(IUnknown* real_dev, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == __uuidof(IDXGIDevice)) {
        *ppv = static_cast<IDXGIDevice*>(new HleDxgiDevice(real_dev));
        OBS_INFO("d3d12_xs", "ID3D12Device::QueryInterface(IID_IDXGIDevice) -> S_OK (%p)", *ppv);
        return S_OK;
    }
    void* raw = nullptr;
    const HRESULT hr = real_dev->QueryInterface(riid, &raw);
    OBS_INFO("d3d12_xs", "ID3D12Device::QueryInterface({%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}) -> hr=0x%08lx",
             static_cast<unsigned long>(riid.Data1), riid.Data2, riid.Data3,
             riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3],
             riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7],
             static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr) && raw) {
        *ppv = WrapComProxy(raw, "ID3D12Device", 44);
    }
    InvokeGuestTlsSyncHook();
    return hr;
}
HRESULT WINAPI Hle_Device_CreateCommandListX(IUnknown* real_dev, const void* desc_or_node,
                                             ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso,
                                             REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (reinterpret_cast<uintptr_t>(desc_or_node) > 0x10000ull) {
        const auto* w = static_cast<const uint32_t*>(desc_or_node);
        if (w[0] <= 3) type = static_cast<D3D12_COMMAND_LIST_TYPE>(w[0]);
    }
    if (ComProxy* apx = AsComProxy(reinterpret_cast<uintptr_t>(alloc))) {
        alloc = reinterpret_cast<ID3D12CommandAllocator*>(apx->real);
    }
    if (ComProxy* ppx = AsComProxy(reinterpret_cast<uintptr_t>(pso))) {
        pso = reinterpret_cast<ID3D12PipelineState*>(ppx->real);
    }
    void* raw = nullptr;
    HRESULT hr = dev->CreateCommandList(0, type, alloc, pso, riid, &raw);
    if (hr == E_NOINTERFACE) {
        hr = dev->CreateCommandList(0, type, alloc, pso, __uuidof(ID3D12GraphicsCommandList6), &raw);
    }
    if (FAILED(hr)) {
        hr = dev->CreateCommandList(0, type, alloc, pso, __uuidof(ID3D12GraphicsCommandList), &raw);
    }
    if (SUCCEEDED(hr) && raw) {
        *ppv = WrapComProxy(raw, "ID3D12GraphicsCommandList", 60);
    }
    InvokeGuestTlsSyncHook();
    if (FAILED(hr)) {
        OBS_WARN("d3d12_xs", "CreateCommandListX(type=%d alloc=%p) -> hr=0x%08lx",
                 static_cast<int>(type), static_cast<void*>(alloc), static_cast<unsigned long>(hr));
    }
    return hr;
}

class HleDummyPipelineState final : public ID3D12PipelineState {
public:
    explicit HleDummyPipelineState(IUnknown* dev) : dev_(dev) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) ||
            riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12PipelineState)) {
            *ppv = static_cast<ID3D12PipelineState*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return DXGI_ERROR_NOT_FOUND; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppv) override {
        return dev_ ? dev_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** ppBlob) override {
        if (ppBlob) *ppBlob = nullptr;
        return E_NOTIMPL;
    }
private:
    std::atomic<ULONG> ref_{1};
    IUnknown* dev_ = nullptr;
};

HRESULT WINAPI Hle_Device_CreatePipelineStateX(IUnknown* real_dev,
                                               const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                               uint64_t a2, uint64_t a3,
                                               REFIID riid, void** ppv) {
    (void)a2;
    (void)a3;
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    D3D12_COMPUTE_PIPELINE_STATE_DESC clean{};
    uint32_t magic[4]{};
    if (desc) {
        clean = *desc;
        if (ComProxy* rpx = AsComProxy(reinterpret_cast<uintptr_t>(clean.pRootSignature))) {
            clean.pRootSignature = reinterpret_cast<ID3D12RootSignature*>(rpx->real);
        }
        if (clean.CS.pShaderBytecode && clean.CS.BytecodeLength >= 4) {
            (void)SafeReadMem(reinterpret_cast<uint64_t>(clean.CS.pShaderBytecode), magic,
                              std::min<size_t>(sizeof(magic), clean.CS.BytecodeLength));
        }
    }
    HRESULT hr = dev->CreateComputePipelineState(&clean, riid, ppv);
    if (FAILED(hr)) {
        *ppv = static_cast<ID3D12PipelineState*>(new HleDummyPipelineState(real_dev));
        OBS_WARN("d3d12_xs",
                 "CreatePipelineStateX(rs=%p len=0x%llx magic=[%08x %08x %08x %08x]) -> real hr=0x%08lx, returning dummy PSO %p",
                 static_cast<void*>(clean.pRootSignature),
                 static_cast<unsigned long long>(clean.CS.BytecodeLength),
                 magic[0], magic[1], magic[2], magic[3],
                 static_cast<unsigned long>(hr), *ppv);
        hr = S_OK;
    } else {
        OBS_INFO("d3d12_xs",
                 "CreatePipelineStateX(rs=%p len=0x%llx magic=[%08x %08x]) -> S_OK pso=%p",
                 static_cast<void*>(clean.pRootSignature),
                 static_cast<unsigned long long>(clean.CS.BytecodeLength),
                 magic[0], magic[1], *ppv);
    }
    InvokeGuestTlsSyncHook();
    return hr;
}

HRESULT WINAPI Hle_Device_CreateCommandQueueX(IUnknown* real_dev, const D3D12_COMMAND_QUEUE_DESC* desc,
                                              REFIID riid, void** ppv) {
    auto* dev = static_cast<ID3D12Device*>(real_dev);
    D3D12_COMMAND_QUEUE_DESC clean_desc{};
    if (desc) {
        clean_desc = *desc;
        if (clean_desc.NodeMask == 0) clean_desc.NodeMask = 1;
        // Map any Xbox-specific queue types/flags safely if outside desktop enum range
        if (clean_desc.Type > D3D12_COMMAND_LIST_TYPE_COPY && clean_desc.Type != D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE) {
            clean_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        }
        clean_desc.Flags &= D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    }
    const HRESULT hr = dev->CreateCommandQueue(&clean_desc, riid, ppv);
    InvokeGuestTlsSyncHook();
    OBS_INFO("d3d12_xs", "CreateCommandQueueX(type=%d pri=%d flags=0x%x node=0x%x) -> hr=0x%08lx ppv=%p",
             static_cast<int>(clean_desc.Type), static_cast<int>(clean_desc.Priority),
             static_cast<unsigned>(clean_desc.Flags), static_cast<unsigned>(clean_desc.NodeMask),
             static_cast<unsigned long>(hr), ppv ? *ppv : nullptr);
    return hr;
}

HRESULT WINAPI Hle_Device_CreateCommandQueue(IUnknown* real_dev, const D3D12_COMMAND_QUEUE_DESC* desc,
                                             REFIID riid, void** ppv) {
    const HRESULT hr = static_cast<ID3D12Device*>(real_dev)->CreateCommandQueue(desc, riid, ppv);
    InvokeGuestTlsSyncHook();
    return hr;
}

HRESULT WINAPI Hle_Device_CreateFence(IUnknown* real_dev, UINT64 initial_value,
                                      D3D12_FENCE_FLAGS flags, REFIID riid, void** ppv) {
    const HRESULT hr = static_cast<ID3D12Device*>(real_dev)->CreateFence(initial_value, flags, riid, ppv);
    InvokeGuestTlsSyncHook();
    return hr;
}

static bool SafeReadMem(uint64_t addr, void* out, size_t n) {
    if (addr < 0x10000ull) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(addr), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint64_t SanitizeComResourceArg(uint64_t ptr, const char* tag) {
    if (ptr == 0) return 0;
    if (ComProxy* px = AsComProxy(ptr)) {
        return reinterpret_cast<uintptr_t>(px->real);
    }
    if (ptr < 0x10000ull || (ptr & 7u) != 0) {
        // DIAG (classify-only, no behavior change): is this a tagged proxy pointer
        // (aligned proxy with low bits set), and what memory region does it live in?
        uint64_t masked = ptr & ~7ull;
        bool masked_is_proxy = (AsComProxy(masked) != nullptr);
        MEMORY_BASIC_INFORMATION dmbi{};
        uintptr_t alloc_base = 0; unsigned long rstate = 0, rtype = 0, rprot = 0;
        if (::VirtualQuery(reinterpret_cast<const void*>(ptr), &dmbi, sizeof(dmbi)) != 0) {
            alloc_base = reinterpret_cast<uintptr_t>(dmbi.AllocationBase);
            rstate = dmbi.State; rtype = dmbi.Type; rprot = dmbi.Protect;
        }
        char modname[MAX_PATH] = {0};
        if (alloc_base) {
            ::GetModuleFileNameA(reinterpret_cast<HMODULE>(alloc_base), modname, MAX_PATH);
        }
        // DIAG: dump bytes at the pointer. If it's a string literal in .rdata,
        // this reveals it as readable text (confirms a misread-struct / iface-field leak).
        char content[49] = {0};
        unsigned char raw[48] = {0};
        if (SafeReadMem(ptr, raw, sizeof(raw))) {
            for (int i = 0; i < 48; ++i)
                content[i] = (raw[i] >= 0x20 && raw[i] < 0x7f) ? static_cast<char>(raw[i]) : '.';
        }
        OBS_WARN("d3d12_xs",
                 "%s: non-aligned/low pResource=0x%llx (masked=0x%llx masked_is_proxy=%d "
                 "region{alloc_base=0x%llx off=0x%llx state=0x%lx type=0x%lx prot=0x%lx mod='%s'} content='%s') -> clamping to nullptr",
                 tag, static_cast<unsigned long long>(ptr),
                 static_cast<unsigned long long>(masked), masked_is_proxy ? 1 : 0,
                 static_cast<unsigned long long>(alloc_base),
                 static_cast<unsigned long long>(ptr - alloc_base), rstate, rtype, rprot,
                 modname[0] ? modname : "(guest-mapped/unknown)", content);
        return 0;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<const void*>(ptr), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT || mbi.Type == MEM_IMAGE ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        OBS_WARN("d3d12_xs", "%s: invalid/image pResource=0x%llx (type=0x%lx prot=0x%lx) -> clamping to nullptr",
                 tag, static_cast<unsigned long long>(ptr),
                 static_cast<unsigned long>(mbi.Type), static_cast<unsigned long>(mbi.Protect));
        return 0;
    }
    uint64_t vtbl = 0;
    uint64_t fn0 = 0;
    if (!SafeReadMem(ptr, &vtbl, sizeof(vtbl)) || vtbl < 0x10000ull ||
        !SafeReadMem(vtbl, &fn0, sizeof(fn0)) || fn0 < 0x10000ull) {
        OBS_WARN("d3d12_xs", "%s: non-COM pResource=0x%llx (vtbl=0x%llx) -> clamping to nullptr",
                 tag, static_cast<unsigned long long>(ptr), static_cast<unsigned long long>(vtbl));
        return 0;
    }
    return ptr;
}

// ---- live self-image pointer tripwire (diagnostic only) ---------------------
// Catches the moment a pointer into *our own* loader image (xbsx_run.exe) shows
// up in guest-visible memory crossing the COM boundary, with a backtrace into
// our code so we can see which HLE call emitted it.
static uintptr_t SelfModuleBase() {
    static uintptr_t base = reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));
    return base;
}
static bool PtrInSelfImage(uint64_t p) {
    if (p < 0x10000ull) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<const void*>(p), &mbi, sizeof(mbi)) == 0) return false;
    return reinterpret_cast<uintptr_t>(mbi.AllocationBase) == SelfModuleBase() &&
           mbi.Type == MEM_IMAGE;
}
static int g_selfptr_hits = 0;
static void LogSelfBacktrace(const char* where, uint32_t slot, uint64_t found,
                             uint64_t src_addr, int src_index) {
    void* frames[24]{};
    USHORT n = ::RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    char bt[600]; size_t o = 0; bt[0] = 0;
    const uintptr_t base = SelfModuleBase();
    for (USHORT i = 0; i < n && o + 28 < sizeof(bt); ++i) {
        uintptr_t fa = reinterpret_cast<uintptr_t>(frames[i]);
        MEMORY_BASIC_INFORMATION fm{};
        bool self = (::VirtualQuery(frames[i], &fm, sizeof(fm)) != 0 &&
                     reinterpret_cast<uintptr_t>(fm.AllocationBase) == base);
        int w = std::snprintf(bt + o, sizeof(bt) - o, self ? "self+0x%llx " : "0x%llx ",
                              self ? (unsigned long long)(fa - base) : (unsigned long long)fa);
        if (w > 0) o += static_cast<size_t>(w);
    }
    OBS_WARN("d3d12_xs",
             "SELFPTR TRIPWIRE: %s slot=%u found=0x%llx at qword[%d] of buf=0x%llx bt: %s",
             where, slot, static_cast<unsigned long long>(found),
             src_index, static_cast<unsigned long long>(src_addr), bt);
}
static void ScanGuestBufForSelfPtr(uint64_t addr, int qwords, const char* where, uint32_t slot) {
    if (g_selfptr_hits >= 24) return;
    if (addr < 0x10000ull || addr >= 0x7ff000000000ull) return; // skip null & our own image range
    for (int i = 0; i < qwords; ++i) {
        uint64_t v = 0;
        if (!SafeReadMem(addr + static_cast<uint64_t>(i) * 8, &v, sizeof(v))) break;
        if (PtrInSelfImage(v)) {
            ++g_selfptr_hits;
            LogSelfBacktrace(where, slot, v, addr, i);
            if (g_selfptr_hits >= 24) break;
        }
    }
}
// deferred readback: remember last device call's buffers, re-scan them next call
// (after the real method has written its out-params).
static uint64_t g_prev_bufs[8]{}; static uint32_t g_prev_slot = 0; static bool g_have_prev = false;

// ---- Xbox resource-creation standins (device slots 127/133) -----------------
static bool PtrWritable(uint64_t p) {
    if (p < 0x10000ull) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<const void*>(p), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD base = mbi.Protect & 0xffu;
    const bool writable = (base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
                           base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY);
    return writable && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
}
static bool IsResourceIID(const IID& g) {
    if (IsEqualGUID(g, __uuidof(ID3D12Resource))) return true;
#ifdef __ID3D12Resource1_INTERFACE_DEFINED__
    if (IsEqualGUID(g, __uuidof(ID3D12Resource1))) return true;
#endif
#ifdef __ID3D12Resource2_INTERFACE_DEFINED__
    if (IsEqualGUID(g, __uuidof(ID3D12Resource2))) return true;
#endif
    return false;
}
// Create a plain committed resource to stand in for an Xbox resource-create.
// Writes the REAL ID3D12Resource* into *ppv (SanitizeComResourceArg accepts it).
static HRESULT CreateResourceStandin(uint64_t real_dev, uint64_t heap_props_ptr,
                                     uint64_t desc_ptr, uint64_t clear_ptr,
                                     const IID& riid, void** ppv,
                                     const char* tag, uint64_t extra) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    D3D12_RESOURCE_DESC desc{};
    if (!SafeReadMem(desc_ptr, &desc, sizeof(desc))) return E_INVALIDARG; // reads DESC1 common prefix too
    // Normalize the Xbox desc to a desktop-valid one: strip Xbox-specific
    // RESOURCE_FLAG bits (desktop rejects anything outside 0x1FF), fix sample
    // count, and enforce buffer/texture layout invariants.
    const unsigned raw_flags = static_cast<unsigned>(desc.Flags);
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(raw_flags & 0x1FFu);
    if (desc.SampleDesc.Count == 0) desc.SampleDesc.Count = 1;
    // The guest supplies its own placed-resource alignment (e.g. 0x400000 / 4MB for its tiling
    // model). That is invalid for a committed, non-MSAA desktop resource and makes
    // CreateCommittedResource fail with 0x887a0005. Let D3D12 choose: 0 -> 64KB normally, 4MB for
    // genuine MSAA (SampleDesc.Count > 1).
    desc.Alignment = 0;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN; desc.SampleDesc.Count = 1; desc.SampleDesc.Quality = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(desc.Flags &
            ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
    } else {
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; // let the driver choose tiling
    }
    D3D12_HEAP_PROPERTIES hp{};
    if (heap_props_ptr == 0 || !SafeReadMem(heap_props_ptr, &hp, sizeof(hp)) || hp.Type == 0)
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = hp.CreationNodeMask ? hp.CreationNodeMask : 1;
    hp.VisibleNodeMask  = hp.VisibleNodeMask  ? hp.VisibleNodeMask  : 1;
    (void)clear_ptr; // skip optimized-clear (avoids clear-format mismatch failures)
    auto* dev = static_cast<ID3D12Device*>(reinterpret_cast<IUnknown*>(real_dev));
    const unsigned samp = desc.SampleDesc.Count;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr, riid, ppv);
    // The guest's MSAA render-target / depth descs (SampleDesc.Count>1, 4MB-aligned) can be
    // rejected by the desktop driver (0x887a0005). Returning a null resource makes the guest
    // null-deref downstream, so fall back to a single-sample resource: the guest gets a valid
    // object to bind/track even if multisampling is lost. Retry progressively simpler descs.
    if (FAILED(hr) && desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        D3D12_RESOURCE_DESC d2 = desc;
        d2.SampleDesc.Count = 1; d2.SampleDesc.Quality = 0; d2.Alignment = 0;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d2,
                                          D3D12_RESOURCE_STATE_COMMON, nullptr, riid, ppv);
        if (FAILED(hr)) { // last resort: drop RT/DS flags too
            d2.Flags = static_cast<D3D12_RESOURCE_FLAGS>(d2.Flags &
                ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d2,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr, riid, ppv);
        }
        if (SUCCEEDED(hr)) desc = d2;
        if (FAILED(hr)) {
            const HRESULT drr = dev->GetDeviceRemovedReason();
            OBS_WARN("d3d12_xs", "%s standin fallback still failed hr=0x%08lx; DeviceRemovedReason=0x%08lx",
                     tag, static_cast<unsigned long>(hr), static_cast<unsigned long>(drr));
        }
    }
    OBS_INFO("d3d12_xs",
             "%s(dim=%d w=%llu h=%u fmt=%d samp=%u rawflags=0x%x->0x%x heap=%d extra=0x%llx) -> hr=0x%08lx res=%p",
             tag, static_cast<int>(desc.Dimension), static_cast<unsigned long long>(desc.Width),
             desc.Height, static_cast<int>(desc.Format), samp, raw_flags, static_cast<unsigned>(desc.Flags),
             static_cast<int>(hp.Type), static_cast<unsigned long long>(extra),
             static_cast<unsigned long>(hr), *ppv);
    return hr;
}
// Locate riid/ppv in an arg list by scanning for the resource IID, ppv = next arg.
// Returns the arg index of riid, or -1. Keeps us robust to signature uncertainty.
static int FindResourceRiidPpv(uint64_t* io_args, int lo, int hi) {
    for (int k = lo; k <= hi; ++k) {
        IID g{};
        if (SafeReadMem(io_args[k], &g, sizeof(g)) && IsResourceIID(g) && PtrWritable(io_args[k + 1]))
            return k;
    }
    return -1;
}

void* __stdcall PrepareComSlotCall(uint32_t slot, uint64_t* io_args) {
    InvokeGuestTlsSyncHook();
    const uint64_t a0 = io_args[0];
    const uint64_t a1 = io_args[1];
    const uint64_t a2 = io_args[2];
    const uint64_t a3 = io_args[3];

    ComProxy* px = AsComProxy(a0);
    bool sret_swapped = false;
    if (!px) {
        px = AsComProxy(a1);
        if (px) {
            sret_swapped = true;
            io_args[0] = reinterpret_cast<uintptr_t>(px->real);
            io_args[1] = a0; // hidden RetVal* for MSVC ABI
        }
    } else {
        io_args[0] = reinterpret_cast<uintptr_t>(px->real);
    }

    if (!px) {
        OBS_ERROR("d3d12_xs", "ComProxy::Slot[%u] called with non-proxy rcx=0x%llx rdx=0x%llx",
                  slot, static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1));
        return reinterpret_cast<void*>(&ComProxyNoopStub);
    }

    // One-shot: bracket the GPU-hang trigger by logging the first device-slot call at which the
    // real D3D12 device is already in a removed/hung state (the trigger is the prior call/work).
    {
        static std::atomic<bool> s_devhung{false};
        if (!s_devhung.load(std::memory_order_relaxed) && px->real &&
            std::strcmp(px->iface, "ID3D12Device") == 0) {
            const HRESULT drr = static_cast<ID3D12Device*>(px->real)->GetDeviceRemovedReason();
            if (FAILED(drr)) {
                s_devhung.store(true, std::memory_order_relaxed);
                OBS_WARN("d3d12_xs", "DEVICE REMOVED first seen at Device::Slot[%u] drr=0x%08lx", slot,
                         static_cast<unsigned long>(drr));
            }
        }
    }

    const bool is_noisy =
        (std::strcmp(px->iface, "ID3D12Device") == 0 && (slot == 9 || slot == 15 || slot == 62 || slot == 73)) ||
        (std::strcmp(px->iface, "ID3D12GraphicsCommandList") == 0 && (slot == 9 || slot == 131 || slot == 132));
    if (!is_noisy) {
        OBS_INFO("d3d12_xs", "%s::Slot[%u]%s(a0=0x%llx, a1=0x%llx, a2=0x%llx, a3=0x%llx, a4=0x%llx, ret=0x%llx)",
                 px->iface, slot, sret_swapped ? "[sret-swap]" : "",
                 static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
                 static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                 static_cast<unsigned long long>(io_args[4]),
                 static_cast<unsigned long long>(io_args[-1]));
    }
    if (std::strcmp(px->iface, "ID3D12Device") == 0 && slot >= px->max_slots &&
        slot != 48 && slot != 62 && slot != 70 && slot != 73 && slot != 78 && slot != 79 && slot != 80 && !sret_swapped) {
        uint64_t q1[8]{}, q4[4]{};
        if (SafeReadMem(a1, q1, sizeof(q1))) {
            OBS_INFO("d3d12_xs", "  Slot[%u] *a1=[0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx]",
                     slot,
                     static_cast<unsigned long long>(q1[0]), static_cast<unsigned long long>(q1[1]),
                     static_cast<unsigned long long>(q1[2]), static_cast<unsigned long long>(q1[3]),
                     static_cast<unsigned long long>(q1[4]), static_cast<unsigned long long>(q1[5]),
                     static_cast<unsigned long long>(q1[6]), static_cast<unsigned long long>(q1[7]));
        }
        if (SafeReadMem(io_args[4], q4, sizeof(q4))) {
            OBS_INFO("d3d12_xs", "  Slot[%u] *a4=[0x%llx 0x%llx 0x%llx 0x%llx] a5=0x%llx",
                     slot,
                     static_cast<unsigned long long>(q4[0]), static_cast<unsigned long long>(q4[1]),
                     static_cast<unsigned long long>(q4[2]), static_cast<unsigned long long>(q4[3]),
                     static_cast<unsigned long long>(io_args[5]));
        }
    }

    // --- self-image pointer tripwire (diagnostic) ---
    if (std::strcmp(px->iface, "ID3D12Device") == 0) {
        // 1) deferred: re-scan the PREVIOUS device call's buffers now that the
        //    real method has written its out-params.
        if (g_have_prev) {
            for (int i = 0; i < 8; ++i)
                ScanGuestBufForSelfPtr(g_prev_bufs[i], 8, "prev-outparam", g_prev_slot);
        }
        // 2) current: scan buffers the guest handed in (catches pre-populated structs).
        ScanGuestBufForSelfPtr(a1, 24, "a1", slot);
        ScanGuestBufForSelfPtr(a2, 8,  "a2", slot);
        ScanGuestBufForSelfPtr(a3, 24, "a3", slot);
        ScanGuestBufForSelfPtr(io_args[4], 8, "a4", slot);
        g_prev_bufs[0] = a1; g_prev_bufs[1] = a2; g_prev_bufs[2] = a3;
        g_prev_bufs[3] = io_args[4]; g_prev_bufs[4] = io_args[5];
        g_prev_bufs[5] = io_args[6]; g_prev_bufs[6] = io_args[7]; g_prev_bufs[7] = io_args[8];
        g_prev_slot = slot; g_have_prev = true;
    }

    // Xbox d3d12_xs.h ID3D12Device extensions & wrappers
    if (std::strcmp(px->iface, "ID3D12Device") == 0) {
        if (slot == 0) return reinterpret_cast<void*>(&Hle_Device_QueryInterface);
        if (slot == 8) return reinterpret_cast<void*>(&Hle_Device_CreateCommandQueue);
        if (slot == 14) return reinterpret_cast<void*>(&Hle_Device_CreateDescriptorHeap);
        if (slot == 17) { // CreateConstantBufferView: translate dest handle + BufferLocation VA
            io_args[2] = TranslateGuestCpuHandle(io_args[2]);
            return reinterpret_cast<void*>(&Hle_Device_CreateConstantBufferView);
        }
        if (slot == 18 || slot == 20 || slot == 21) {
            io_args[1] = SanitizeComResourceArg(io_args[1], (slot == 18) ? "CreateSRV" : (slot == 20) ? "CreateRTV" : "CreateDSV");
            io_args[3] = TranslateGuestCpuHandle(io_args[3]);
        }
        if (slot == 19) {
            io_args[1] = SanitizeComResourceArg(io_args[1], "CreateUAV.res");
            io_args[2] = SanitizeComResourceArg(io_args[2], "CreateUAV.cnt");
            io_args[4] = TranslateGuestCpuHandle(io_args[4]);
        }
        if (slot == 22) io_args[2] = TranslateGuestCpuHandle(io_args[2]);
        if (slot == 23) return reinterpret_cast<void*>(&Hle_Device_CopyDescriptors);
        if (slot == 24) {
            io_args[2] = TranslateGuestCpuHandle(io_args[2]);
            io_args[3] = TranslateGuestCpuHandle(io_args[3]);
        }
        if (slot == 25 && sret_swapped) return reinterpret_cast<void*>(&Hle_Device_GetResourceAllocationInfo);
        if (slot == 108 && sret_swapped) return reinterpret_cast<void*>(&Hle_Device_GetResourceAllocationInfo2); // Device8::GetResourceAllocationInfo2
        if (slot == 36) return reinterpret_cast<void*>(&Hle_Device_CreateFence);
        if (slot == 43 && !sret_swapped) return reinterpret_cast<void*>(&Hle_Device_GetAdapterLuid);
        if (slot == 48 && !sret_swapped) {
            GUID g2{};
            if (SafeReadMem(a2, &g2, sizeof(g2)) && ::IsEqualGUID(g2, __uuidof(ID3D12CommandQueue))) {
                return reinterpret_cast<void*>(&Hle_Device_CreateCommandQueueX);
            }
        }
        if (slot == 61 && !sret_swapped) { // CreateSamplerX(pDesc, destHandle)
            io_args[2] = TranslateGuestCpuHandle(io_args[2]);
            return reinterpret_cast<void*>(&Hle_Device_CreateSamplerX);
        }
        if (slot == 62 && !sret_swapped) return reinterpret_cast<void*>(&Hle_Device_CreatePipelineStateX);
        if (slot == 70 && !sret_swapped) return reinterpret_cast<void*>(&Hle_Device_CreateShaderResourceViewX);
        if (slot == 73 && !sret_swapped) return reinterpret_cast<void*>(&Hle_Device_CreateCommandListX);
        if (slot == 78) return reinterpret_cast<void*>(&Hle_Device_SetFrameIntervalX);
        if (slot == 79) return reinterpret_cast<void*>(&Hle_Device_ScheduleFrameEventX);
        if (slot == 80) return reinterpret_cast<void*>(&Hle_Device_WaitFrameEventX);
        // slot 74 = RegisterPagePoolX: a1=PagePoolAddress a2=PagePoolPageCount
        //   a3=pPagePoolHandle(out). Locks the pool's (already-XMem-mapped) pages
        //   and returns an opaque handle. We hand back the pool base as the handle
        //   so later CopyPageMappingsX calls can confirm the pool is registered.
        if (slot == 74 && !sret_swapped) {
            const uint64_t addr  = io_args[1];
            const uint64_t count = io_args[2];
            const bool aligned64k = (addr != 0) && ((addr & 0xFFFFull) == 0);
            if (aligned64k && count != 0 && PtrWritable(io_args[3])) {
                {
                    std::lock_guard<std::mutex> lk(g_pagepool_mu);
                    g_pagepools[addr] = XbPagePool{addr, count}; // idempotent re-register
                }
                *reinterpret_cast<void**>(io_args[3]) = reinterpret_cast<void*>(addr);
                OBS_INFO("d3d12_xs", "RegisterPagePoolX(addr=0x%llx pages=0x%llx) -> handle=0x%llx",
                         static_cast<unsigned long long>(addr), static_cast<unsigned long long>(count),
                         static_cast<unsigned long long>(addr));
            } else {
                OBS_WARN("d3d12_xs",
                         "RegisterPagePoolX bad args (addr=0x%llx align64k=%d count=0x%llx handle=0x%llx) -> noop",
                         static_cast<unsigned long long>(addr), aligned64k ? 1 : 0,
                         static_cast<unsigned long long>(count), static_cast<unsigned long long>(io_args[3]));
            }
            return reinterpret_cast<void*>(&ComProxyNoopStub);
        }
        // slot 75 = UnregisterPagePoolX: a1=handle. Unlocks the pages; we forget it.
        if (slot == 75 && !sret_swapped) {
            std::lock_guard<std::mutex> lk(g_pagepool_mu);
            g_pagepools.erase(io_args[1]);
            return reinterpret_cast<void*>(&ComProxyNoopStub);
        }
        // slot 86 = CreatePipelineState (Device2, stream desc): a1=pDesc a2=riid
        //   a3=ppv. Stand in with a dummy (non-null) PSO so the guest doesn't
        //   deref a null pipeline state. Real stream-desc parsing is a TODO.
        if (slot == 86 && !sret_swapped) {
            if (PtrWritable(io_args[3])) {
                void** ppv = reinterpret_cast<void**>(io_args[3]);
                *ppv = static_cast<ID3D12PipelineState*>(
                    new HleDummyPipelineState(reinterpret_cast<IUnknown*>(io_args[0])));
                OBS_INFO("d3d12_xs", "CreatePipelineState(Device2 stream) -> dummy PSO %p", *ppv);
            } else {
                OBS_WARN("d3d12_xs", "CreatePipelineState(Device2): ppv(io_args[3]=0x%llx) not writable; noop",
                         static_cast<unsigned long long>(io_args[3]));
            }
            return reinterpret_cast<void*>(&ComProxyNoopStub);
        }
        // slot 127 = CreateCommittedResource3 (Device10): standard arg layout.
        //   io_args: [1]=pHeapProperties [2]=HeapFlags [3]=pDesc1 [4]=InitialLayout
        //            [5]=pClearValue [6]=pProtectedSession [7]=NumCastableFormats
        //            [8]=pCastableFormats [9]=riid [10]=ppvResource
        if (slot == 127 && !sret_swapped) {
            IID riid_local = __uuidof(ID3D12Resource);
            if (PtrWritable(io_args[10])) {
                (void)SafeReadMem(io_args[9], &riid_local, sizeof(riid_local));
                CreateResourceStandin(io_args[0], io_args[1], io_args[3], io_args[5],
                                      riid_local, reinterpret_cast<void**>(io_args[10]),
                                      "CreateCommittedResource3", io_args[4]);
            } else {
                OBS_WARN("d3d12_xs", "CreateCommittedResource3: ppv(io_args[10]=0x%llx) not writable; noop",
                         static_cast<unsigned long long>(io_args[10]));
            }
            return reinterpret_cast<void*>(&ComProxyNoopStub);
        }
        // slot 133 = CreatePlacedResourceX1 (Device11, Xbox): VA-placed. We stand
        //   in with a committed resource (valid object; true VA aliasing is TODO).
        //   io_args: [1]=GpuVirtualAddress [2]=pDesc [3]=InitialState [4]=pClearValue
        //            then riid/ppv (positions auto-detected by scanning for the IID).
        if (slot == 133 && !sret_swapped) {
            int ridx = FindResourceRiidPpv(io_args, 5, 9);
            if (ridx >= 0) {
                IID riid_local{};
                (void)SafeReadMem(io_args[ridx], &riid_local, sizeof(riid_local));
                const uint64_t guestVA = io_args[1];
                void* raw = nullptr;
                const HRESULT hr = CreateResourceStandin(io_args[0], /*heap=default*/ 0, io_args[2],
                                                         io_args[4], riid_local, &raw,
                                                         "CreatePlacedResourceX1", guestVA);
                void** guest_ppv = reinterpret_cast<void**>(io_args[ridx + 1]);
                if (SUCCEEDED(hr) && raw) {
                    // Register the guest VA, then hand the guest a proxy that reports that
                    // VA from GetGPUVirtualAddress (so its VA bookkeeping/asserts pass).
                    RegisterPlacedResource(guestVA, static_cast<ID3D12Resource*>(raw));
                    *guest_ppv = WrapComProxy(raw, "ID3D12Resource", 15);
                    OBS_INFO("d3d12_xs", "CreatePlacedResourceX1(va=0x%llx) -> res=%p proxy=%p",
                             static_cast<unsigned long long>(guestVA), raw, *guest_ppv);
                } else {
                    *guest_ppv = raw;
                }
            } else {
                OBS_WARN("d3d12_xs", "CreatePlacedResourceX1: riid/ppv not found in args[5..9]; noop (base_va=0x%llx)",
                         static_cast<unsigned long long>(io_args[1]));
            }
            return reinterpret_cast<void*>(&ComProxyNoopStub);
        }
    } else if (std::strcmp(px->iface, "ID3D12DescriptorHeap") == 0) {
        if (slot == 9 && !sret_swapped) return reinterpret_cast<void*>(&Hle_DescHeap_GetCpuStart);
        if (slot == 10 && !sret_swapped) return reinterpret_cast<void*>(&Hle_DescHeap_GetGpuStart);
    } else if (std::strcmp(px->iface, "ID3D12GraphicsCommandList") == 0) {
        if (slot == 28) return reinterpret_cast<void*>(&Hle_CmdList_SetDescriptorHeaps);
        if (slot == 46) return reinterpret_cast<void*>(&Hle_CmdList_OMSetRenderTargets);
        if (slot == 47 || slot == 48) io_args[1] = TranslateGuestCpuHandle(io_args[1]);
        if (slot == 49 || slot == 50) io_args[2] = TranslateGuestCpuHandle(io_args[2]);
        // Xbox-specific slots beyond the PC base vtable (>60). Handle explicitly so they never fall
        // through to real_vtbl[slot] (Xbox layout != PC layout past here) nor the max_slots noop.
        if (slot == 139) return reinterpret_cast<void*>(&Hle_CmdList_ResetX); // ResetX
        // 71/72 Write32/64BitValueBottomOfPipeX, 131/132 Sync{Top,Bottom}OfPipeX: GPU-pipeline
        // value-writes and cache syncs, void, no PC equivalent. Safe no-ops for HLE recording.
        if (slot == 71 || slot == 72 || slot == 131 || slot == 132)
            return reinterpret_cast<void*>(&ComProxyNoopStub);
    } else if (std::strcmp(px->iface, "ID3D12Resource") == 0) {
        // slot 11 = GetGPUVirtualAddress: report the guest-assigned VA for placed resources.
        if (slot == 11 && !sret_swapped) return reinterpret_cast<void*>(&Hle_Resource_GetGPUVirtualAddress);
    }

    if (slot >= px->max_slots || !px->real_vtbl || !px->real_vtbl[slot]) {
        OBS_WARN("d3d12_xs", "%s::Slot[%u] out of range (max=%u) -> S_OK noop",
                 px->iface, slot, px->max_slots);
        return reinterpret_cast<void*>(&ComProxyNoopStub);
    }
    return px->real_vtbl[slot];
}

void** GetDeviceProxyVtbl() {
    static bool built = false;
    if (built) return g_device_proxy_vtbl;
    built = true;
    constexpr size_t kStubSize = 80;
    auto* mem = static_cast<uint8_t*>(::VirtualAlloc(
        nullptr, kMaxDeviceProxySlots * kStubSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!mem) return nullptr;
    const uint64_t prep_fn = reinterpret_cast<uintptr_t>(&PrepareComSlotCall);
    for (uint32_t i = 0; i < kMaxDeviceProxySlots; ++i) {
        uint8_t* p = mem + i * kStubSize;
        size_t o = 0;
        const uint8_t hdr[] = {
            0x48, 0x89, 0x4C, 0x24, 0x08,       // mov [rsp+8], rcx
            0x48, 0x89, 0x54, 0x24, 0x10,       // mov [rsp+10h], rdx
            0x4C, 0x89, 0x44, 0x24, 0x18,       // mov [rsp+18h], r8
            0x4C, 0x89, 0x4C, 0x24, 0x20,       // mov [rsp+20h], r9
            0x48, 0x8D, 0x54, 0x24, 0x08,       // lea rdx, [rsp+8]
            0xB9                                // mov ecx, imm32
        };
        std::memcpy(p + o, hdr, sizeof(hdr)); o += sizeof(hdr);
        std::memcpy(p + o, &i, 4); o += 4;
        const uint8_t mid[] = {
            0x48, 0x83, 0xEC, 0x28,             // sub rsp, 28h
            0x48, 0xB8                          // mov rax, imm64
        };
        std::memcpy(p + o, mid, sizeof(mid)); o += sizeof(mid);
        std::memcpy(p + o, &prep_fn, 8); o += 8;
        const uint8_t tail[] = {
            0xFF, 0xD0,                         // call rax
            0x48, 0x83, 0xC4, 0x28,             // add rsp, 28h
            0x48, 0x8B, 0x4C, 0x24, 0x08,       // mov rcx, [rsp+8]
            0x48, 0x8B, 0x54, 0x24, 0x10,       // mov rdx, [rsp+10h]
            0x4C, 0x8B, 0x44, 0x24, 0x18,       // mov r8,  [rsp+18h]
            0x4C, 0x8B, 0x4C, 0x24, 0x20,       // mov r9,  [rsp+20h]
            0xFF, 0xE0                          // jmp rax
        };
        std::memcpy(p + o, tail, sizeof(tail)); o += sizeof(tail);
        g_device_proxy_vtbl[i] = p;
    }
    return g_device_proxy_vtbl;
}

void* WrapComProxy(void* raw_obj, const char* iface_name, uint32_t max_slots) {
    if (!raw_obj) return nullptr;
    void** vtbl = GetDeviceProxyVtbl();
    if (!vtbl) return raw_obj;
    auto* px = new ComProxy{vtbl, static_cast<IUnknown*>(raw_obj), *reinterpret_cast<void***>(raw_obj),
                            max_slots, iface_name};
    std::lock_guard<std::mutex> lk(g_proxy_set_mu);
    g_proxy_set.insert(reinterpret_cast<uintptr_t>(px));
    return px;
}

HRESULT WINAPI Hle_D3D12XboxCreateDevice(IUnknown* adapter, const void* params,
                                         REFIID riid, void** ppv) {
    (void)adapter;
    uint32_t pw[12]{};
    if (params) (void)SafeReadMem(reinterpret_cast<uint64_t>(params), pw, sizeof(pw));
    OBS_INFO("d3d12_xs",
             "D3D12XboxCreateDevice enter(adapter=%p params=%p [%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x] riid={%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} ppv=%p)",
             static_cast<void*>(adapter), params,
             pw[0], pw[1], pw[2], pw[3], pw[4], pw[5], pw[6], pw[7], pw[8], pw[9],
             static_cast<unsigned long>(riid.Data1), riid.Data2, riid.Data3,
             riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3],
             riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7],
             static_cast<void*>(ppv));
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    auto& s = GetState();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.InitLocked() || !s.device) {
        OBS_ERROR("d3d12_xs", "D3D12XboxCreateDevice: InitLocked failed!");
        return E_FAIL;
    }
    void* raw = nullptr;
    const HRESULT hr = s.device->QueryInterface(riid, &raw);
    InvokeGuestTlsSyncHook();
    if (SUCCEEDED(hr) && raw) {
        *ppv = WrapComProxy(raw, "ID3D12Device", 44);
    }
    OBS_INFO("d3d12_xs", "D3D12XboxCreateDevice -> hr=0x%08lx raw=%p proxy=%p (%s)",
             static_cast<unsigned long>(hr), raw, *ppv, s.stats.gpu_name);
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

using PfnSerializeRootSig = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION,
                                          ID3DBlob**, ID3DBlob**);
using PfnSerializeVersionedRootSig = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*,
                                                   ID3DBlob**, ID3DBlob**);
PfnSerializeRootSig g_real_serialize_rs = nullptr;
PfnSerializeVersionedRootSig g_real_serialize_vrs = nullptr;

D3D12_ROOT_SIGNATURE_FLAGS SanitizeRootSigFlags(D3D12_ROOT_SIGNATURE_FLAGS f) {
    // Keep standard desktop D3D12_ROOT_SIGNATURE_FLAGS bits (bits 0..11: 0xFFF).
    return static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(static_cast<UINT>(f) & 0xFFFu);
}

HRESULT WINAPI Hle_D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc,
                                               D3D_ROOT_SIGNATURE_VERSION ver,
                                               ID3DBlob** ppBlob,
                                               ID3DBlob** ppErrorBlob) {
    if (!g_real_serialize_rs) return E_NOTIMPL;
    ID3DBlob* local_err = nullptr;
    HRESULT hr = g_real_serialize_rs(desc, ver, ppBlob, ppErrorBlob ? ppErrorBlob : &local_err);
    if (FAILED(hr) && desc) {
        ID3DBlob* eb = ppErrorBlob ? *ppErrorBlob : local_err;
        OBS_WARN("d3d12_xs", "D3D12SerializeRootSignature failed hr=0x%08lx ver=%d flags=0x%x msg=%s",
                 static_cast<unsigned long>(hr), static_cast<int>(ver),
                 static_cast<unsigned>(desc->Flags),
                 (eb && eb->GetBufferPointer()) ? static_cast<const char*>(eb->GetBufferPointer()) : "<none>");
        if (eb && ppErrorBlob && *ppErrorBlob) {
            (*ppErrorBlob)->Release();
            *ppErrorBlob = nullptr;
        }
        D3D12_ROOT_SIGNATURE_DESC clean = *desc;
        clean.Flags = SanitizeRootSigFlags(clean.Flags);
        hr = g_real_serialize_rs(&clean, ver, ppBlob, ppErrorBlob);
    }
    if (local_err) local_err->Release();
    return hr;
}

HRESULT WINAPI Hle_D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
                                                        ID3DBlob** ppBlob,
                                                        ID3DBlob** ppErrorBlob) {
    if (!g_real_serialize_vrs) return E_NOTIMPL;
    ID3DBlob* local_err = nullptr;
    HRESULT hr = g_real_serialize_vrs(desc, ppBlob, &local_err);
    if (FAILED(hr)) {
        const char* err_txt = (local_err && local_err->GetBufferPointer())
                                  ? static_cast<const char*>(local_err->GetBufferPointer())
                                  : "<none>";
        const int ver = desc ? static_cast<int>(desc->Version) : -1;
        const unsigned flags = desc ? static_cast<unsigned>(desc->Desc_1_1.Flags) : 0u;
        const UINT nparam = desc ? desc->Desc_1_1.NumParameters : 0u;
        const UINT nsamp = desc ? desc->Desc_1_1.NumStaticSamplers : 0u;
        OBS_WARN("d3d12_xs",
                 "D3D12SerializeVersionedRootSignature raw hr=0x%08lx ver=%d params=%u samp=%u flags=0x%x msg=%s",
                 static_cast<unsigned long>(hr), ver, nparam, nsamp, flags, err_txt);
        if (local_err) {
            local_err->Release();
            local_err = nullptr;
        }
        if (desc) {
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC clean = *desc;
            clean.Desc_1_1.Flags = SanitizeRootSigFlags(clean.Desc_1_1.Flags);
            if (static_cast<int>(clean.Version) > 2) {
                clean.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            }
            std::vector<D3D12_ROOT_PARAMETER1> clean_params;
            if (clean.Version == D3D_ROOT_SIGNATURE_VERSION_1_1 &&
                clean.Desc_1_1.pParameters && clean.Desc_1_1.NumParameters > 0) {
                clean_params.assign(clean.Desc_1_1.pParameters,
                                    clean.Desc_1_1.pParameters + clean.Desc_1_1.NumParameters);
                for (auto& p : clean_params) {
                    if (static_cast<int>(p.ShaderVisibility) > 7) {
                        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    }
                    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                        // Also sanitize descriptor ranges if needed
                        for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                            auto* ranges = const_cast<D3D12_DESCRIPTOR_RANGE1*>(p.DescriptorTable.pDescriptorRanges);
                            if (ranges) {
                                ranges[r].Flags = static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(
                                    static_cast<UINT>(ranges[r].Flags) & 0x1000Fu);
                            }
                        }
                    }
                }
                clean.Desc_1_1.pParameters = clean_params.data();
            }
            hr = g_real_serialize_vrs(&clean, ppBlob, ppErrorBlob);
            OBS_INFO("d3d12_xs", "D3D12SerializeVersionedRootSignature retry -> hr=0x%08lx",
                     static_cast<unsigned long>(hr));
        } else if (ppErrorBlob) {
            *ppErrorBlob = local_err;
            local_err = nullptr;
        }
    }
    if (local_err) local_err->Release();
    return hr;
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
        g_real_serialize_rs = reinterpret_cast<PfnSerializeRootSig>(
            ::GetProcAddress(hd12, "D3D12SerializeRootSignature"));
        g_real_serialize_vrs = reinterpret_cast<PfnSerializeVersionedRootSig>(
            ::GetProcAddress(hd12, "D3D12SerializeVersionedRootSignature"));
        RegisterHleExport("d3d12_xs.dll", "D3D12SerializeRootSignature",
                          reinterpret_cast<void*>(&Hle_D3D12SerializeRootSignature));
        RegisterHleExport("d3d12_xs.dll", "D3D12SerializeVersionedRootSignature",
                          reinterpret_cast<void*>(&Hle_D3D12SerializeVersionedRootSignature));
        for (const char* fn : {"D3D12CreateRootSignatureDeserializer",
                               "D3D12GetInterface"}) {
            if (FARPROC p = ::GetProcAddress(hd12, fn)) {
                RegisterHleExport("d3d12_xs.dll", fn, reinterpret_cast<void*>(p));
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(GetState().mu);
        GetState().InitLocked();
    }
}

void ShutdownD3D12Xs() {
    GetState().Shutdown();
}

} // namespace platform

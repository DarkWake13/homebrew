// platform/hle_dxgi_proxy.cpp — Thin clean-room DXGI Factory/SwapChain COM proxy
// so native dxgi.dll + d3d12.dll games get F9/F10 overlay tracking, live FPS cap/
// VSync overrides, VRAM/CPU/Present timing, and perf.jsonl telemetry automatically.
#include "platform/hle_registry.h"
#include "platform/emu_config.h"
#include "platform/overlay_ui.h"
#include "platform/perf_monitor.h"
#include "observability/trace.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace platform {
namespace {

class ProxySwapChain final : public IDXGISwapChain4 {
public:
    explicit ProxySwapChain(IDXGISwapChain* base, HWND hwnd) : sc0_(base), hwnd_(hwnd) {
        if (sc0_) {
            sc0_.As(&sc1_);
            sc0_.As(&sc2_);
            sc0_.As(&sc3_);
            sc0_.As(&sc4_);
            ComPtr<IDXGIDevice> dev;
            ComPtr<IDXGIAdapter> ad;
            if (SUCCEEDED(sc0_->GetDevice(IID_PPV_ARGS(&dev))) && dev &&
                SUCCEEDED(dev->GetAdapter(&ad)) && ad) {
                ad.As(&adapter3_);
            }
            if (!hwnd_ && sc1_) {
                HWND h = nullptr;
                if (SUCCEEDED(sc1_->GetHwnd(&h))) hwnd_ = h;
            }
        }
        last_present_tp_ = std::chrono::steady_clock::now();
        if (hwnd_) overlay::SetTargetGameWindow(hwnd_, false);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
            riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain)) {
            *ppv = static_cast<IDXGISwapChain*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDXGISwapChain1) && sc1_) { *ppv = static_cast<IDXGISwapChain1*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGISwapChain2) && sc2_) { *ppv = static_cast<IDXGISwapChain2*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGISwapChain3) && sc3_) { *ppv = static_cast<IDXGISwapChain3*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGISwapChain4) && sc4_) { *ppv = static_cast<IDXGISwapChain4*>(this); AddRef(); return S_OK; }
        return sc0_->QueryInterface(riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override {
        return sc0_->SetPrivateData(Name, DataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override {
        return sc0_->SetPrivateDataInterface(Name, pUnknown);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override {
        return sc0_->GetPrivateData(Name, pDataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override {
        return sc0_->GetParent(riid, ppParent);
    }

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override {
        return sc0_->GetDevice(riid, ppDevice);
    }

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override {
        return DoPresent(false, SyncInterval, Flags, nullptr);
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override {
        return sc0_->GetBuffer(Buffer, riid, ppSurface);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override {
        return sc0_->SetFullscreenState(Fullscreen, pTarget);
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override {
        return sc0_->GetFullscreenState(pFullscreen, ppTarget);
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override {
        return sc0_->GetDesc(pDesc);
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height,
                                            DXGI_FORMAT NewFormat, UINT SwapChainFlags) override {
        return sc0_->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override {
        return sc0_->ResizeTarget(pNewTargetParameters);
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override {
        return sc0_->GetContainingOutput(ppOutput);
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override {
        return sc0_->GetFrameStatistics(pStats);
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override {
        return sc0_->GetLastPresentCount(pLastPresentCount);
    }

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override {
        return sc1_ ? sc1_->GetDesc1(pDesc) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override {
        return sc1_ ? sc1_->GetFullscreenDesc(pDesc) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override {
        return sc1_ ? sc1_->GetHwnd(pHwnd) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override {
        return sc1_ ? sc1_->GetCoreWindow(refiid, ppUnk) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags,
                                       const DXGI_PRESENT_PARAMETERS* pPresentParameters) override {
        return DoPresent(true, SyncInterval, PresentFlags, pPresentParameters);
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override {
        return sc1_ ? sc1_->IsTemporaryMonoSupported() : FALSE;
    }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override {
        return sc1_ ? sc1_->GetRestrictToOutput(ppRestrictToOutput) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override {
        return sc1_ ? sc1_->SetBackgroundColor(pColor) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override {
        return sc1_ ? sc1_->GetBackgroundColor(pColor) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override {
        return sc1_ ? sc1_->SetRotation(Rotation) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override {
        return sc1_ ? sc1_->GetRotation(pRotation) : E_NOINTERFACE;
    }

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override {
        return sc2_ ? sc2_->SetSourceSize(Width, Height) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override {
        return sc2_ ? sc2_->GetSourceSize(pWidth, pHeight) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override {
        return sc2_ ? sc2_->SetMaximumFrameLatency(MaxLatency) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override {
        return sc2_ ? sc2_->GetMaximumFrameLatency(pMaxLatency) : E_NOINTERFACE;
    }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
        return sc2_ ? sc2_->GetFrameLatencyWaitableObject() : nullptr;
    }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override {
        return sc2_ ? sc2_->SetMatrixTransform(pMatrix) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override {
        return sc2_ ? sc2_->GetMatrixTransform(pMatrix) : E_NOINTERFACE;
    }

    // IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
        return sc3_ ? sc3_->GetCurrentBackBufferIndex() : 0;
    }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                     UINT* pColorSpaceSupport) override {
        return sc3_ ? sc3_->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override {
        return sc3_ ? sc3_->SetColorSpace1(ColorSpace) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                             UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                             IUnknown* const* ppPresentQueue) override {
        return sc3_ ? sc3_->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags,
                                           pCreationNodeMask, ppPresentQueue) : E_NOINTERFACE;
    }

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override {
        return sc4_ ? sc4_->SetHDRMetaData(Type, Size, pMetaData) : E_NOINTERFACE;
    }

private:
    HRESULT DoPresent(bool use1, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* p1) {
        const EmuConfig acfg = GetActiveConfig();
        const UINT eff_sync = acfg.vsync ? 1u : sync_interval;
        UINT eff_flags = flags;
        if (eff_sync > 0) eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;

        const auto t0 = std::chrono::steady_clock::now();
        const HRESULT hr = (use1 && sc1_) ? sc1_->Present1(eff_sync, eff_flags, p1)
                                          : sc0_->Present(eff_sync, eff_flags);
        const double pres_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - t0).count();
        if (FAILED(hr)) return hr;

        std::lock_guard<std::mutex> lk(mu_);
        if (acfg.fps_cap > 0) {
            const double target_ms = 1000.0 / static_cast<double>(acfg.fps_cap);
            for (;;) {
                const double cur_ms = std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - last_present_tp_).count();
                if (cur_ms >= target_ms) break;
                if (target_ms - cur_ms > 1.5) ::SwitchToThread();
            }
        }
        const auto now = std::chrono::steady_clock::now();
        const double dt_ms = std::chrono::duration<double, std::milli>(now - last_present_tp_).count();
        last_present_tp_ = now;

        double vram_gb = 0.0;
        if (adapter3_) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
            if (SUCCEEDED(adapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                vram_gb = static_cast<double>(vmi.CurrentUsage) / (1024.0 * 1024.0 * 1024.0);
            }
        }
        double cpu_pct = 0.0;
        uint64_t rss_b = 0;
        QueryHostCpuAndRam(&cpu_pct, &rss_b);

        FramePerfSample fps_sample{};
        fps_sample.wall_frame_ms = dt_ms;
        fps_sample.present_ms = pres_ms;
        fps_sample.vram_used_gb = vram_gb;
        fps_sample.cpu_pct = cpu_pct;
        fps_sample.rss_mb = rss_b / (1024ull * 1024ull);
        perf::EndFrame(fps_sample);
        obs::g_frame.fetch_add(1, std::memory_order_relaxed);
        return hr;
    }

    std::atomic<ULONG> ref_{1};
    ComPtr<IDXGISwapChain>  sc0_;
    ComPtr<IDXGISwapChain1> sc1_;
    ComPtr<IDXGISwapChain2> sc2_;
    ComPtr<IDXGISwapChain3> sc3_;
    ComPtr<IDXGISwapChain4> sc4_;
    ComPtr<IDXGIAdapter3>   adapter3_;
    HWND hwnd_ = nullptr;
    std::mutex mu_;
    std::chrono::steady_clock::time_point last_present_tp_{};
};

class ProxyFactory final : public IDXGIFactory7 {
public:
    explicit ProxyFactory(IDXGIFactory* base) : f0_(base) {
        if (f0_) {
            f0_.As(&f1_);
            f0_.As(&f2_);
            f0_.As(&f3_);
            f0_.As(&f4_);
            f0_.As(&f5_);
            f0_.As(&f6_);
            f0_.As(&f7_);
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIFactory)) {
            *ppv = static_cast<IDXGIFactory*>(this); AddRef(); return S_OK;
        }
        if (riid == __uuidof(IDXGIFactory1) && f1_) { *ppv = static_cast<IDXGIFactory1*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory2) && f2_) { *ppv = static_cast<IDXGIFactory2*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory3) && f3_) { *ppv = static_cast<IDXGIFactory3*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory4) && f4_) { *ppv = static_cast<IDXGIFactory4*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory5) && f5_) { *ppv = static_cast<IDXGIFactory5*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory6) && f6_) { *ppv = static_cast<IDXGIFactory6*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIFactory7) && f7_) { *ppv = static_cast<IDXGIFactory7*>(this); AddRef(); return S_OK; }
        return f0_->QueryInterface(riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override {
        return f0_->SetPrivateData(Name, DataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override {
        return f0_->SetPrivateDataInterface(Name, pUnknown);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override {
        return f0_->GetPrivateData(Name, pDataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override {
        return f0_->GetParent(riid, ppParent);
    }

    // IDXGIFactory
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT Adapter, IDXGIAdapter** ppAdapter) override {
        return f0_->EnumAdapters(Adapter, ppAdapter);
    }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND WindowHandle, UINT Flags) override {
        if (WindowHandle) overlay::SetTargetGameWindow(WindowHandle, false);
        return f0_->MakeWindowAssociation(WindowHandle, Flags);
    }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND* pWindowHandle) override {
        return f0_->GetWindowAssociation(pWindowHandle);
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                              IDXGISwapChain** ppSwapChain) override {
        if (!ppSwapChain) return E_POINTER;
        IDXGISwapChain* raw = nullptr;
        const HRESULT hr = f0_->CreateSwapChain(pDevice, pDesc, &raw);
        if (SUCCEEDED(hr) && raw) {
            HWND hw = pDesc ? pDesc->OutputWindow : nullptr;
            *ppSwapChain = static_cast<IDXGISwapChain*>(new ProxySwapChain(raw, hw));
            raw->Release();
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE Module, IDXGIAdapter** ppAdapter) override {
        return f0_->CreateSoftwareAdapter(Module, ppAdapter);
    }

    // IDXGIFactory1
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT Adapter, IDXGIAdapter1** ppAdapter) override {
        return f1_ ? f1_->EnumAdapters1(Adapter, ppAdapter) : E_NOINTERFACE;
    }
    BOOL STDMETHODCALLTYPE IsCurrent() override {
        return f1_ ? f1_->IsCurrent() : TRUE;
    }

    // IDXGIFactory2
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override {
        return f2_ ? f2_->IsWindowedStereoEnabled() : FALSE;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(
        IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
        IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) override {
        if (!f2_) return E_NOINTERFACE;
        if (!ppSwapChain) return E_POINTER;
        IDXGISwapChain1* raw = nullptr;
        const HRESULT hr = f2_->CreateSwapChainForHwnd(pDevice, hWnd, pDesc, pFullscreenDesc,
                                                       pRestrictToOutput, &raw);
        if (SUCCEEDED(hr) && raw) {
            *ppSwapChain = static_cast<IDXGISwapChain1*>(new ProxySwapChain(raw, hWnd));
            raw->Release();
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(
        IUnknown* pDevice, IUnknown* pWindow, const DXGI_SWAP_CHAIN_DESC1* pDesc,
        IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) override {
        if (!f2_) return E_NOINTERFACE;
        if (!ppSwapChain) return E_POINTER;
        IDXGISwapChain1* raw = nullptr;
        const HRESULT hr = f2_->CreateSwapChainForCoreWindow(pDevice, pWindow, pDesc, pRestrictToOutput, &raw);
        if (SUCCEEDED(hr) && raw) {
            *ppSwapChain = static_cast<IDXGISwapChain1*>(new ProxySwapChain(raw, nullptr));
            raw->Release();
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE hResource, LUID* pLuid) override {
        return f2_ ? f2_->GetSharedResourceAdapterLuid(hResource, pLuid) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND WindowHandle, UINT wMsg, DWORD* pdwCookie) override {
        return f2_ ? f2_->RegisterStereoStatusWindow(WindowHandle, wMsg, pdwCookie) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE hEvent, DWORD* pdwCookie) override {
        return f2_ ? f2_->RegisterStereoStatusEvent(hEvent, pdwCookie) : E_NOINTERFACE;
    }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD dwCookie) override {
        if (f2_) f2_->UnregisterStereoStatus(dwCookie);
    }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND WindowHandle, UINT wMsg, DWORD* pdwCookie) override {
        return f2_ ? f2_->RegisterOcclusionStatusWindow(WindowHandle, wMsg, pdwCookie) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE hEvent, DWORD* pdwCookie) override {
        return f2_ ? f2_->RegisterOcclusionStatusEvent(hEvent, pdwCookie) : E_NOINTERFACE;
    }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD dwCookie) override {
        if (f2_) f2_->UnregisterOcclusionStatus(dwCookie);
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(
        IUnknown* pDevice, const DXGI_SWAP_CHAIN_DESC1* pDesc,
        IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) override {
        return f2_ ? f2_->CreateSwapChainForComposition(pDevice, pDesc, pRestrictToOutput, ppSwapChain)
                   : E_NOINTERFACE;
    }

    // IDXGIFactory3
    UINT STDMETHODCALLTYPE GetCreationFlags() override {
        return f3_ ? f3_->GetCreationFlags() : 0u;
    }

    // IDXGIFactory4
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID AdapterLuid, REFIID riid, void** ppvAdapter) override {
        return f4_ ? f4_->EnumAdapterByLuid(AdapterLuid, riid, ppvAdapter) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID riid, void** ppvAdapter) override {
        return f4_ ? f4_->EnumWarpAdapter(riid, ppvAdapter) : E_NOINTERFACE;
    }

    // IDXGIFactory5
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE Feature, void* pFeatureSupportData,
                                                  UINT FeatureSupportDataSize) override {
        return f5_ ? f5_->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize)
                   : E_NOINTERFACE;
    }

    // IDXGIFactory6
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT Adapter, DXGI_GPU_PREFERENCE GpuPreference,
                                                       REFIID riid, void** ppvAdapter) override {
        return f6_ ? f6_->EnumAdapterByGpuPreference(Adapter, GpuPreference, riid, ppvAdapter)
                   : E_NOINTERFACE;
    }

    // IDXGIFactory7
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE hEvent, DWORD* pdwCookie) override {
        return f7_ ? f7_->RegisterAdaptersChangedEvent(hEvent, pdwCookie) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD dwCookie) override {
        return f7_ ? f7_->UnregisterAdaptersChangedEvent(dwCookie) : E_NOINTERFACE;
    }

private:
    std::atomic<ULONG> ref_{1};
    ComPtr<IDXGIFactory>  f0_;
    ComPtr<IDXGIFactory1> f1_;
    ComPtr<IDXGIFactory2> f2_;
    ComPtr<IDXGIFactory3> f3_;
    ComPtr<IDXGIFactory4> f4_;
    ComPtr<IDXGIFactory5> f5_;
    ComPtr<IDXGIFactory6> f6_;
    ComPtr<IDXGIFactory7> f7_;
};

HRESULT WrapFactory(IDXGIFactory* raw, REFIID riid, void** ppv) {
    auto* pf = new ProxyFactory(raw);
    const HRESULT hr = pf->QueryInterface(riid, ppv);
    pf->Release();
    return hr;
}

HRESULT WINAPI Hle_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    if (!ppFactory) return E_POINTER;
    ComPtr<IDXGIFactory> f;
    const HRESULT hr = ::CreateDXGIFactory(IID_PPV_ARGS(&f));
    if (FAILED(hr) || !f) return hr;
    return WrapFactory(f.Get(), riid, ppFactory);
}

HRESULT WINAPI Hle_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    if (!ppFactory) return E_POINTER;
    ComPtr<IDXGIFactory1> f;
    const HRESULT hr = ::CreateDXGIFactory1(IID_PPV_ARGS(&f));
    if (FAILED(hr) || !f) return hr;
    return WrapFactory(f.Get(), riid, ppFactory);
}

HRESULT WINAPI Hle_CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
    if (!ppFactory) return E_POINTER;
    ComPtr<IDXGIFactory2> f;
    const HRESULT hr = ::CreateDXGIFactory2(Flags, IID_PPV_ARGS(&f));
    if (FAILED(hr) || !f) return hr;
    return WrapFactory(f.Get(), riid, ppFactory);
}

} // namespace

void RegisterDxgiProxyShims() {
    RegisterHleExport("dxgi.dll", "CreateDXGIFactory", reinterpret_cast<void*>(&Hle_CreateDXGIFactory));
    RegisterHleExport("dxgi.dll", "CreateDXGIFactory1", reinterpret_cast<void*>(&Hle_CreateDXGIFactory1));
    RegisterHleExport("dxgi.dll", "CreateDXGIFactory2", reinterpret_cast<void*>(&Hle_CreateDXGIFactory2));
}

} // namespace platform

#else
namespace platform {
void RegisterDxgiProxyShims() {}
}
#endif

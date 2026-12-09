// platform/hle_registry.cpp — HLE export registry + cooperative guest runtime state.
#include "platform/hle_registry.h"
#include "platform/hle_input.h"
#include "platform/overlay_ui.h"
#include "platform/perf_monitor.h"
#include "observability/trace.h"

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace platform {
namespace {

std::mutex g_reg_mu;
std::unordered_map<std::string, std::unordered_map<std::string, void*>> g_hle;
RuntimeConfig g_cfg;

GuestExportResolverFn g_guest_export_fn = nullptr;
void* g_guest_export_ctx = nullptr;
GuestModuleResolverFn g_guest_mod_fn = nullptr;
void* g_guest_mod_ctx = nullptr;
GuestAddrLookupFn g_guest_addr_fn = nullptr;
void* g_guest_addr_ctx = nullptr;
GuestThreadInitFn g_guest_thread_init_fn = nullptr;
void* g_guest_thread_init_ctx = nullptr;
GuestThreadInitFn g_guest_tls_sync_fn = nullptr;
void* g_guest_tls_sync_ctx = nullptr;
#ifdef _WIN32
GuestCrashFilterFn g_guest_crash_fn = nullptr;
void* g_guest_crash_ctx = nullptr;
#endif

std::atomic<bool>     g_runtime_active{false};
std::atomic<uint32_t> g_guest_tid{0};
std::atomic<bool>     g_guest_exited{false};
std::atomic<uint32_t> g_guest_exit_code{0};

std::string NormalizeMod(std::string_view s) {
    std::string r(s);
    for (char& c : r) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    if (r.size() < 4 || r.substr(r.size() - 4) != ".dll") {
        if (!r.empty() && r.find('.') == std::string::npos) r += ".dll";
    }
    if (g_runtime_active.load(std::memory_order_acquire)) {
        if (r.rfind("api-ms-win-core-com-", 0) == 0) return "ole32.dll";
        if (r.rfind("api-ms-win-core-psm-appnotify-", 0) == 0) return "kernelx.dll";
        if (r.rfind("ext-ms-win-rtcore-ntuser-", 0) == 0) return "user32.dll";
        if (r.rfind("api-ms-win-core-", 0) == 0) return "kernel32.dll";
    }
    return r;
}

const char* kConsoleModules[] = {
    "kernelx.dll",
    "xgameruntime.dll",
    "d3d12_xs.dll",
    "xcrdapi.dll",
    "xmem.dll",
    "xg_xs.dll",
    "acphal.dll",
    "xapu.dll",
    "chad.dll",
    "gameinput.dll",
    "xaudio2_9.dll",
    "bink2w64.dll",
};

const char* kRuntimeHostPassthroughDlls[] = {
    "kernel32.dll",  "kernelbase.dll",
    "user32.dll",    "gdi32.dll",    "imm32.dll",
    "advapi32.dll",  "ole32.dll",    "oleaut32.dll",
    "combase.dll",   "winhttp.dll",  "mfplat.dll",
    "mfreadwrite.dll",
    "shell32.dll",   "shlwapi.dll",  "winmm.dll",
    "ws2_32.dll",    "bcrypt.dll",   "crypt32.dll",
    "version.dll",   "hid.dll",      "setupapi.dll",
    "mmdevapi.dll",  "powrprof.dll", "dxgi.dll",
    "d3d12.dll",
};

bool IsRuntimeHostPassthroughDll(std::string_view norm) {
    for (const char* d : kRuntimeHostPassthroughDlls) {
        if (norm == d) return true;
    }
    return false;
}

} // namespace

void RegisterHleModules() {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    for (const char* m : kConsoleModules) {
        g_hle.emplace(NormalizeMod(m), std::unordered_map<std::string, void*>{});
    }
    OBS_INFO("platform", "registered %zu HLE console modules",
             sizeof(kConsoleModules) / sizeof(kConsoleModules[0]));
}

void RegisterRuntimeShims(const RuntimeConfig& cfg) {
    g_runtime_active.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        g_cfg = cfg;
        if (g_cfg.pso_cache_dir.empty()) g_cfg.pso_cache_dir = "pso-cache";
        for (const char* m : kConsoleModules) {
            g_hle.emplace(NormalizeMod(m), std::unordered_map<std::string, void*>{});
        }
        for (const char* m : kRuntimeHostPassthroughDlls) {
            g_hle.emplace(m, std::unordered_map<std::string, void*>{});
        }
        g_hle.emplace("xinput1_4.dll", std::unordered_map<std::string, void*>{});
        g_hle.emplace("xinput9_1_0.dll", std::unordered_map<std::string, void*>{});
        g_hle.emplace("xinput1_3.dll", std::unordered_map<std::string, void*>{});
        g_hle.emplace("xaudio2_9redist.dll", std::unordered_map<std::string, void*>{});
        g_hle.emplace("xsocket.dll", std::unordered_map<std::string, void*>{});
    }
    RegisterKernelxAndWin32Shims();
    RegisterD3D12XsShims();
    RegisterDxgiProxyShims();
    RegisterInputShims();
    RegisterGdkAndAudioShims();
    perf::Init(g_cfg.log_dir);
    overlay::Init();
    OBS_INFO("platform", "runtime HLE shims ready (pso_cache=%s, guest_base=0x%llx)",
             g_cfg.pso_cache_dir.c_str(),
             static_cast<unsigned long long>(g_cfg.guest_image_base));
}

void ShutdownRuntimeShims() {
    overlay::Shutdown();
    ShutdownD3D12Xs();
    ShutdownGdkAndAudioShims();
    ShutdownInputShims();
    perf::Shutdown();
    g_runtime_active.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        g_guest_export_fn = nullptr;
        g_guest_export_ctx = nullptr;
        g_guest_mod_fn = nullptr;
        g_guest_mod_ctx = nullptr;
        g_guest_addr_fn = nullptr;
        g_guest_addr_ctx = nullptr;
        g_guest_thread_init_fn = nullptr;
        g_guest_thread_init_ctx = nullptr;
    }
}

void RegisterHleExport(std::string_view module, std::string_view name, void* fn) {
    if (!fn || name.empty()) return;
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_hle[NormalizeMod(module)][std::string(name)] = fn;
}

void RegisterHleOrdinal(std::string_view module, uint16_t ordinal, void* fn) {
    if (!fn || ordinal == 0) return;
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_hle[NormalizeMod(module)]["#" + std::to_string(ordinal)] = fn;
}

bool HasHleModule(std::string_view module) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    return g_hle.find(NormalizeMod(module)) != g_hle.end();
}

void* LookupHle(std::string_view module, std::string_view name, uint16_t ordinal) {
    const std::string norm = NormalizeMod(module);
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        auto it = g_hle.find(norm);
        if (it == g_hle.end()) return nullptr;
        if (!name.empty()) {
            auto jt = it->second.find(std::string(name));
            if (jt != it->second.end()) return jt->second;
        } else if (ordinal != 0) {
            auto jt = it->second.find("#" + std::to_string(ordinal));
            if (jt != it->second.end()) return jt->second;
        }
    }
#ifdef _WIN32
    // When full PE runtime is active, forward any un-overridden Win32 / DX / Audio /
    // Socket OS dependency cleanly to host system DLLs (xsocket.dll -> ws2_32.dll).
    if (g_runtime_active.load(std::memory_order_acquire) && (!name.empty() || ordinal != 0)) {
        std::string host_dll;
        if (norm == "xsocket.dll") {
            host_dll = "ws2_32.dll";
        } else if (IsRuntimeHostPassthroughDll(norm)) {
            host_dll = norm;
        }
        if (!host_dll.empty()) {
            HMODULE hm = ::GetModuleHandleA(host_dll.c_str());
            if (!hm) hm = ::LoadLibraryA(host_dll.c_str());
            if (hm) {
                std::string nm_keep;
                LPCSTR sym = nullptr;
                if (!name.empty()) {
                    nm_keep.assign(name);
                    sym = nm_keep.c_str();
                } else {
                    sym = reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(ordinal));
                }
                if (FARPROC p = ::GetProcAddress(hm, sym)) {
                    return reinterpret_cast<void*>(p);
                }
            }
            if (norm == "kernel32.dll" && !name.empty()) {
                if (HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll")) {
                    std::string nm(name);
                    if (FARPROC p = ::GetProcAddress(kb, nm.c_str())) return reinterpret_cast<void*>(p);
                }
            } else if (norm == "ole32.dll" && !name.empty()) {
                HMODULE cb = ::GetModuleHandleW(L"combase.dll");
                if (!cb) cb = ::LoadLibraryW(L"combase.dll");
                if (cb) {
                    std::string nm(name);
                    if (FARPROC p = ::GetProcAddress(cb, nm.c_str())) return reinterpret_cast<void*>(p);
                }
            }
        }
    }
#else
    (void)ordinal;
#endif
    return nullptr;
}

const RuntimeConfig& GetRuntimeConfig() {
    return g_cfg;
}

void SetGuestExportResolver(GuestExportResolverFn fn, void* ctx) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_guest_export_fn = fn;
    g_guest_export_ctx = ctx;
}

void* ResolveGuestExport(std::string_view module, std::string_view name, uint16_t ordinal) {
    GuestExportResolverFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        fn = g_guest_export_fn;
        ctx = g_guest_export_ctx;
    }
    return fn ? fn(ctx, module, name, ordinal) : nullptr;
}

void SetGuestModuleResolver(GuestModuleResolverFn fn, void* ctx) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_guest_mod_fn = fn;
    g_guest_mod_ctx = ctx;
}

void* ResolveGuestModuleBase(std::string_view module) {
    GuestModuleResolverFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        fn = g_guest_mod_fn;
        ctx = g_guest_mod_ctx;
    }
    return fn ? fn(ctx, module) : nullptr;
}

void SetGuestAddrLookup(GuestAddrLookupFn fn, void* ctx) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_guest_addr_fn = fn;
    g_guest_addr_ctx = ctx;
}

void* ResolveGuestModuleBaseByAddress(const void* addr, std::string* out_name) {
    GuestAddrLookupFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        fn = g_guest_addr_fn;
        ctx = g_guest_addr_ctx;
    }
    return fn ? fn(ctx, addr, out_name) : nullptr;
}

void SetGuestThreadInitHook(GuestThreadInitFn fn, void* ctx) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_guest_thread_init_fn = fn;
    g_guest_thread_init_ctx = ctx;
}

void InvokeGuestThreadInitHook() {
    GuestThreadInitFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        fn = g_guest_thread_init_fn;
        ctx = g_guest_thread_init_ctx;
    }
    if (fn) fn(ctx);
}

void SetGuestTlsSyncHook(GuestThreadInitFn fn, void* ctx) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_guest_tls_sync_fn = fn;
    g_guest_tls_sync_ctx = ctx;
}

void InvokeGuestTlsSyncHook() {
    if (g_guest_tls_sync_fn) g_guest_tls_sync_fn(g_guest_tls_sync_ctx);
}

#ifdef _WIN32
void SetGuestCrashFilter(GuestCrashFilterFn fn, void* ctx) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_guest_crash_fn = fn;
    g_guest_crash_ctx = ctx;
}

long InvokeGuestCrashFilter(void* exception_pointers) {
    GuestCrashFilterFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        fn = g_guest_crash_fn;
        ctx = g_guest_crash_ctx;
    }
    return fn ? fn(exception_pointers, ctx) : EXCEPTION_CONTINUE_SEARCH;
}
#endif

void BeginGuestThread(uint32_t os_thread_id) {
    g_guest_exited.store(false, std::memory_order_release);
    g_guest_exit_code.store(0, std::memory_order_release);
    g_guest_tid.store(os_thread_id, std::memory_order_release);
}

void EndGuestThread() {
    g_guest_tid.store(0, std::memory_order_release);
}

bool IsGuestWorkerThread() {
    const uint32_t tid = g_guest_tid.load(std::memory_order_acquire);
    if (tid == 0) return false;
#ifdef _WIN32
    return GetCurrentThreadId() == tid;
#else
    return false;
#endif
}

void NotifyGuestExit(uint32_t exit_code) {
    g_guest_exit_code.store(exit_code, std::memory_order_release);
    g_guest_exited.store(true, std::memory_order_release);
}

bool HasGuestExited(uint32_t* out_code) {
    if (!g_guest_exited.load(std::memory_order_acquire)) return false;
    if (out_code) *out_code = g_guest_exit_code.load(std::memory_order_acquire);
    return true;
}

} // namespace platform

// platform/hle_registry.h — registry of HLE-reimplemented console libraries
// and optional guest runtime shims (kernelx, xgameruntime, xcrdapi, d3d12_xs,
// plus safe Win32 CRT/OS interception for loaded guest PEs).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace platform {

struct RuntimeConfig {
    std::string game_dir;
    std::string pso_cache_dir = "pso-cache";
    std::string log_dir;
    std::string guest_exe_path;
    std::string guest_cmdline;
    uint64_t    guest_image_base = 0;
    uint32_t    guest_image_size = 0;
};

// Register the console module buckets without populating runtime shims.
// Preserved for early bring-up tests (smoke.exe) that assert unresolved misses.
void RegisterHleModules();

// Register full clean-room runtime exports across kernelx, xgameruntime,
// xcrdapi, d3d12_xs, and guest-safe KERNEL32 CRT/OS shims.
void RegisterRuntimeShims(const RuntimeConfig& cfg = {});

// Release stateful runtime subsystems (persistent D3D12.X context, mounts, etc.).
void ShutdownRuntimeShims();

// True if `module` is an HLE-handled library.
bool HasHleModule(std::string_view module);

// Resolve one export of an HLE module to our implementation, or null if not
// implemented yet (the caller then routes it to a logging stub thunk).
void* LookupHle(std::string_view module, std::string_view name, uint16_t ordinal);

// Register one HLE export into a module bucket (creating it if needed).
void RegisterHleExport(std::string_view module, std::string_view name, void* fn);
void RegisterHleOrdinal(std::string_view module, uint16_t ordinal, void* fn);

// Query the active runtime configuration.
const RuntimeConfig& GetRuntimeConfig();

// Optional callback registered by loader::LoadAndRun so HLE GetProcAddress can
// also resolve exports inside loaded guest DLLs.
using GuestExportResolverFn = void* (*)(void* ctx, std::string_view module,
                                        std::string_view name, uint16_t ordinal);
void SetGuestExportResolver(GuestExportResolverFn fn, void* ctx);
void* ResolveGuestExport(std::string_view module, std::string_view name, uint16_t ordinal);

using GuestModuleResolverFn = void* (*)(void* ctx, std::string_view module);
void SetGuestModuleResolver(GuestModuleResolverFn fn, void* ctx);
void* ResolveGuestModuleBase(std::string_view module);

using GuestAddrLookupFn = void* (*)(void* ctx, const void* addr, std::string* out_name);
void SetGuestAddrLookup(GuestAddrLookupFn fn, void* ctx);
void* ResolveGuestModuleBaseByAddress(const void* addr, std::string* out_name = nullptr);

using GuestThreadInitFn = void (*)(void* ctx);
void SetGuestThreadInitHook(GuestThreadInitFn fn, void* ctx);
void InvokeGuestThreadInitHook();
void SetGuestTlsSyncHook(GuestThreadInitFn fn, void* ctx);
void InvokeGuestTlsSyncHook();

#ifdef _WIN32
using GuestCrashFilterFn = long (*)(void* exception_pointers, void* ctx);
void SetGuestCrashFilter(GuestCrashFilterFn fn, void* ctx);
long InvokeGuestCrashFilter(void* exception_pointers);
#endif

// Optional runtime hook called by BindImportsEx before HostDll GetProcAddress
// so CRT exit() / _exit() return cleanly from the guest worker thread.
void* LookupHostOverride(std::string_view module, std::string_view name);

// Cooperative guest exit coordination: ExitProcess on the guest worker thread
// stores the exit code and exits the worker thread cleanly without killing host.
void BeginGuestThread(uint32_t os_thread_id);
void EndGuestThread();
bool IsGuestWorkerThread();
void NotifyGuestExit(uint32_t exit_code);
bool HasGuestExited(uint32_t* out_code);

// Internal subsystem registration hooks (implemented in hle_*.cpp).
void RegisterKernelxAndWin32Shims();
void RegisterD3D12XsShims();
void RegisterDxgiProxyShims();
void ShutdownD3D12Xs();
void RegisterGdkAndAudioShims();
void ShutdownGdkAndAudioShims();
void QueryHostCpuAndRam(double* out_cpu_pct, uint64_t* out_rss_bytes);
void DumpCrashDiagnostics(const uint64_t* addrs, size_t count);
void TraceImportCall(const char* tag, const void* caller);

} // namespace platform

// platform/hle_kernelx.cpp — Clean-room HLE shims for kernelx, xgameruntime,
// xcrdapi (DirectStorage over VFS), and safe guest KERNEL32 CRT/OS forwarding.
#include "platform/hle_registry.h"
#include "platform/perf_monitor.h"
#include "platform/xbsx_abi.h"
#include "memory/residency.h"
#include "observability/trace.h"
#include "vfs/vfs.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

namespace platform {
namespace {

std::mutex g_xmem_mu;
std::unordered_map<void*, memory::AllocId> g_xmem_allocs;

struct XStorageFileObj {
    vfs::Handle handle = vfs::kInvalid;
    uint64_t    size = 0;
};

bool IsConsolePrefixedPath(const char* p) {
    if (!p || !p[0] || p[1] != ':') return false;
    const char d = (p[0] >= 'a' && p[0] <= 'z') ? char(p[0] - 'a' + 'A') : p[0];
    return d == 'G' || d == 'D' || d == 'S' || d == 'T';
}

std::string WideToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (need <= 1) return {};
    std::wstring out(static_cast<size_t>(need - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), need);
    return out;
}

// ============================================================================
// kernelx.dll — Console memory + VFS + Win32 kernel equivalents
// ============================================================================

void* WINAPI Hle_XMemAlloc(SIZE_T size, uint64_t attributes) {
    (void)attributes;
    if (size == 0) size = 4096;
    memory::AllocDesc desc{};
    desc.size = size;
    desc.alignment = 4096;
    desc.gpu_visible = true;
    desc.cpu_writable = true;
    desc.cpu_readable = true;
    desc.tag = "xmem";
    const memory::AllocId id = memory::Allocate(desc);
    if (id == memory::kInvalidAlloc) return nullptr;
    void* ptr = memory::CpuPtr(id);
    if (!ptr) {
        memory::Free(id);
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(g_xmem_mu);
    g_xmem_allocs[ptr] = id;
    return ptr;
}

void WINAPI Hle_XMemFree(void* ptr, uint64_t attributes) {
    (void)attributes;
    if (!ptr) return;
    memory::AllocId id = memory::kInvalidAlloc;
    {
        std::lock_guard<std::mutex> lk(g_xmem_mu);
        auto it = g_xmem_allocs.find(ptr);
        if (it != g_xmem_allocs.end()) {
            id = it->second;
            g_xmem_allocs.erase(it);
        }
    }
    if (id != memory::kInvalidAlloc) memory::Free(id);
}

void WINAPI Hle_XMemQueryStats(XbsxMemoryStats* out) {
    if (!out) return;
    const auto b = memory::QueryBudget();
    {
        std::lock_guard<std::mutex> lk(g_xmem_mu);
        out->alloc_count = g_xmem_allocs.size();
    }
    out->system_bytes = b.system_used;
    out->vram_bytes = b.vram_used;
    out->gpu_va_next = 0;
}

DWORD NormalizeWin32Protect(DWORD protect, bool commit_phase) {
    DWORD base = protect & 0xFFu;
    DWORD clean_base = PAGE_READWRITE;
    // If exactly one standard Win32 PAGE_* bit is set, preserve it directly;
    // otherwise resolve multi-bit / Xbox-extended masks cleanly.
    if (base != 0 && (base & (base - 1u)) == 0u &&
        (base & (PAGE_NOACCESS | PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                 PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                 PAGE_EXECUTE_WRITECOPY)) != 0u) {
        clean_base = base;
    } else if (base & PAGE_EXECUTE_READWRITE) {
        clean_base = PAGE_EXECUTE_READWRITE;
    } else if ((base & PAGE_EXECUTE_READ) && (base & PAGE_READWRITE)) {
        clean_base = PAGE_EXECUTE_READWRITE;
    } else if (base & PAGE_READWRITE) {
        clean_base = PAGE_READWRITE;
    } else if (base & PAGE_READONLY) {
        clean_base = PAGE_READONLY;
    } else if (base & PAGE_NOACCESS) {
        clean_base = PAGE_NOACCESS;
    } else if (base & PAGE_EXECUTE_READ) {
        clean_base = PAGE_EXECUTE_READ;
    } else if (base & PAGE_EXECUTE) {
        clean_base = PAGE_EXECUTE_READWRITE;
    }

    DWORD win_prot = clean_base;
    if (commit_phase) {
        win_prot |= (protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE));
    }
    return win_prot;
}

void* SanitizeAndVirtualAlloc(void* addr, SIZE_T size, DWORD alloc_type, DWORD protect, const char* tag) {
    constexpr DWORD kAllowedAlloc =
        MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN | MEM_WRITE_WATCH;
    DWORD win_alloc = alloc_type & kAllowedAlloc;
    if (win_alloc == 0) win_alloc = MEM_RESERVE | MEM_COMMIT;
    if (!addr && (win_alloc & MEM_COMMIT) && !(win_alloc & MEM_RESERVE)) {
        win_alloc |= MEM_RESERVE;
    }

    const DWORD win_prot = NormalizeWin32Protect(protect, (win_alloc & MEM_COMMIT) != 0);

    void* p = ::VirtualAlloc(addr, size, win_alloc, win_prot);
    if (!p && addr && (win_alloc == MEM_COMMIT)) {
        p = ::VirtualAlloc(addr, size, MEM_RESERVE | MEM_COMMIT, win_prot);
    }
    const DWORD err = p ? 0u : ::GetLastError();
    if (!p || size >= (64ull * 1024ull * 1024ull)) {
        OBS_INFO("xmem", "%s(addr=%p size=0x%llx rawType=0x%lx->0x%lx rawProt=0x%lx->0x%lx) -> %p (err=%lu)",
                 tag, addr, static_cast<unsigned long long>(size),
                 static_cast<unsigned long>(alloc_type), static_cast<unsigned long>(win_alloc),
                 static_cast<unsigned long>(protect), static_cast<unsigned long>(win_prot),
                 p, static_cast<unsigned long>(err));
    }
    return p;
}

BOOL WINAPI Hle_VirtualProtect(void* addr, SIZE_T size, DWORD new_prot, DWORD* old_prot) {
    DWORD dummy_old = 0;
    DWORD* op = old_prot ? old_prot : &dummy_old;
    if (::VirtualProtect(addr, size, new_prot, op)) return TRUE;
    if (::GetLastError() == ERROR_INVALID_PARAMETER) {
        const DWORD clean_prot = NormalizeWin32Protect(new_prot, true);
        const BOOL ok = ::VirtualProtect(addr, size, clean_prot, op);
        if (!ok) {
            OBS_WARN("xmem", "VirtualProtectFallback(addr=%p size=0x%llx rawProt=0x%lx->0x%lx) failed err=%lu",
                     addr, static_cast<unsigned long long>(size),
                     static_cast<unsigned long>(new_prot), static_cast<unsigned long>(clean_prot),
                     static_cast<unsigned long>(::GetLastError()));
        }
        return ok;
    }
    return FALSE;
}

void* WINAPI Hle_XMemVirtualAlloc(void* addr, SIZE_T size, DWORD alloc_type, DWORD protect, uint64_t xmem_flags) {
    (void)xmem_flags;
    // XMemVirtualAlloc takes Xbox protection flags (e.g., 0x21, 0x03, 0x183) where
    // bits like 0x100 / 0x80 / 0x03 denote CPU/GPU RW & cacheability, NOT Win32
    // PAGE_GUARD (0x100) or PAGE_READONLY. Commit memory as PAGE_READWRITE cleanly
    // (preserving execute or explicit PAGE_NOACCESS reservations).
    DWORD mapped_prot = PAGE_READWRITE;
    if (protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_READ || protect == PAGE_EXECUTE) {
        mapped_prot = protect;
    } else if (protect == PAGE_NOACCESS && (alloc_type & MEM_RESERVE) && !(alloc_type & MEM_COMMIT)) {
        mapped_prot = PAGE_NOACCESS;
    }
    return SanitizeAndVirtualAlloc(addr, size, alloc_type, mapped_prot, "XMemVirtualAlloc");
}

void* WINAPI Hle_VirtualAlloc(void* addr, SIZE_T size, DWORD alloc_type, DWORD protect) {
    void* p = ::VirtualAlloc(addr, size, alloc_type, protect);
    if (p) return p;
    if (::GetLastError() == ERROR_INVALID_PARAMETER) {
        return SanitizeAndVirtualAlloc(addr, size, alloc_type, protect, "VirtualAllocFallback");
    }
    return nullptr;
}

BOOL WINAPI Hle_XMemVirtualFree(void* addr, SIZE_T size, DWORD free_type, uint64_t xmem_flags) {
    (void)xmem_flags;
    return ::VirtualFree(addr, size, free_type);
}

SIZE_T WINAPI Hle_XMemVirtualQuery(const void* addr, MEMORY_BASIC_INFORMATION* buf, SIZE_T len) {
    return ::VirtualQuery(addr, buf, len);
}

std::mutex g_phys_mu;
std::unordered_map<ULONG_PTR, SIZE_T> g_phys_pages;
ULONG_PTR g_next_phys_pfn = 0x100000ULL;

BOOL WINAPI Hle_XMemAllocatePhysicalPages(DWORD flags, SIZE_T* num_pages, ULONG_PTR* page_array) {
    (void)flags;
    if (!num_pages || !page_array) return FALSE;
    std::lock_guard<std::mutex> lk(g_phys_mu);
    const SIZE_T n = *num_pages;
    for (SIZE_T i = 0; i < n; ++i) {
        page_array[i] = g_next_phys_pfn++;
    }
    if (n > 0) g_phys_pages[page_array[0]] = n;
    return TRUE;
}

BOOL WINAPI Hle_XMemFreePhysicalPages(DWORD flags, SIZE_T num_pages, const ULONG_PTR* page_array) {
    (void)flags; (void)num_pages;
    if (!page_array) return TRUE;
    std::lock_guard<std::mutex> lk(g_phys_mu);
    if (num_pages > 0) g_phys_pages.erase(page_array[0]);
    return TRUE;
}

void* WINAPI Hle_XMemMapPhysicalPages(void* va, SIZE_T num_pages, const ULONG_PTR* page_array) {
    const SIZE_T bytes = num_pages * 65536ull;
    if (!page_array) {
        if (va && bytes > 0) ::VirtualFree(va, bytes, MEM_DECOMMIT);
        return va;
    }
    void* p = ::VirtualAlloc(va, bytes, va ? MEM_COMMIT : (MEM_RESERVE | MEM_COMMIT), PAGE_READWRITE);
    if (!p && va) {
        p = ::VirtualAlloc(va, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    return p;
}

BOOL WINAPI Hle_XMemUnmapPhysicalPages(void* va, SIZE_T num_pages) {
    if (!va || num_pages == 0) return TRUE;
    return ::VirtualFree(va, num_pages * 65536ull, MEM_DECOMMIT);
}

BOOL WINAPI Hle_XMemGetWorkingSetStatistics(void* stats) {
    if (stats) std::memset(stats, 0, 64);
    return TRUE;
}

BOOL WINAPI Hle_XMemIsToolsMemAvailable() {
    return FALSE;
}

HRESULT WINAPI Hle_XMemTransferMemory(void* dst, const void* src, SIZE_T bytes) {
    if (dst && src && bytes > 0) std::memcpy(dst, src, bytes);
    return S_OK;
}

std::atomic<uint64_t> g_psm_cookie{1};
DWORD WINAPI Hle_RegisterAppNotify(void* cb, void* ctx, void** out_reg) {
    (void)cb; (void)ctx;
    if (out_reg) *out_reg = reinterpret_cast<void*>(static_cast<uintptr_t>(g_psm_cookie.fetch_add(1)));
    return ERROR_SUCCESS;
}

void WINAPI Hle_UnregisterAppNotify(void* reg) {
    (void)reg;
}

void WINAPI Hle_XSysQueryHostStats(double* out_cpu_pct, uint64_t* out_rss_bytes) {
    QueryHostCpuAndRam(out_cpu_pct, out_rss_bytes);
}

// ============================================================================
// xgameruntime.dll — Title lifecycle & console query shims
// ============================================================================

std::atomic<bool> g_runtime_inited{false};

HRESULT WINAPI Hle_XGameRuntimeInitialize() {
    g_runtime_inited.store(true, std::memory_order_release);
    OBS_INFO("platform", "HLE XGameRuntimeInitialize -> S_OK");
    return S_OK;
}

void WINAPI Hle_XGameRuntimeUninitialize() {
    g_runtime_inited.store(false, std::memory_order_release);
    OBS_INFO("platform", "HLE XGameRuntimeUninitialize");
}

uint32_t WINAPI Hle_XSystemGetConsoleType() {
    // 5 = Series X profile identifier (clean-room constant).
    return 5u;
}

// ============================================================================
// xcrdapi.dll — Clean-room DirectStorage over VFS + write-watched memory
// ============================================================================

HRESULT WINAPI Hle_DStorageSetConfiguration(const void* cfg) {
    (void)cfg;
    return S_OK;
}

HRESULT WINAPI Hle_XStorageOpenFile(const char* console_path, void** out_file, uint64_t* out_size) {
    if (!console_path || !out_file) return E_INVALIDARG;
    const vfs::Handle h = vfs::Open(console_path, vfs::OpenMode::Read);
    if (h == vfs::kInvalid) {
        OBS_WARN("vfs", "XStorageOpenFile failed: %s", console_path);
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    auto* f = new XStorageFileObj{};
    f->handle = h;
    f->size = vfs::Size(h);
    *out_file = f;
    if (out_size) *out_size = f->size;
    return S_OK;
}

HRESULT WINAPI Hle_XStorageRead(void* file, uint64_t offset, void* dst, uint32_t bytes) {
    auto* f = static_cast<XStorageFileObj*>(file);
    if (!f || !dst) return E_INVALIDARG;
    const size_t got = vfs::ReadAt(f->handle, offset, dst, bytes);
    if (got > 0) perf::RecordVfsReadBytes(got);
    return (got == bytes) ? S_OK : HRESULT_FROM_WIN32(ERROR_READ_FAULT);
}

void WINAPI Hle_XStorageCloseFile(void* file) {
    auto* f = static_cast<XStorageFileObj*>(file);
    if (!f) return;
    vfs::Close(f->handle);
    delete f;
}

// ============================================================================
// KERNEL32.dll — Guest-safe Win32 CRT/OS interception + passthroughs
// ============================================================================

void WINAPI Hle_ExitProcess(UINT code) {
    OBS_INFO("platform", "HLE ExitProcess(%u) intercepted (guest_worker=%d)",
             code, IsGuestWorkerThread() ? 1 : 0);
    NotifyGuestExit(code);
    if (IsGuestWorkerThread()) {
        ::ExitThread(code);
    }
    ::ExitProcess(code);
}

void __cdecl Hle_CrtExit(int code) {
    OBS_INFO("platform", "HLE CRT exit(%d) intercepted (guest_worker=%d)",
             code, IsGuestWorkerThread() ? 1 : 0);
    std::fflush(nullptr);
    NotifyGuestExit(static_cast<uint32_t>(code));
    if (IsGuestWorkerThread()) {
        ::ExitThread(static_cast<DWORD>(code));
    }
    ::exit(code);
}

HMODULE WINAPI Hle_GetModuleHandleA(LPCSTR lpModuleName) {
    if (!lpModuleName) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) return reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
    }
    return ::GetModuleHandleA(lpModuleName);
}

HMODULE WINAPI Hle_GetModuleHandleW(LPCWSTR lpModuleName) {
    if (!lpModuleName) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) return reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
    }
    return ::GetModuleHandleW(lpModuleName);
}

BOOL WINAPI Hle_GetModuleHandleExA(DWORD dwFlags, LPCSTR lpModuleName, HMODULE* phModule) {
    if (!lpModuleName && !(dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) && phModule) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) {
            *phModule = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
            return TRUE;
        }
    }
    return ::GetModuleHandleExA(dwFlags, lpModuleName, phModule);
}

BOOL WINAPI Hle_GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule) {
    if (!lpModuleName && !(dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) && phModule) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) {
            *phModule = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
            return TRUE;
        }
    }
    return ::GetModuleHandleExW(dwFlags, lpModuleName, phModule);
}

DWORD WINAPI Hle_GetModuleFileNameA(HMODULE hModule, LPSTR lpFilename, DWORD nSize) {
    const auto base = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(GetRuntimeConfig().guest_image_base));
    if ((hModule == nullptr || (base != nullptr && hModule == base)) &&
        !GetRuntimeConfig().guest_exe_path.empty() && lpFilename && nSize > 0) {
        const std::string& p = GetRuntimeConfig().guest_exe_path;
        const size_t n = (p.size() < nSize - 1) ? p.size() : (nSize - 1);
        std::memcpy(lpFilename, p.data(), n);
        lpFilename[n] = '\0';
        return static_cast<DWORD>(n);
    }
    return ::GetModuleFileNameA(hModule, lpFilename, nSize);
}

DWORD WINAPI Hle_GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize) {
    const auto base = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(GetRuntimeConfig().guest_image_base));
    if ((hModule == nullptr || (base != nullptr && hModule == base)) &&
        !GetRuntimeConfig().guest_exe_path.empty() && lpFilename && nSize > 0) {
        const std::wstring w = Utf8ToWide(GetRuntimeConfig().guest_exe_path);
        const size_t n = (w.size() < nSize - 1) ? w.size() : (nSize - 1);
        std::memcpy(lpFilename, w.data(), n * sizeof(wchar_t));
        lpFilename[n] = L'\0';
        return static_cast<DWORD>(n);
    }
    return ::GetModuleFileNameW(hModule, lpFilename, nSize);
}

FARPROC WINAPI Hle_GetProcAddress(HMODULE hModule, LPCSTR lpProcName) {
    if (lpProcName && reinterpret_cast<uintptr_t>(lpProcName) > 0xFFFFu) {
        // Check if caller requested a symbol from one of our guest modules or HLE modules.
        if (void* gfn = ResolveGuestExport({}, lpProcName, 0)) {
            return reinterpret_cast<FARPROC>(gfn);
        }
        for (const char* mod : {"kernelx.dll", "xgameruntime.dll", "xcrdapi.dll", "d3d12_xs.dll"}) {
            if (void* hfn = LookupHle(mod, lpProcName, 0)) {
                return reinterpret_cast<FARPROC>(hfn);
            }
        }
    }
    return ::GetProcAddress(hModule, lpProcName);
}

HANDLE WINAPI Hle_CreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                              LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                              DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
                              HANDLE hTemplateFile) {
    if (lpFileName && IsConsolePrefixedPath(lpFileName)) {
        std::string host;
        if (vfs::Resolve(lpFileName, &host)) {
            if (dwDesiredAccess & GENERIC_WRITE) {
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(host).parent_path(), ec);
            }
            return ::CreateFileA(host.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                 dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }
    }
    return ::CreateFileA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                         dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

HANDLE WINAPI Hle_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                              LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                              DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
                              HANDLE hTemplateFile) {
    if (lpFileName) {
        const std::string utf8 = WideToUtf8(lpFileName);
        if (IsConsolePrefixedPath(utf8.c_str())) {
            std::string host;
            if (vfs::Resolve(utf8, &host)) {
                if (dwDesiredAccess & GENERIC_WRITE) {
                    std::error_code ec;
                    std::filesystem::create_directories(std::filesystem::path(host).parent_path(), ec);
                }
                const std::wstring whost = Utf8ToWide(host);
                return ::CreateFileW(whost.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                     dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
            }
        }
    }
    return ::CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                         dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

LPSTR WINAPI Hle_GetCommandLineA() {
    static std::string s_cmd_a;
    s_cmd_a = GetRuntimeConfig().guest_cmdline.empty() ? GetRuntimeConfig().guest_exe_path
                                                       : GetRuntimeConfig().guest_cmdline;
    if (s_cmd_a.empty()) return ::GetCommandLineA();
    return s_cmd_a.data();
}

LPWSTR WINAPI Hle_GetCommandLineW() {
    static std::wstring s_cmd_w;
    const std::string& src = GetRuntimeConfig().guest_cmdline.empty()
                                 ? GetRuntimeConfig().guest_exe_path
                                 : GetRuntimeConfig().guest_cmdline;
    if (src.empty()) return ::GetCommandLineW();
    s_cmd_w = Utf8ToWide(src);
    return s_cmd_w.data();
}

void RegisterHostKernelForwards() {
    HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;

    static const char* const kForwards[] = {
        "AcquireSRWLockExclusive",
        "AcquireSRWLockShared",
        "AreFileApisANSI",
        "CloseHandle",
        "CompareStringEx",
        "CompareStringW",
        "CreateDirectoryW",
        "CreateEventA",
        "CreateEventExW",
        "CreateEventW",
        "CreateFileMappingW",
        "CreateMutexW",
        "CreateSemaphoreW",
        "CreateThread",
        "DecodePointer",
        "DeleteCriticalSection",
        "DeleteFileW",
        "DuplicateHandle",
        "EncodePointer",
        "EnterCriticalSection",
        "EnumSystemLocalesW",
        "ExitThread",
        "FindClose",
        "FindFirstFileExW",
        "FindNextFileW",
        "FlsAlloc",
        "FlsFree",
        "FlsGetValue",
        "FlsSetValue",
        "FlushFileBuffers",
        "FormatMessageW",
        "FreeEnvironmentStringsW",
        "FreeLibrary",
        "FreeLibraryAndExitThread",
        "GetACP",
        "GetCPInfo",
        "GetConsoleMode",
        "GetConsoleOutputCP",
        "GetCurrentDirectoryW",
        "GetCurrentProcess",
        "GetCurrentProcessId",
        "GetCurrentThread",
        "GetCurrentThreadId",
        "GetDateFormatW",
        "GetEnvironmentStringsW",
        "GetEnvironmentVariableW",
        "GetExitCodeThread",
        "GetFileAttributesExW",
        "GetFileInformationByHandle",
        "GetFileSizeEx",
        "GetFileType",
        "GetFullPathNameW",
        "GetLastError",
        "GetLocaleInfoW",
        "GetModuleHandleA",
        "GetNativeSystemInfo",
        "GetOEMCP",
        "GetProcessHeap",
        "GetStartupInfoW",
        "GetStdHandle",
        "GetStringTypeW",
        "GetSystemDirectoryW",
        "GetSystemInfo",
        "GetSystemTimeAsFileTime",
        "GetSystemTimePreciseAsFileTime",
        "GetTempPathW",
        "GetTickCount64",
        "GetTimeFormatW",
        "GetTimeZoneInformation",
        "GetUserDefaultLCID",
        "GlobalMemoryStatusEx",
        "HeapAlloc",
        "HeapCreate",
        "HeapDestroy",
        "HeapFree",
        "HeapReAlloc",
        "HeapSize",
        "InitializeConditionVariable",
        "InitializeCriticalSection",
        "InitializeCriticalSectionAndSpinCount",
        "InitializeCriticalSectionEx",
        "InitializeSListHead",
        "InitializeSRWLock",
        "InterlockedFlushSList",
        "InterlockedPopEntrySList",
        "InterlockedPushEntrySList",
        "IsDebuggerPresent",
        "IsProcessorFeaturePresent",
        "IsValidCodePage",
        "IsValidLocale",
        "LCMapStringEx",
        "LCMapStringW",
        "LeaveCriticalSection",
        "LoadLibraryA",
        "LoadLibraryExA",
        "LoadLibraryExW",
        "LoadLibraryW",
        "LocaleNameToLCID",
        "MapViewOfFile",
        "MultiByteToWideChar",
        "OutputDebugStringA",
        "OutputDebugStringW",
        "QueryPerformanceCounter",
        "QueryPerformanceFrequency",
        "RaiseException",
        "ReadConsoleW",
        "ReadFile",
        "ReleaseMutex",
        "ReleaseSRWLockExclusive",
        "ReleaseSRWLockShared",
        "ReleaseSemaphore",
        "ResetEvent",
        "ResumeThread",
        "RtlCaptureContext",
        "RtlLookupFunctionEntry",
        "RtlPcToFileHeader",
        "RtlUnwindEx",
        "RtlVirtualUnwind",
        "SetConsoleCtrlHandler",
        "SetEndOfFile",
        "SetEnvironmentVariableW",
        "SetErrorMode",
        "SetEvent",
        "SetFilePointerEx",
        "SetLastError",
        "SetStdHandle",
        "SetThreadPriority",
        "SetUnhandledExceptionFilter",
        "Sleep",
        "SleepConditionVariableCS",
        "SleepConditionVariableSRW",
        "SwitchToThread",
        "TerminateProcess",
        "TlsAlloc",
        "TlsFree",
        "TlsGetValue",
        "TlsSetValue",
        "TryEnterCriticalSection",
        "UnhandledExceptionFilter",
        "UnmapViewOfFile",
        "VirtualAlloc",
        "VirtualFree",
        "VirtualProtect",
        "VirtualQuery",
        "WaitForMultipleObjects",
        "WaitForMultipleObjectsEx",
        "WaitForSingleObject",
        "WaitForSingleObjectEx",
        "WakeAllConditionVariable",
        "WakeConditionVariable",
        "WideCharToMultiByte",
        "WriteConsoleA",
        "WriteConsoleW",
        "WriteFile",
    };

    for (const char* sym : kForwards) {
        if (FARPROC p = ::GetProcAddress(k32, sym)) {
            void* vp = reinterpret_cast<void*>(p);
            RegisterHleExport("kernel32.dll", sym, vp);
            RegisterHleExport("kernelbase.dll", sym, vp);
            RegisterHleExport("kernelx.dll", sym, vp);
        }
    }

    // Override guest-aware KERNEL32/kernelbase/kernelx entrypoints.
    for (const char* mod : {"kernel32.dll", "kernelbase.dll", "kernelx.dll"}) {
        RegisterHleExport(mod, "ExitProcess", reinterpret_cast<void*>(&Hle_ExitProcess));
        RegisterHleExport(mod, "GetModuleHandleA", reinterpret_cast<void*>(&Hle_GetModuleHandleA));
        RegisterHleExport(mod, "GetModuleHandleW", reinterpret_cast<void*>(&Hle_GetModuleHandleW));
        RegisterHleExport(mod, "GetModuleHandleExA", reinterpret_cast<void*>(&Hle_GetModuleHandleExA));
        RegisterHleExport(mod, "GetModuleHandleExW", reinterpret_cast<void*>(&Hle_GetModuleHandleExW));
        RegisterHleExport(mod, "GetModuleFileNameA", reinterpret_cast<void*>(&Hle_GetModuleFileNameA));
        RegisterHleExport(mod, "GetModuleFileNameW", reinterpret_cast<void*>(&Hle_GetModuleFileNameW));
        RegisterHleExport(mod, "GetProcAddress", reinterpret_cast<void*>(&Hle_GetProcAddress));
        RegisterHleExport(mod, "CreateFileA", reinterpret_cast<void*>(&Hle_CreateFileA));
        RegisterHleExport(mod, "CreateFileW", reinterpret_cast<void*>(&Hle_CreateFileW));
        RegisterHleExport(mod, "GetCommandLineA", reinterpret_cast<void*>(&Hle_GetCommandLineA));
        RegisterHleExport(mod, "GetCommandLineW", reinterpret_cast<void*>(&Hle_GetCommandLineW));
    }
}

} // namespace

void QueryHostCpuAndRam(double* out_cpu_pct, uint64_t* out_rss_bytes) {
    static std::mutex s_cpu_mu;
    static uint64_t s_prev_idle = 0, s_prev_kern = 0, s_prev_user = 0;
    static auto s_prev_tp = std::chrono::steady_clock::time_point{};
    static double s_last_pct = 0.0;

    if (out_cpu_pct) {
        std::lock_guard<std::mutex> lk(s_cpu_mu);
        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms = (s_prev_tp.time_since_epoch().count() > 0)
                                      ? std::chrono::duration<double, std::milli>(now - s_prev_tp).count()
                                      : 1000.0;
        if (elapsed_ms >= 100.0) {
            FILETIME ft_idle{}, ft_kern{}, ft_user{};
            if (::GetSystemTimes(&ft_idle, &ft_kern, &ft_user)) {
                auto ft2u64 = [](const FILETIME& ft) -> uint64_t {
                    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
                };
                const uint64_t idle = ft2u64(ft_idle);
                const uint64_t kern = ft2u64(ft_kern);
                const uint64_t user = ft2u64(ft_user);
                if (s_prev_kern != 0 || s_prev_user != 0) {
                    const uint64_t d_idle = idle - s_prev_idle;
                    const uint64_t d_tot = (kern - s_prev_kern) + (user - s_prev_user);
                    if (d_tot > 0 && d_tot >= d_idle) {
                        s_last_pct = 100.0 * static_cast<double>(d_tot - d_idle) / static_cast<double>(d_tot);
                    }
                }
                s_prev_idle = idle;
                s_prev_kern = kern;
                s_prev_user = user;
                s_prev_tp = now;
            }
        }
        *out_cpu_pct = s_last_pct;
    }
    if (out_rss_bytes) {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        if (::K32GetProcessMemoryInfo(::GetCurrentProcess(),
                                    reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                    sizeof(pmc))) {
            *out_rss_bytes = static_cast<uint64_t>(pmc.WorkingSetSize);
        }
    }
}

void RegisterKernelxAndWin32Shims() {
    RegisterHostKernelForwards();

    // Wrap VirtualAlloc & VirtualProtect to sanitize Xbox-specific MEM_*/PAGE_* flags on fallback
    RegisterHleExport("kernel32.dll", "VirtualAlloc", reinterpret_cast<void*>(&Hle_VirtualAlloc));
    RegisterHleExport("kernelbase.dll", "VirtualAlloc", reinterpret_cast<void*>(&Hle_VirtualAlloc));
    RegisterHleExport("kernelx.dll", "VirtualAlloc", reinterpret_cast<void*>(&Hle_VirtualAlloc));
    RegisterHleExport("kernel32.dll", "VirtualProtect", reinterpret_cast<void*>(&Hle_VirtualProtect));
    RegisterHleExport("kernelbase.dll", "VirtualProtect", reinterpret_cast<void*>(&Hle_VirtualProtect));
    RegisterHleExport("kernelx.dll", "VirtualProtect", reinterpret_cast<void*>(&Hle_VirtualProtect));

    // Console kernelx & xmem.dll memory + telemetry APIs
    for (const char* mmod : {"kernelx.dll", "xmem.dll"}) {
        RegisterHleExport(mmod, "XMemAlloc", reinterpret_cast<void*>(&Hle_XMemAlloc));
        RegisterHleExport(mmod, "XMemFree", reinterpret_cast<void*>(&Hle_XMemFree));
        RegisterHleExport(mmod, "XMemAllocDefault", reinterpret_cast<void*>(&Hle_XMemAlloc));
        RegisterHleExport(mmod, "XMemFreeDefault", reinterpret_cast<void*>(&Hle_XMemFree));
        RegisterHleExport(mmod, "XMemVirtualAlloc", reinterpret_cast<void*>(&Hle_XMemVirtualAlloc));
        RegisterHleExport(mmod, "XMemVirtualFree", reinterpret_cast<void*>(&Hle_XMemVirtualFree));
        RegisterHleExport(mmod, "XMemVirtualQuery", reinterpret_cast<void*>(&Hle_XMemVirtualQuery));
        RegisterHleExport(mmod, "XMemAllocatePhysicalPages", reinterpret_cast<void*>(&Hle_XMemAllocatePhysicalPages));
        RegisterHleExport(mmod, "XMemFreePhysicalPages", reinterpret_cast<void*>(&Hle_XMemFreePhysicalPages));
        RegisterHleExport(mmod, "XMemMapPhysicalPages", reinterpret_cast<void*>(&Hle_XMemMapPhysicalPages));
        RegisterHleExport(mmod, "XMemMapPhysicalPagesScatter", reinterpret_cast<void*>(&Hle_XMemMapPhysicalPages));
        RegisterHleExport(mmod, "XMemUnmapPhysicalPages", reinterpret_cast<void*>(&Hle_XMemUnmapPhysicalPages));
        RegisterHleExport(mmod, "XMemGetWorkingSetStatistics", reinterpret_cast<void*>(&Hle_XMemGetWorkingSetStatistics));
        RegisterHleExport(mmod, "XMemIsToolsMemAvailable", reinterpret_cast<void*>(&Hle_XMemIsToolsMemAvailable));
        RegisterHleExport(mmod, "XMemTransferMemory", reinterpret_cast<void*>(&Hle_XMemTransferMemory));
    }
    RegisterHleExport("kernelx.dll", "XMemQueryStats", reinterpret_cast<void*>(&Hle_XMemQueryStats));
    RegisterHleExport("kernelx.dll", "XSysQueryHostStats", reinterpret_cast<void*>(&Hle_XSysQueryHostStats));
    RegisterHleExport("kernelx.dll", "RegisterAppStateChangeNotification", reinterpret_cast<void*>(&Hle_RegisterAppNotify));
    RegisterHleExport("kernelx.dll", "UnregisterAppStateChangeNotification", reinterpret_cast<void*>(&Hle_UnregisterAppNotify));
    RegisterHleExport("kernelx.dll", "RegisterAppConstrainedChangeNotification", reinterpret_cast<void*>(&Hle_RegisterAppNotify));
    RegisterHleExport("kernelx.dll", "UnregisterAppConstrainedChangeNotification", reinterpret_cast<void*>(&Hle_UnregisterAppNotify));

    // xgameruntime lifecycle (threaded XTaskQueue / XUser / XGameSave in hle_gdk_surfaces.cpp)
    RegisterHleExport("xgameruntime.dll", "XGameRuntimeInitialize", reinterpret_cast<void*>(&Hle_XGameRuntimeInitialize));
    RegisterHleExport("xgameruntime.dll", "XGameRuntimeInitializeWithOptions", reinterpret_cast<void*>(&Hle_XGameRuntimeInitialize));
    RegisterHleExport("xgameruntime.dll", "XGameRuntimeUninitialize", reinterpret_cast<void*>(&Hle_XGameRuntimeUninitialize));
    RegisterHleExport("xgameruntime.dll", "XSystemGetConsoleType", reinterpret_cast<void*>(&Hle_XSystemGetConsoleType));

    // xcrdapi (DirectStorage)
    RegisterHleExport("xcrdapi.dll", "DStorageSetConfiguration", reinterpret_cast<void*>(&Hle_DStorageSetConfiguration));
    RegisterHleExport("xcrdapi.dll", "XStorageOpenFile", reinterpret_cast<void*>(&Hle_XStorageOpenFile));
    RegisterHleExport("xcrdapi.dll", "XStorageRead", reinterpret_cast<void*>(&Hle_XStorageRead));
    RegisterHleExport("xcrdapi.dll", "XStorageCloseFile", reinterpret_cast<void*>(&Hle_XStorageCloseFile));
}

void* LookupHostOverride(std::string_view module, std::string_view name) {
    if (name.empty()) return nullptr;
    std::string m(module);
    for (char& c : m) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    const bool is_crt = (m.rfind("ucrtbase", 0) == 0 ||
                         m.rfind("api-ms-win-crt-runtime", 0) == 0);
    if (!is_crt) return nullptr;
    if (name == "exit" || name == "_exit" || name == "_Exit" || name == "quick_exit") {
        return reinterpret_cast<void*>(&Hle_CrtExit);
    }
    return nullptr;
}

} // namespace platform

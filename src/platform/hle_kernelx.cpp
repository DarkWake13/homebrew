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
#include <process.h>
#include <intrin.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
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

struct AllocTraceRec {
    uint64_t    ptr;
    uint64_t    size;
    uint64_t    caller;
    const char* kind;
};

struct HleCallRec {
    uint64_t caller;
    uint64_t arg0;
    uint64_t ret;
    char     tag[64];
};

constexpr size_t kAllocTraceCap = 8192;
constexpr size_t kHleCallCap = 1024;
SRWLOCK       g_diag_lock = SRWLOCK_INIT;
AllocTraceRec g_alloc_ring[kAllocTraceCap]{};
size_t        g_alloc_pos = 0;
HleCallRec    g_call_ring[kHleCallCap]{};
size_t        g_call_pos = 0;

void RecordAllocTrace(void* ptr, size_t sz, void* caller, const char* kind) {
    if (!ptr) return;
    ::AcquireSRWLockExclusive(&g_diag_lock);
    AllocTraceRec& r = g_alloc_ring[g_alloc_pos % kAllocTraceCap];
    r.ptr = reinterpret_cast<uint64_t>(ptr);
    r.size = static_cast<uint64_t>(sz);
    r.caller = reinterpret_cast<uint64_t>(caller);
    r.kind = kind;
    ++g_alloc_pos;
    ::ReleaseSRWLockExclusive(&g_diag_lock);
}

void RecordHleCallTrace(const char* kind, const char* detail, void* caller, uint64_t arg0, uint64_t ret) {
    char tmp[64];
    if (detail && *detail) {
        std::snprintf(tmp, sizeof(tmp), "%s:%s", kind ? kind : "", detail);
    } else {
        std::snprintf(tmp, sizeof(tmp), "%s", kind ? kind : "");
    }
    const uint64_t ca = reinterpret_cast<uint64_t>(caller);
    ::AcquireSRWLockExclusive(&g_diag_lock);
    if (g_call_pos >= 2) {
        const HleCallRec& prev1 = g_call_ring[(g_call_pos - 1) % kHleCallCap];
        const HleCallRec& prev2 = g_call_ring[(g_call_pos - 2) % kHleCallCap];
        if ((prev1.caller == ca && std::strcmp(prev1.tag, tmp) == 0) ||
            (prev2.caller == ca && std::strcmp(prev2.tag, tmp) == 0)) {
            ::ReleaseSRWLockExclusive(&g_diag_lock);
            return;
        }
    }
    HleCallRec& c = g_call_ring[g_call_pos % kHleCallCap];
    c.caller = ca;
    c.arg0 = arg0;
    c.ret = ret;
    std::memcpy(c.tag, tmp, sizeof(c.tag));
    ++g_call_pos;
    ::ReleaseSRWLockExclusive(&g_diag_lock);
}

void RawErrPrintf(const char* fmt, ...) {
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (static_cast<size_t>(n) > sizeof(buf) - 2) n = static_cast<int>(sizeof(buf) - 2);
    buf[n++] = '\n';
    DWORD wr = 0;
    ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &wr, nullptr);
}

constexpr size_t kPageHeapSlots = 32768;
struct PageHeapSlot {
    uint64_t user_ptr;
    uint64_t alloc_base;
    uint64_t commit_bytes;
    uint64_t req_size;
    uint64_t caller;
    const char* kind;
    bool     freed;
};
PageHeapSlot g_ph_slots[kPageHeapSlots]{};
size_t       g_ph_used = 0;
SRWLOCK      g_ph_lock = SRWLOCK_INIT;

void* PhAlloc(size_t req_size, void* caller, const char* kind) {
    const size_t aligned = ((req_size ? req_size : 1u) + 15u) & ~size_t(15u);
    if (aligned > 1024u * 1024u) return nullptr;
    ::AcquireSRWLockExclusive(&g_ph_lock);
    const bool room = (g_ph_used < kPageHeapSlots);
    ::ReleaseSRWLockExclusive(&g_ph_lock);
    if (!room) return nullptr;

    const size_t commit_bytes = (aligned + 4095u) & ~size_t(4095u);
    auto* base = static_cast<uint8_t*>(
        ::VirtualAlloc(nullptr, commit_bytes + 4096u, MEM_RESERVE, PAGE_NOACCESS));
    if (!base) return nullptr;
    if (!::VirtualAlloc(base, commit_bytes, MEM_COMMIT, PAGE_READWRITE)) {
        ::VirtualFree(base, 0, MEM_RELEASE);
        return nullptr;
    }
    void* user = base + commit_bytes - aligned;
    ::AcquireSRWLockExclusive(&g_ph_lock);
    if (g_ph_used < kPageHeapSlots) {
        g_ph_slots[g_ph_used++] = PageHeapSlot{
            reinterpret_cast<uint64_t>(user),
            reinterpret_cast<uint64_t>(base),
            static_cast<uint64_t>(commit_bytes),
            static_cast<uint64_t>(req_size),
            reinterpret_cast<uint64_t>(caller),
            kind,
            false};
    }
    ::ReleaseSRWLockExclusive(&g_ph_lock);
    RecordAllocTrace(user, req_size, caller, kind);
    return user;
}

bool PhLookup(const void* ptr, PageHeapSlot* out, bool mark_freed) {
    const uint64_t p = reinterpret_cast<uint64_t>(ptr);
    if (p < 0x10000ULL) return false;
    ::AcquireSRWLockExclusive(&g_ph_lock);
    for (size_t i = 0; i < g_ph_used; ++i) {
        if (g_ph_slots[i].user_ptr == p) {
            if (out) *out = g_ph_slots[i];
            if (mark_freed && !g_ph_slots[i].freed) {
                g_ph_slots[i].freed = true;
                DWORD old = 0;
                ::VirtualProtect(reinterpret_cast<void*>(g_ph_slots[i].alloc_base),
                                 static_cast<SIZE_T>(g_ph_slots[i].commit_bytes),
                                 PAGE_NOACCESS, &old);
            }
            ::ReleaseSRWLockExclusive(&g_ph_lock);
            return true;
        }
    }
    ::ReleaseSRWLockExclusive(&g_ph_lock);
    return false;
}

void* WINAPI Hle_HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes) {
    if (hHeap == ::GetProcessHeap()) {
        if (void* ph = PhAlloc(dwBytes, _ReturnAddress(), "HeapAlloc")) return ph;
    }
    void* p = ::HeapAlloc(hHeap, dwFlags, dwBytes);
    RecordAllocTrace(p, dwBytes, _ReturnAddress(), "HeapAlloc");
    return p;
}

void* WINAPI Hle_HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes) {
    PageHeapSlot old{};
    if (lpMem && PhLookup(lpMem, &old, false)) {
        void* np = PhAlloc(dwBytes, _ReturnAddress(), "HeapReAlloc");
        if (np) {
            const size_t cp = std::min<size_t>(static_cast<size_t>(old.req_size), dwBytes);
            if (cp > 0 && !old.freed) std::memcpy(np, lpMem, cp);
            PhLookup(lpMem, nullptr, true);
            return np;
        }
    }
    void* p = ::HeapReAlloc(hHeap, dwFlags, lpMem, dwBytes);
    RecordAllocTrace(p, dwBytes, _ReturnAddress(), "HeapReAlloc");
    return p;
}

BOOL WINAPI Hle_HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem) {
    if (lpMem && PhLookup(lpMem, nullptr, true)) return TRUE;
    return ::HeapFree(hHeap, dwFlags, lpMem);
}

SIZE_T WINAPI Hle_HeapSize(HANDLE hHeap, DWORD dwFlags, LPCVOID lpMem) {
    PageHeapSlot old{};
    if (lpMem && PhLookup(lpMem, &old, false)) return static_cast<SIZE_T>(old.req_size);
    return ::HeapSize(hHeap, dwFlags, lpMem);
}

void* __cdecl Hle_Malloc(size_t size) {
    if (void* ph = PhAlloc(size, _ReturnAddress(), "malloc")) return ph;
    void* p = std::malloc(size);
    RecordAllocTrace(p, size, _ReturnAddress(), "malloc");
    return p;
}

void* __cdecl Hle_Calloc(size_t count, size_t size) {
    const size_t total = count * size;
    if (void* ph = PhAlloc(total, _ReturnAddress(), "calloc")) return ph;
    void* p = std::calloc(count, size);
    RecordAllocTrace(p, total, _ReturnAddress(), "calloc");
    return p;
}

void* __cdecl Hle_Realloc(void* block, size_t size) {
    PageHeapSlot old{};
    if (block && PhLookup(block, &old, false)) {
        void* np = PhAlloc(size, _ReturnAddress(), "realloc");
        if (np) {
            const size_t cp = std::min<size_t>(static_cast<size_t>(old.req_size), size);
            if (cp > 0 && !old.freed) std::memcpy(np, block, cp);
            PhLookup(block, nullptr, true);
            return np;
        }
    }
    void* p = std::realloc(block, size);
    RecordAllocTrace(p, size, _ReturnAddress(), "realloc");
    return p;
}

void __cdecl Hle_Free(void* block) {
    if (block && PhLookup(block, nullptr, true)) return;
    std::free(block);
}

void* __cdecl Hle_MallocBase(size_t size) {
    if (void* ph = PhAlloc(size, _ReturnAddress(), "_malloc_base")) return ph;
    void* p = std::malloc(size);
    RecordAllocTrace(p, size, _ReturnAddress(), "_malloc_base");
    return p;
}

void* __cdecl Hle_CallocBase(size_t count, size_t size) {
    const size_t total = count * size;
    if (void* ph = PhAlloc(total, _ReturnAddress(), "_calloc_base")) return ph;
    void* p = std::calloc(count, size);
    RecordAllocTrace(p, total, _ReturnAddress(), "_calloc_base");
    return p;
}

void* __cdecl Hle_ReallocBase(void* block, size_t size) {
    PageHeapSlot old{};
    if (block && PhLookup(block, &old, false)) {
        void* np = PhAlloc(size, _ReturnAddress(), "_realloc_base");
        if (np) {
            const size_t cp = std::min<size_t>(static_cast<size_t>(old.req_size), size);
            if (cp > 0 && !old.freed) std::memcpy(np, block, cp);
            PhLookup(block, nullptr, true);
            return np;
        }
    }
    void* p = std::realloc(block, size);
    RecordAllocTrace(p, size, _ReturnAddress(), "_realloc_base");
    return p;
}

void __cdecl Hle_FreeBase(void* block) {
    if (block && PhLookup(block, nullptr, true)) return;
    std::free(block);
}

size_t __cdecl Hle_Msize(void* block) {
    PageHeapSlot old{};
    if (block && PhLookup(block, &old, false)) return static_cast<size_t>(old.req_size);
    return ::_msize(block);
}

void* __cdecl Hle_Recalloc(void* block, size_t count, size_t size) {
    const size_t nsz = count * size;
    PageHeapSlot old{};
    if (!block) return Hle_Calloc(count, size);
    if (PhLookup(block, &old, false)) {
        void* np = PhAlloc(nsz, _ReturnAddress(), "_recalloc");
        if (np) {
            const size_t cp = std::min<size_t>(static_cast<size_t>(old.req_size), nsz);
            if (cp > 0 && !old.freed) std::memcpy(np, block, cp);
            PhLookup(block, nullptr, true);
            return np;
        }
    }
    void* p = ::_recalloc(block, count, size);
    RecordAllocTrace(p, nsz, _ReturnAddress(), "_recalloc");
    return p;
}

DWORD WINAPI Hle_TlsAlloc() {
    const DWORD idx = ::TlsAlloc();
    RecordHleCallTrace("TlsAlloc", "", _ReturnAddress(), 0, idx);
    return idx;
}

DWORD WINAPI Hle_FlsAlloc(PFLS_CALLBACK_FUNCTION cb) {
    const DWORD idx = ::FlsAlloc(cb);
    RecordHleCallTrace("FlsAlloc", "", _ReturnAddress(), reinterpret_cast<uint64_t>(cb), idx);
    return idx;
}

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
    const std::lock_guard<std::mutex> lk(g_xmem_mu);
    g_xmem_allocs[ptr] = id;
    RecordAllocTrace(ptr, size, _ReturnAddress(), "XMemAlloc");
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

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);

VirtualAlloc2Fn GetVirtualAlloc2Fn() {
    static auto fn = reinterpret_cast<VirtualAlloc2Fn>(
        ::GetProcAddress(::GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
    return fn;
}

void* SanitizeAndVirtualAlloc(void* addr, SIZE_T size, DWORD alloc_type, DWORD protect, const char* tag) {
    constexpr DWORD kMemReservePlaceholder = 0x00040000u;
    constexpr DWORD kMemReplacePlaceholder = 0x00004000u;
    constexpr DWORD kAllowedAlloc =
        MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN | MEM_WRITE_WATCH;
    DWORD win_alloc = alloc_type & kAllowedAlloc;
    if (win_alloc == 0) win_alloc = MEM_RESERVE | MEM_COMMIT;
    if (!addr && (win_alloc & MEM_COMMIT) && !(win_alloc & MEM_RESERVE)) {
        win_alloc |= MEM_RESERVE;
    }

    const DWORD win_prot = NormalizeWin32Protect(protect, (win_alloc & MEM_COMMIT) != 0);

    void* p = nullptr;
    if (auto pVA2 = GetVirtualAlloc2Fn()) {
        if ((alloc_type & kMemReservePlaceholder) != 0) {
            p = pVA2(nullptr, addr, size, MEM_RESERVE | kMemReservePlaceholder, PAGE_NOACCESS, nullptr, 0);
        } else if ((alloc_type & kMemReplacePlaceholder) != 0) {
            DWORD rep_type = (win_alloc & (MEM_RESERVE | MEM_COMMIT)) | kMemReplacePlaceholder;
            if ((rep_type & MEM_RESERVE) == 0) rep_type |= MEM_RESERVE;
            p = pVA2(nullptr, addr, size, rep_type, win_prot, nullptr, 0);
        }
    }
    if (!p) {
        p = ::VirtualAlloc(addr, size, win_alloc, win_prot);
    }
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
    DWORD mapped_prot = PAGE_READWRITE;
    if (protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_READ || protect == PAGE_EXECUTE) {
        mapped_prot = protect;
    } else if (protect == PAGE_NOACCESS && (alloc_type & MEM_RESERVE) && !(alloc_type & MEM_COMMIT)) {
        mapped_prot = PAGE_NOACCESS;
    }
    void* p = SanitizeAndVirtualAlloc(addr, size, alloc_type, mapped_prot, "XMemVirtualAlloc");
    RecordHleCallTrace("XMemVA", "", _ReturnAddress(), size, reinterpret_cast<uint64_t>(p));
    return p;
}

void* WINAPI Hle_VirtualAlloc(void* addr, SIZE_T size, DWORD alloc_type, DWORD protect) {
    void* p = ::VirtualAlloc(addr, size, alloc_type, protect);
    if (!p && ::GetLastError() == ERROR_INVALID_PARAMETER) {
        p = SanitizeAndVirtualAlloc(addr, size, alloc_type, protect, "VirtualAllocFallback");
    }
    RecordHleCallTrace("VirtAlloc", "", _ReturnAddress(), size, reinterpret_cast<uint64_t>(p));
    return p;
}

HANDLE WINAPI Hle_HeapCreate(DWORD flOptions, SIZE_T dwInitialSize, SIZE_T dwMaximumSize) {
    HANDLE h = ::HeapCreate(flOptions, dwInitialSize, dwMaximumSize);
    RecordHleCallTrace("HeapCreate", "", _ReturnAddress(), dwInitialSize, reinterpret_cast<uint64_t>(h));
    return h;
}

HLOCAL WINAPI Hle_LocalAlloc(UINT uFlags, SIZE_T uBytes) {
    HLOCAL p = ::LocalAlloc(uFlags, uBytes);
    RecordHleCallTrace("LocalAlloc", "", _ReturnAddress(), uBytes, reinterpret_cast<uint64_t>(p));
    RecordAllocTrace(p, uBytes, _ReturnAddress(), "LocalAlloc");
    return p;
}

void WINAPI Hle_GetSystemInfo(LPSYSTEM_INFO lpSystemInfo) {
    ::GetSystemInfo(lpSystemInfo);
    RecordHleCallTrace("GetSysInfo", "", _ReturnAddress(), reinterpret_cast<uint64_t>(lpSystemInfo), 0);
}

void WINAPI Hle_GetNativeSystemInfo(LPSYSTEM_INFO lpSystemInfo) {
    ::GetNativeSystemInfo(lpSystemInfo);
    RecordHleCallTrace("GetNatSysInfo", "", _ReturnAddress(), reinterpret_cast<uint64_t>(lpSystemInfo), 0);
}

BOOL WINAPI Hle_GlobalMemoryStatusEx(LPMEMORYSTATUSEX lpBuffer) {
    const BOOL ok = ::GlobalMemoryStatusEx(lpBuffer);
    RecordHleCallTrace("GlobalMemStat", "", _ReturnAddress(), reinterpret_cast<uint64_t>(lpBuffer), ok);
    return ok;
}

SIZE_T WINAPI Hle_VirtualQuery(LPCVOID lpAddress, PMEMORY_BASIC_INFORMATION lpBuffer, SIZE_T dwLength) {
    const SIZE_T r = ::VirtualQuery(lpAddress, lpBuffer, dwLength);
    RecordHleCallTrace("VirtQuery", "", _ReturnAddress(), reinterpret_cast<uint64_t>(lpAddress), r);
    return r;
}

BOOL WINAPI Hle_VirtualFree(void* addr, SIZE_T size, DWORD free_type) {
    const BOOL ok = ::VirtualFree(addr, size, free_type);
    if (size == 0 || size >= (1024ull * 1024ull)) {
        OBS_INFO("xmem", "VirtualFree(addr=%p size=0x%llx type=0x%lx) -> %d (caller=%p)",
                 addr, static_cast<unsigned long long>(size),
                 static_cast<unsigned long>(free_type), ok, _ReturnAddress());
    }
    RecordHleCallTrace("VirtFree", "", _ReturnAddress(), reinterpret_cast<uint64_t>(addr), ok);
    return ok;
}

BOOL WINAPI Hle_XMemVirtualFree(void* addr, SIZE_T size, DWORD free_type, uint64_t xmem_flags) {
    (void)xmem_flags;
    const BOOL ok = ::VirtualFree(addr, size, free_type);
    if (size == 0 || size >= (1024ull * 1024ull)) {
        OBS_INFO("xmem", "XMemVirtualFree(addr=%p size=0x%llx type=0x%lx) -> %d",
                 addr, static_cast<unsigned long long>(size),
                 static_cast<unsigned long>(free_type), ok);
    }
    return ok;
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
        if (va && bytes > 0) {
            if (!::VirtualFree(va, bytes, MEM_DECOMMIT)) {
                ::VirtualFree(va, bytes, MEM_RELEASE | 0x2u);
            }
        }
        return va;
    }
    void* p = ::VirtualAlloc(va, bytes, va ? MEM_COMMIT : (MEM_RESERVE | MEM_COMMIT), PAGE_READWRITE);
    if (!p && va) {
        if (auto pVA2 = GetVirtualAlloc2Fn()) {
            p = pVA2(nullptr, va, bytes, MEM_RESERVE | MEM_COMMIT | 0x00004000u, PAGE_READWRITE, nullptr, 0);
        }
        if (!p) p = ::VirtualAlloc(va, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    OBS_INFO("xmem", "XMemMapPhysicalPages(va=%p pages=0x%llx) -> %p",
             va, static_cast<unsigned long long>(num_pages), p);
    return p;
}

void* WINAPI Hle_XMemMapPhysicalPagesScatter(void** va_array, SIZE_T num_pages, const ULONG_PTR* page_array) {
    if (!va_array || num_pages == 0) return nullptr;
    void* first_va = va_array[0];
    void* v1 = (num_pages > 1) ? va_array[1] : nullptr;
    size_t i = 0;
    size_t committed_runs = 0;
    auto commit_span = [&](void* base, SIZE_T span_pages) {
        const SIZE_T bytes = span_pages * 65536ull;
        if (!page_array) {
            if (!::VirtualFree(base, bytes, MEM_DECOMMIT)) {
                ::VirtualFree(base, bytes, MEM_RELEASE | 0x2u);
            }
            return true;
        }
        void* p = ::VirtualAlloc(base, bytes, MEM_COMMIT, PAGE_READWRITE);
        if (!p) {
            if (auto pVA2 = GetVirtualAlloc2Fn()) {
                p = pVA2(nullptr, base, bytes, MEM_RESERVE | MEM_COMMIT | 0x00004000u, PAGE_READWRITE, nullptr, 0);
            }
            if (!p) p = ::VirtualAlloc(base, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        }
        return p != nullptr;
    };
    while (i < num_pages) {
        uint8_t* start = static_cast<uint8_t*>(va_array[i]);
        SIZE_T run = 1;
        while (i + run < num_pages &&
               static_cast<uint8_t*>(va_array[i + run]) == start + run * 65536ull) {
            ++run;
        }
        if (start) {
            (void)commit_span(start, run);
            ++committed_runs;
        }
        i += run;
    }
    OBS_INFO("xmem", "XMemMapPhysicalPagesScatter(arr=%p pages=0x%llx va0=%p va1=%p runs=%zu) -> %p",
             static_cast<void*>(va_array), static_cast<unsigned long long>(num_pages),
             first_va, v1, committed_runs, first_va);
    return first_va;
}

BOOL WINAPI Hle_XMemUnmapPhysicalPages(void* va, SIZE_T num_pages) {
    if (!va || num_pages == 0) return TRUE;
    const SIZE_T bytes = num_pages * 65536ull;
    if (::VirtualFree(va, bytes, MEM_DECOMMIT)) return TRUE;
    return ::VirtualFree(va, bytes, MEM_RELEASE | 0x2u);
}

BOOL WINAPI Hle_XMemGetWorkingSetStatistics(void* stats) {
    RecordHleCallTrace("XMemWSStats", "", _ReturnAddress(), reinterpret_cast<uint64_t>(stats), 1);
    if (stats) std::memset(stats, 0, 64);
    return TRUE;
}

BOOL WINAPI Hle_XMemIsToolsMemAvailable() {
    RecordHleCallTrace("XMemToolsAvail", "", _ReturnAddress(), 0, 0);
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
    RecordHleCallTrace("RegAppNotify", "", _ReturnAddress(), reinterpret_cast<uint64_t>(cb), 0);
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
    RecordHleCallTrace("XSysConsoleType", "", _ReturnAddress(), 0, 5);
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

constexpr uintptr_t kHleModTagBase = 0x7FFE00000000ULL;
const char* const kHleModNames[] = {
    "kernelx.dll", "xgameruntime.dll", "xcrdapi.dll", "d3d12_xs.dll",
    "xmem.dll", "xg_xs.dll", "acphal.dll", "xapu.dll", "chad.dll",
    "gameinput.dll", "xaudio2_9.dll", "bink2w64.dll", "dxgi.dll",
};

std::string LowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return out;
}

HMODULE LookupSynthHleHandle(std::string_view name) {
    std::string n = LowerAscii(name);
    const size_t slash = n.find_last_of("\\/");
    if (slash != std::string::npos) n = n.substr(slash + 1);
    if (!n.empty() && n.find('.') == std::string::npos) n += ".dll";
    for (size_t i = 0; i < sizeof(kHleModNames) / sizeof(kHleModNames[0]); ++i) {
        if (n == kHleModNames[i]) {
            return reinterpret_cast<HMODULE>(kHleModTagBase + (i + 1u));
        }
    }
    return nullptr;
}

const char* ResolveSynthHleHandleName(HMODULE h) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(h);
    if (v > kHleModTagBase && v <= kHleModTagBase + (sizeof(kHleModNames) / sizeof(kHleModNames[0]))) {
        return kHleModNames[v - kHleModTagBase - 1u];
    }
    return nullptr;
}

HMODULE WINAPI Hle_GetModuleHandleA(LPCSTR lpModuleName) {
    HMODULE ret = nullptr;
    if (!lpModuleName) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) ret = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
    } else {
        if (void* gm = ResolveGuestModuleBase(lpModuleName)) ret = reinterpret_cast<HMODULE>(gm);
        else if (HMODULE hm = LookupSynthHleHandle(lpModuleName)) ret = hm;
    }
    if (!ret) ret = ::GetModuleHandleA(lpModuleName);
    RecordHleCallTrace("GetModA", lpModuleName ? lpModuleName : "<null>", _ReturnAddress(), 0, reinterpret_cast<uint64_t>(ret));
    return ret;
}

HMODULE WINAPI Hle_GetModuleHandleW(LPCWSTR lpModuleName) {
    HMODULE ret = nullptr;
    std::string u8;
    if (!lpModuleName) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) ret = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
    } else {
        u8 = WideToUtf8(lpModuleName);
        if (void* gm = ResolveGuestModuleBase(u8)) ret = reinterpret_cast<HMODULE>(gm);
        else if (HMODULE hm = LookupSynthHleHandle(u8)) ret = hm;
    }
    if (!ret) ret = ::GetModuleHandleW(lpModuleName);
    RecordHleCallTrace("GetModW", lpModuleName ? u8.c_str() : "<null>", _ReturnAddress(), 0, reinterpret_cast<uint64_t>(ret));
    return ret;
}

HMODULE WINAPI Hle_LoadLibraryA(LPCSTR lpLibFileName) {
    HMODULE ret = nullptr;
    if (lpLibFileName) {
        if (void* gm = ResolveGuestModuleBase(lpLibFileName)) ret = reinterpret_cast<HMODULE>(gm);
        else if (HMODULE hm = LookupSynthHleHandle(lpLibFileName)) ret = hm;
    }
    if (!ret) ret = ::LoadLibraryA(lpLibFileName);
    InvokeGuestTlsSyncHook();
    RecordHleCallTrace("LoadLibA", lpLibFileName ? lpLibFileName : "<null>", _ReturnAddress(), 0, reinterpret_cast<uint64_t>(ret));
    return ret;
}

HMODULE WINAPI Hle_LoadLibraryW(LPCWSTR lpLibFileName) {
    HMODULE ret = nullptr;
    std::string u8;
    if (lpLibFileName) {
        u8 = WideToUtf8(lpLibFileName);
        if (void* gm = ResolveGuestModuleBase(u8)) ret = reinterpret_cast<HMODULE>(gm);
        else if (HMODULE hm = LookupSynthHleHandle(u8)) ret = hm;
    }
    if (!ret) ret = ::LoadLibraryW(lpLibFileName);
    InvokeGuestTlsSyncHook();
    RecordHleCallTrace("LoadLibW", lpLibFileName ? u8.c_str() : "<null>", _ReturnAddress(), 0, reinterpret_cast<uint64_t>(ret));
    return ret;
}

HMODULE WINAPI Hle_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE ret = nullptr;
    if (lpLibFileName) {
        if (void* gm = ResolveGuestModuleBase(lpLibFileName)) ret = reinterpret_cast<HMODULE>(gm);
        else if (HMODULE hm = LookupSynthHleHandle(lpLibFileName)) ret = hm;
    }
    if (!ret) ret = ::LoadLibraryExA(lpLibFileName, hFile, dwFlags);
    InvokeGuestTlsSyncHook();
    RecordHleCallTrace("LoadLibExA", lpLibFileName ? lpLibFileName : "<null>", _ReturnAddress(), dwFlags, reinterpret_cast<uint64_t>(ret));
    return ret;
}

HMODULE WINAPI Hle_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE ret = nullptr;
    std::string u8;
    if (lpLibFileName) {
        u8 = WideToUtf8(lpLibFileName);
        if (void* gm = ResolveGuestModuleBase(u8)) ret = reinterpret_cast<HMODULE>(gm);
        else if (HMODULE hm = LookupSynthHleHandle(u8)) ret = hm;
    }
    if (!ret) ret = ::LoadLibraryExW(lpLibFileName, hFile, dwFlags);
    InvokeGuestTlsSyncHook();
    RecordHleCallTrace("LoadLibExW", lpLibFileName ? u8.c_str() : "<null>", _ReturnAddress(), dwFlags, reinterpret_cast<uint64_t>(ret));
    return ret;
}

PVOID WINAPI Hle_RtlPcToFileHeader(PVOID PcValue, PVOID* BaseOfImage) {
    if (void* gb = ResolveGuestModuleBaseByAddress(PcValue)) {
        if (BaseOfImage) *BaseOfImage = gb;
        return gb;
    }
    return ::RtlPcToFileHeader(PcValue, BaseOfImage);
}

struct GuestThreadThunk {
    LPTHREAD_START_ROUTINE fn;
    LPVOID param;
};

static LPTOP_LEVEL_EXCEPTION_FILTER g_guest_uef = nullptr;

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI Hle_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter) {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = g_guest_uef;
    g_guest_uef = filter;
    RecordHleCallTrace("SetUEF", "", _ReturnAddress(), reinterpret_cast<uint64_t>(filter), reinterpret_cast<uint64_t>(prev));
    return prev;
}

BOOL WINAPI Hle_TerminateProcess(HANDLE hProcess, UINT uExitCode) {
    OBS_WARN("hle", "TerminateProcess(handle=%p, code=0x%x, caller=%p)",
             hProcess, uExitCode, _ReturnAddress());
    DumpCrashDiagnostics(nullptr, 0);
    return ::TerminateProcess(hProcess, uExitCode);
}

static DWORD RunChildWithSeh(LPTHREAD_START_ROUTINE fn, LPVOID arg) {
    DWORD rc = 0;
    __try {
        rc = fn ? fn(arg) : 0u;
    } __except (InvokeGuestCrashFilter(GetExceptionInformation())) {
        rc = 0xC0000005u;
    }
    return rc;
}

static DWORD WINAPI GuestChildThreadEntry(LPVOID p) {
    auto* t = static_cast<GuestThreadThunk*>(p);
    LPTHREAD_START_ROUTINE fn = t->fn;
    LPVOID arg = t->param;
    delete t;
    const uint64_t saved_tls = __readgsqword(0x58);
    InvokeGuestThreadInitHook();
    const DWORD rc = RunChildWithSeh(fn, arg);
    if (saved_tls != 0) __writegsqword(0x58, saved_tls);
    return rc;
}

struct GuestBeginThreadThunk {
    unsigned (__stdcall* fn32)(void*);
    void (__cdecl* fn_void)(void*);
    void* arg;
};

static unsigned __stdcall GuestBeginThreadEntry(void* p) {
    auto* t = static_cast<GuestBeginThreadThunk*>(p);
    auto fn32 = t->fn32;
    auto fn_void = t->fn_void;
    void* arg = t->arg;
    delete t;
    const uint64_t saved_tls = __readgsqword(0x58);
    InvokeGuestThreadInitHook();
    unsigned rc = 0;
    __try {
        if (fn32) rc = fn32(arg);
        else if (fn_void) fn_void(arg);
    } __except (InvokeGuestCrashFilter(GetExceptionInformation())) {
        rc = 0xC0000005u;
    }
    if (saved_tls != 0) __writegsqword(0x58, saved_tls);
    return rc;
}

uintptr_t __cdecl Hle_BeginThreadEx(void* security, unsigned stack_size,
                                    unsigned (__stdcall* start_address)(void*),
                                    void* arglist, unsigned initflag, unsigned* thrdaddr) {
    auto* th = new GuestBeginThreadThunk{start_address, nullptr, arglist};
    RecordHleCallTrace("_beginthreadex", "", _ReturnAddress(), reinterpret_cast<uint64_t>(start_address), initflag);
    const uintptr_t h = ::_beginthreadex(security, stack_size, &GuestBeginThreadEntry, th, initflag, thrdaddr);
    if (h == 0) delete th;
    return h;
}

uintptr_t __cdecl Hle_BeginThread(void (__cdecl* start_address)(void*),
                                  unsigned stack_size, void* arglist) {
    auto* th = new GuestBeginThreadThunk{nullptr, start_address, arglist};
    RecordHleCallTrace("_beginthread", "", _ReturnAddress(), reinterpret_cast<uint64_t>(start_address), 0);
    const uintptr_t h = ::_beginthreadex(nullptr, stack_size, &GuestBeginThreadEntry, th, 0, nullptr);
    if (h == 0) delete th;
    return h;
}

HANDLE WINAPI Hle_CreateThread(LPSECURITY_ATTRIBUTES sec, SIZE_T stack,
                               LPTHREAD_START_ROUTINE start, LPVOID param,
                               DWORD flags, LPDWORD tid) {
    auto* th = new GuestThreadThunk{start, param};
    HANDLE h = ::CreateThread(sec, stack, &GuestChildThreadEntry, th, flags, tid);
    if (!h) delete th;
    return h;
}

BOOL WINAPI Hle_GetModuleHandleExA(DWORD dwFlags, LPCSTR lpModuleName, HMODULE* phModule) {
    if (!phModule) return FALSE;
    if (dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        if (void* gb = ResolveGuestModuleBaseByAddress(lpModuleName)) {
            *phModule = reinterpret_cast<HMODULE>(gb);
            return TRUE;
        }
    } else if (!lpModuleName) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) {
            *phModule = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
            return TRUE;
        }
    } else {
        if (void* gm = ResolveGuestModuleBase(lpModuleName)) {
            *phModule = reinterpret_cast<HMODULE>(gm);
            return TRUE;
        }
        if (HMODULE hm = LookupSynthHleHandle(lpModuleName)) {
            *phModule = hm;
            return TRUE;
        }
    }
    return ::GetModuleHandleExA(dwFlags, lpModuleName, phModule);
}

BOOL WINAPI Hle_GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule) {
    if (!phModule) return FALSE;
    if (dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        if (void* gb = ResolveGuestModuleBaseByAddress(lpModuleName)) {
            *phModule = reinterpret_cast<HMODULE>(gb);
            return TRUE;
        }
    } else if (!lpModuleName) {
        const auto base = GetRuntimeConfig().guest_image_base;
        if (base != 0) {
            *phModule = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(base));
            return TRUE;
        }
    } else {
        const std::string u8 = WideToUtf8(lpModuleName);
        if (void* gm = ResolveGuestModuleBase(u8)) {
            *phModule = reinterpret_cast<HMODULE>(gm);
            return TRUE;
        }
        if (HMODULE hm = LookupSynthHleHandle(u8)) {
            *phModule = hm;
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
    if (!lpProcName) return nullptr;
    const bool by_ord = reinterpret_cast<uintptr_t>(lpProcName) <= 0xFFFFu;
    const uint16_t ord = by_ord ? static_cast<uint16_t>(reinterpret_cast<uintptr_t>(lpProcName)) : 0u;
    const std::string_view nm = by_ord ? std::string_view{} : std::string_view(lpProcName);

    if (const char* hmod_name = ResolveSynthHleHandleName(hModule)) {
        if (void* hfn = LookupHle(hmod_name, nm, ord)) {
            RecordHleCallTrace("GetProcHLE", by_ord ? "#" : lpProcName, _ReturnAddress(), reinterpret_cast<uint64_t>(hModule), reinterpret_cast<uint64_t>(hfn));
            return reinterpret_cast<FARPROC>(hfn);
        }
        OBS_WARN("hle", "GetProcAddress miss on %s: %s (#%u)",
                 hmod_name, by_ord ? "" : lpProcName, ord);
        return nullptr;
    }

    std::string guest_mod_name;
    if (hModule && ResolveGuestModuleBaseByAddress(hModule, &guest_mod_name)) {
        if (void* gfn = ResolveGuestExport(guest_mod_name, nm, ord)) {
            RecordHleCallTrace("GetProcGuest", by_ord ? "#" : lpProcName, _ReturnAddress(), reinterpret_cast<uint64_t>(hModule), reinterpret_cast<uint64_t>(gfn));
            return reinterpret_cast<FARPROC>(gfn);
        }
        OBS_WARN("hle", "GetProcAddress miss on guest %s: %s (#%u)",
                 guest_mod_name.c_str(), by_ord ? "" : lpProcName, ord);
        return nullptr;
    }

    FARPROC host_p = ::GetProcAddress(hModule, lpProcName);
    if (!host_p && !by_ord) {
        for (const char* mod : {"kernelx.dll", "xgameruntime.dll", "xcrdapi.dll", "d3d12_xs.dll", "xmem.dll"}) {
            if (void* hfn = LookupHle(mod, nm, ord)) {
                RecordHleCallTrace("GetProcFallback", lpProcName, _ReturnAddress(), reinterpret_cast<uint64_t>(hModule), reinterpret_cast<uint64_t>(hfn));
                return reinterpret_cast<FARPROC>(hfn);
            }
        }
        OBS_WARN("hle", "GetProcAddress miss on host=%p: %s", static_cast<void*>(hModule), lpProcName);
    } else {
        RecordHleCallTrace("GetProcHost", by_ord ? "#" : lpProcName, _ReturnAddress(), reinterpret_cast<uint64_t>(hModule), reinterpret_cast<uint64_t>(host_p));
    }
    return host_p;
}

std::mutex g_cwd_mu;
std::string g_guest_cwd;

std::string GetEffectiveGuestCwd() {
    std::lock_guard<std::mutex> lk(g_cwd_mu);
    if (!g_guest_cwd.empty()) return g_guest_cwd;
    if (!GetRuntimeConfig().game_dir.empty()) return GetRuntimeConfig().game_dir;
    std::error_code ec;
    return std::filesystem::current_path(ec).string();
}

std::string ResolveGuestPathUtf8(const std::string& raw, bool create_parent) {
    if (raw.empty()) return {};
    std::string p = raw;
    if (p.rfind("\\\\?\\", 0) == 0 || p.rfind("\\??\\", 0) == 0) {
        p = p.substr(4);
    }
    while (p.rfind(".\\", 0) == 0 || p.rfind("./", 0) == 0) {
        p = p.substr(2);
    }
    std::string host;
    if (IsConsolePrefixedPath(p.c_str())) {
        if (vfs::Resolve(p, &host)) {
            if (create_parent) {
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(host).parent_path(), ec);
            }
            return host;
        }
        return p;
    }
    const bool is_abs = (!p.empty() && (p[0] == '\\' || p[0] == '/')) ||
                        (p.size() >= 2 && p[1] == ':');
    if (!is_abs) {
        namespace fs = std::filesystem;
        const fs::path base = GetEffectiveGuestCwd();
        const std::string rel_resolved = (base / p).lexically_normal().string();
        if (create_parent) {
            std::error_code ec;
            fs::create_directories(fs::path(rel_resolved).parent_path(), ec);
        }
        return rel_resolved;
    }
    return raw;
}

HANDLE WINAPI Hle_CreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                              LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                              DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
                              HANDLE hTemplateFile) {
    if (!lpFileName) {
        return ::CreateFileA(nullptr, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }
    const std::string resolved = ResolveGuestPathUtf8(lpFileName, (dwDesiredAccess & GENERIC_WRITE) != 0);
    RecordHleCallTrace("CreateFileA", lpFileName, _ReturnAddress(), dwDesiredAccess, 0);
    const HANDLE h = ::CreateFileA(resolved.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                   dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    if (h == INVALID_HANDLE_VALUE) {
        OBS_WARN("vfs", "CreateFileA('%s' -> '%s') failed err=%lu", lpFileName, resolved.c_str(), ::GetLastError());
    }
    return h;
}

HANDLE WINAPI Hle_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                              LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                              DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
                              HANDLE hTemplateFile) {
    if (!lpFileName) {
        return ::CreateFileW(nullptr, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }
    const std::string utf8 = WideToUtf8(lpFileName);
    const std::string resolved = ResolveGuestPathUtf8(utf8, (dwDesiredAccess & GENERIC_WRITE) != 0);
    RecordHleCallTrace("CreateFileW", utf8.c_str(), _ReturnAddress(), dwDesiredAccess, 0);
    const std::wstring wres = Utf8ToWide(resolved);
    const HANDLE h = ::CreateFileW(wres.empty() ? lpFileName : wres.c_str(), dwDesiredAccess, dwShareMode,
                                   lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    if (h == INVALID_HANDLE_VALUE) {
        OBS_WARN("vfs", "CreateFileW('%s' -> '%s') failed err=%lu", utf8.c_str(), resolved.c_str(), ::GetLastError());
    }
    return h;
}

HANDLE WINAPI Hle_CreateFile2(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                              DWORD dwCreationDisposition, LPCREATEFILE2_EXTENDED_PARAMETERS pCreateExParams) {
    if (!lpFileName) {
        return ::CreateFile2(nullptr, dwDesiredAccess, dwShareMode, dwCreationDisposition, pCreateExParams);
    }
    const std::string utf8 = WideToUtf8(lpFileName);
    const std::string resolved = ResolveGuestPathUtf8(utf8, (dwDesiredAccess & GENERIC_WRITE) != 0);
    RecordHleCallTrace("CreateFile2", utf8.c_str(), _ReturnAddress(), dwDesiredAccess, 0);
    const std::wstring wres = Utf8ToWide(resolved);
    return ::CreateFile2(wres.empty() ? lpFileName : wres.c_str(), dwDesiredAccess, dwShareMode,
                         dwCreationDisposition, pCreateExParams);
}

DWORD WINAPI Hle_GetFileAttributesA(LPCSTR lpFileName) {
    if (!lpFileName) return ::GetFileAttributesA(nullptr);
    const std::string resolved = ResolveGuestPathUtf8(lpFileName, false);
    const DWORD attrs = ::GetFileAttributesA(resolved.c_str());
    RecordHleCallTrace("GetFileAttrA", lpFileName, _ReturnAddress(), attrs, 0);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        OBS_WARN("vfs", "GetFileAttributesA('%s' -> '%s') miss err=%lu", lpFileName, resolved.c_str(), ::GetLastError());
    }
    return attrs;
}

DWORD WINAPI Hle_GetFileAttributesW(LPCWSTR lpFileName) {
    if (!lpFileName) return ::GetFileAttributesW(nullptr);
    const std::string utf8 = WideToUtf8(lpFileName);
    const std::string resolved = ResolveGuestPathUtf8(utf8, false);
    const std::wstring wres = Utf8ToWide(resolved);
    const DWORD attrs = ::GetFileAttributesW(wres.empty() ? lpFileName : wres.c_str());
    RecordHleCallTrace("GetFileAttrW", utf8.c_str(), _ReturnAddress(), attrs, 0);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        OBS_WARN("vfs", "GetFileAttributesW('%s' -> '%s') miss err=%lu", utf8.c_str(), resolved.c_str(), ::GetLastError());
    } else {
        OBS_INFO("vfs", "GetFileAttributesW('%s' -> '%s') = 0x%lx", utf8.c_str(), resolved.c_str(), attrs);
    }
    return attrs;
}

BOOL WINAPI Hle_GetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation) {
    if (!lpFileName) return ::GetFileAttributesExA(nullptr, fInfoLevelId, lpFileInformation);
    const std::string resolved = ResolveGuestPathUtf8(lpFileName, false);
    RecordHleCallTrace("GetFileAttrExA", lpFileName, _ReturnAddress(), 0, 0);
    return ::GetFileAttributesExA(resolved.c_str(), fInfoLevelId, lpFileInformation);
}

BOOL WINAPI Hle_GetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation) {
    if (!lpFileName) return ::GetFileAttributesExW(nullptr, fInfoLevelId, lpFileInformation);
    const std::string utf8 = WideToUtf8(lpFileName);
    const std::string resolved = ResolveGuestPathUtf8(utf8, false);
    const std::wstring wres = Utf8ToWide(resolved);
    RecordHleCallTrace("GetFileAttrExW", utf8.c_str(), _ReturnAddress(), 0, 0);
    return ::GetFileAttributesExW(wres.empty() ? lpFileName : wres.c_str(), fInfoLevelId, lpFileInformation);
}

BOOL WINAPI Hle_SetFileAttributesA(LPCSTR lpFileName, DWORD dwFileAttributes) {
    if (!lpFileName) return ::SetFileAttributesA(nullptr, dwFileAttributes);
    return ::SetFileAttributesA(ResolveGuestPathUtf8(lpFileName, true).c_str(), dwFileAttributes);
}

BOOL WINAPI Hle_SetFileAttributesW(LPCWSTR lpFileName, DWORD dwFileAttributes) {
    if (!lpFileName) return ::SetFileAttributesW(nullptr, dwFileAttributes);
    const std::wstring wres = Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpFileName), true));
    return ::SetFileAttributesW(wres.empty() ? lpFileName : wres.c_str(), dwFileAttributes);
}

HANDLE WINAPI Hle_FindFirstFileA(LPCSTR lpFileName, LPWIN32_FIND_DATAA lpFindFileData) {
    if (!lpFileName) return ::FindFirstFileA(nullptr, lpFindFileData);
    const std::string resolved = ResolveGuestPathUtf8(lpFileName, false);
    RecordHleCallTrace("FindFirstA", lpFileName, _ReturnAddress(), 0, 0);
    return ::FindFirstFileA(resolved.c_str(), lpFindFileData);
}

HANDLE WINAPI Hle_FindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData) {
    if (!lpFileName) return ::FindFirstFileW(nullptr, lpFindFileData);
    const std::string utf8 = WideToUtf8(lpFileName);
    const std::string resolved = ResolveGuestPathUtf8(utf8, false);
    const std::wstring wres = Utf8ToWide(resolved);
    RecordHleCallTrace("FindFirstW", utf8.c_str(), _ReturnAddress(), 0, 0);
    return ::FindFirstFileW(wres.empty() ? lpFileName : wres.c_str(), lpFindFileData);
}

HANDLE WINAPI Hle_FindFirstFileExA(LPCSTR lpFileName, FINDEX_INFO_LEVELS fInfoLevelId,
                                   LPVOID lpFindFileData, FINDEX_SEARCH_OPS fSearchOp,
                                   LPVOID lpSearchFilter, DWORD dwAdditionalFlags) {
    if (!lpFileName) return ::FindFirstFileExA(nullptr, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    const std::string resolved = ResolveGuestPathUtf8(lpFileName, false);
    RecordHleCallTrace("FindFirstExA", lpFileName, _ReturnAddress(), 0, 0);
    return ::FindFirstFileExA(resolved.c_str(), fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
}

HANDLE WINAPI Hle_FindFirstFileExW(LPCWSTR lpFileName, FINDEX_INFO_LEVELS fInfoLevelId,
                                   LPVOID lpFindFileData, FINDEX_SEARCH_OPS fSearchOp,
                                   LPVOID lpSearchFilter, DWORD dwAdditionalFlags) {
    if (!lpFileName) return ::FindFirstFileExW(nullptr, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    const std::string utf8 = WideToUtf8(lpFileName);
    const std::string resolved = ResolveGuestPathUtf8(utf8, false);
    const std::wstring wres = Utf8ToWide(resolved);
    RecordHleCallTrace("FindFirstExW", utf8.c_str(), _ReturnAddress(), 0, 0);
    return ::FindFirstFileExW(wres.empty() ? lpFileName : wres.c_str(), fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
}

BOOL WINAPI Hle_CreateDirectoryA(LPCSTR lpPathName, LPSECURITY_ATTRIBUTES lpSecurityAttributes) {
    if (!lpPathName) return ::CreateDirectoryA(nullptr, lpSecurityAttributes);
    return ::CreateDirectoryA(ResolveGuestPathUtf8(lpPathName, true).c_str(), lpSecurityAttributes);
}

BOOL WINAPI Hle_CreateDirectoryW(LPCWSTR lpPathName, LPSECURITY_ATTRIBUTES lpSecurityAttributes) {
    if (!lpPathName) return ::CreateDirectoryW(nullptr, lpSecurityAttributes);
    const std::wstring wres = Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpPathName), true));
    return ::CreateDirectoryW(wres.empty() ? lpPathName : wres.c_str(), lpSecurityAttributes);
}

BOOL WINAPI Hle_RemoveDirectoryA(LPCSTR lpPathName) {
    if (!lpPathName) return ::RemoveDirectoryA(nullptr);
    return ::RemoveDirectoryA(ResolveGuestPathUtf8(lpPathName, false).c_str());
}

BOOL WINAPI Hle_RemoveDirectoryW(LPCWSTR lpPathName) {
    if (!lpPathName) return ::RemoveDirectoryW(nullptr);
    const std::wstring wres = Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpPathName), false));
    return ::RemoveDirectoryW(wres.empty() ? lpPathName : wres.c_str());
}

BOOL WINAPI Hle_DeleteFileA(LPCSTR lpFileName) {
    if (!lpFileName) return ::DeleteFileA(nullptr);
    return ::DeleteFileA(ResolveGuestPathUtf8(lpFileName, false).c_str());
}

BOOL WINAPI Hle_DeleteFileW(LPCWSTR lpFileName) {
    if (!lpFileName) return ::DeleteFileW(nullptr);
    const std::wstring wres = Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpFileName), false));
    return ::DeleteFileW(wres.empty() ? lpFileName : wres.c_str());
}

BOOL WINAPI Hle_MoveFileW(LPCWSTR lpExistingFileName, LPCWSTR lpNewFileName) {
    const std::wstring w1 = lpExistingFileName ? Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpExistingFileName), false)) : L"";
    const std::wstring w2 = lpNewFileName ? Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpNewFileName), true)) : L"";
    return ::MoveFileW(w1.empty() ? lpExistingFileName : w1.c_str(), w2.empty() ? lpNewFileName : w2.c_str());
}

BOOL WINAPI Hle_MoveFileExW(LPCWSTR lpExistingFileName, LPCWSTR lpNewFileName, DWORD dwFlags) {
    const std::wstring w1 = lpExistingFileName ? Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpExistingFileName), false)) : L"";
    const std::wstring w2 = lpNewFileName ? Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpNewFileName), true)) : L"";
    return ::MoveFileExW(w1.empty() ? lpExistingFileName : w1.c_str(), w2.empty() ? lpNewFileName : w2.c_str(), dwFlags);
}

DWORD WINAPI Hle_GetFullPathNameA(LPCSTR lpFileName, DWORD nBufferLength, LPSTR lpBuffer, LPSTR* lpFilePart) {
    if (!lpFileName) return ::GetFullPathNameA(nullptr, nBufferLength, lpBuffer, lpFilePart);
    const std::string resolved = ResolveGuestPathUtf8(lpFileName, false);
    return ::GetFullPathNameA(resolved.c_str(), nBufferLength, lpBuffer, lpFilePart);
}

DWORD WINAPI Hle_GetFullPathNameW(LPCWSTR lpFileName, DWORD nBufferLength, LPWSTR lpBuffer, LPWSTR* lpFilePart) {
    if (!lpFileName) return ::GetFullPathNameW(nullptr, nBufferLength, lpBuffer, lpFilePart);
    const std::wstring wres = Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpFileName), false));
    return ::GetFullPathNameW(wres.empty() ? lpFileName : wres.c_str(), nBufferLength, lpBuffer, lpFilePart);
}

DWORD WINAPI Hle_GetCurrentDirectoryA(DWORD nBufferLength, LPSTR lpBuffer) {
    const std::string cwd = GetEffectiveGuestCwd();
    const DWORD need = static_cast<DWORD>(cwd.size() + 1);
    if (!lpBuffer || nBufferLength < need) return need;
    std::memcpy(lpBuffer, cwd.c_str(), need);
    return static_cast<DWORD>(cwd.size());
}

DWORD WINAPI Hle_GetCurrentDirectoryW(DWORD nBufferLength, LPWSTR lpBuffer) {
    const std::wstring wcwd = Utf8ToWide(GetEffectiveGuestCwd());
    const DWORD need = static_cast<DWORD>(wcwd.size() + 1);
    if (!lpBuffer || nBufferLength < need) return need;
    std::memcpy(lpBuffer, wcwd.c_str(), need * sizeof(wchar_t));
    return static_cast<DWORD>(wcwd.size());
}

BOOL WINAPI Hle_SetCurrentDirectoryA(LPCSTR lpPathName) {
    if (!lpPathName) return FALSE;
    const std::string resolved = ResolveGuestPathUtf8(lpPathName, false);
    if (::GetFileAttributesA(resolved.c_str()) == INVALID_FILE_ATTRIBUTES) return FALSE;
    std::lock_guard<std::mutex> lk(g_cwd_mu);
    g_guest_cwd = resolved;
    return TRUE;
}

BOOL WINAPI Hle_SetCurrentDirectoryW(LPCWSTR lpPathName) {
    if (!lpPathName) return FALSE;
    const std::string resolved = ResolveGuestPathUtf8(WideToUtf8(lpPathName), false);
    const std::wstring wres = Utf8ToWide(resolved);
    if (::GetFileAttributesW(wres.c_str()) == INVALID_FILE_ATTRIBUTES) return FALSE;
    std::lock_guard<std::mutex> lk(g_cwd_mu);
    g_guest_cwd = resolved;
    return TRUE;
}

UINT WINAPI Hle_GetDriveTypeA(LPCSTR lpRootPathName) {
    if (lpRootPathName && IsConsolePrefixedPath(lpRootPathName)) return DRIVE_FIXED;
    return ::GetDriveTypeA(lpRootPathName);
}

UINT WINAPI Hle_GetDriveTypeW(LPCWSTR lpRootPathName) {
    if (lpRootPathName && IsConsolePrefixedPath(WideToUtf8(lpRootPathName).c_str())) return DRIVE_FIXED;
    return ::GetDriveTypeW(lpRootPathName);
}

BOOL WINAPI Hle_GetDiskFreeSpaceExA(LPCSTR lpDirectoryName, PULARGE_INTEGER a, PULARGE_INTEGER b, PULARGE_INTEGER c) {
    if (!lpDirectoryName) return ::GetDiskFreeSpaceExA(nullptr, a, b, c);
    return ::GetDiskFreeSpaceExA(ResolveGuestPathUtf8(lpDirectoryName, false).c_str(), a, b, c);
}

BOOL WINAPI Hle_GetDiskFreeSpaceExW(LPCWSTR lpDirectoryName, PULARGE_INTEGER a, PULARGE_INTEGER b, PULARGE_INTEGER c) {
    if (!lpDirectoryName) return ::GetDiskFreeSpaceExW(nullptr, a, b, c);
    const std::wstring wres = Utf8ToWide(ResolveGuestPathUtf8(WideToUtf8(lpDirectoryName), false));
    return ::GetDiskFreeSpaceExW(wres.empty() ? lpDirectoryName : wres.c_str(), a, b, c);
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
        RegisterHleExport(mod, "LoadLibraryA", reinterpret_cast<void*>(&Hle_LoadLibraryA));
        RegisterHleExport(mod, "LoadLibraryW", reinterpret_cast<void*>(&Hle_LoadLibraryW));
        RegisterHleExport(mod, "LoadLibraryExA", reinterpret_cast<void*>(&Hle_LoadLibraryExA));
        RegisterHleExport(mod, "LoadLibraryExW", reinterpret_cast<void*>(&Hle_LoadLibraryExW));
        RegisterHleExport(mod, "RtlPcToFileHeader", reinterpret_cast<void*>(&Hle_RtlPcToFileHeader));
        RegisterHleExport(mod, "CreateFileA", reinterpret_cast<void*>(&Hle_CreateFileA));
        RegisterHleExport(mod, "CreateFileW", reinterpret_cast<void*>(&Hle_CreateFileW));
        RegisterHleExport(mod, "CreateFile2", reinterpret_cast<void*>(&Hle_CreateFile2));
        RegisterHleExport(mod, "GetFileAttributesA", reinterpret_cast<void*>(&Hle_GetFileAttributesA));
        RegisterHleExport(mod, "GetFileAttributesW", reinterpret_cast<void*>(&Hle_GetFileAttributesW));
        RegisterHleExport(mod, "GetFileAttributesExA", reinterpret_cast<void*>(&Hle_GetFileAttributesExA));
        RegisterHleExport(mod, "GetFileAttributesExW", reinterpret_cast<void*>(&Hle_GetFileAttributesExW));
        RegisterHleExport(mod, "SetFileAttributesA", reinterpret_cast<void*>(&Hle_SetFileAttributesA));
        RegisterHleExport(mod, "SetFileAttributesW", reinterpret_cast<void*>(&Hle_SetFileAttributesW));
        RegisterHleExport(mod, "FindFirstFileA", reinterpret_cast<void*>(&Hle_FindFirstFileA));
        RegisterHleExport(mod, "FindFirstFileW", reinterpret_cast<void*>(&Hle_FindFirstFileW));
        RegisterHleExport(mod, "FindFirstFileExA", reinterpret_cast<void*>(&Hle_FindFirstFileExA));
        RegisterHleExport(mod, "FindFirstFileExW", reinterpret_cast<void*>(&Hle_FindFirstFileExW));
        RegisterHleExport(mod, "CreateDirectoryA", reinterpret_cast<void*>(&Hle_CreateDirectoryA));
        RegisterHleExport(mod, "CreateDirectoryW", reinterpret_cast<void*>(&Hle_CreateDirectoryW));
        RegisterHleExport(mod, "RemoveDirectoryA", reinterpret_cast<void*>(&Hle_RemoveDirectoryA));
        RegisterHleExport(mod, "RemoveDirectoryW", reinterpret_cast<void*>(&Hle_RemoveDirectoryW));
        RegisterHleExport(mod, "DeleteFileA", reinterpret_cast<void*>(&Hle_DeleteFileA));
        RegisterHleExport(mod, "DeleteFileW", reinterpret_cast<void*>(&Hle_DeleteFileW));
        RegisterHleExport(mod, "MoveFileW", reinterpret_cast<void*>(&Hle_MoveFileW));
        RegisterHleExport(mod, "MoveFileExW", reinterpret_cast<void*>(&Hle_MoveFileExW));
        RegisterHleExport(mod, "GetFullPathNameA", reinterpret_cast<void*>(&Hle_GetFullPathNameA));
        RegisterHleExport(mod, "GetFullPathNameW", reinterpret_cast<void*>(&Hle_GetFullPathNameW));
        RegisterHleExport(mod, "GetCurrentDirectoryA", reinterpret_cast<void*>(&Hle_GetCurrentDirectoryA));
        RegisterHleExport(mod, "GetCurrentDirectoryW", reinterpret_cast<void*>(&Hle_GetCurrentDirectoryW));
        RegisterHleExport(mod, "SetCurrentDirectoryA", reinterpret_cast<void*>(&Hle_SetCurrentDirectoryA));
        RegisterHleExport(mod, "SetCurrentDirectoryW", reinterpret_cast<void*>(&Hle_SetCurrentDirectoryW));
        RegisterHleExport(mod, "GetDriveTypeA", reinterpret_cast<void*>(&Hle_GetDriveTypeA));
        RegisterHleExport(mod, "GetDriveTypeW", reinterpret_cast<void*>(&Hle_GetDriveTypeW));
        RegisterHleExport(mod, "GetDiskFreeSpaceExA", reinterpret_cast<void*>(&Hle_GetDiskFreeSpaceExA));
        RegisterHleExport(mod, "GetDiskFreeSpaceExW", reinterpret_cast<void*>(&Hle_GetDiskFreeSpaceExW));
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

HRESULT WINAPI Hle_InitializeApiImpl(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    OBS_INFO("hle", "xgameruntime!InitializeApiImpl(0x%llx, 0x%llx, 0x%llx, 0x%llx)",
             static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
             static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
    return S_OK;
}

HRESULT WINAPI Hle_InitializeApiImplEx(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    OBS_INFO("hle", "xgameruntime!InitializeApiImplEx(0x%llx, 0x%llx, 0x%llx, 0x%llx)",
             static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
             static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
    return S_OK;
}

HRESULT WINAPI Hle_InitializeApiImplEx2(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    OBS_INFO("hle", "xgameruntime!InitializeApiImplEx2(0x%llx, 0x%llx, 0x%llx, 0x%llx)",
             static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
             static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
    return S_OK;
}

HRESULT WINAPI Hle_QueryApiImpl(const GUID* api_guid, const GUID* iface_guid, void** out_impl) {
    GUID g0{}, g1{};
    if (api_guid && !::IsBadReadPtr(api_guid, sizeof(GUID))) g0 = *api_guid;
    if (iface_guid && !::IsBadReadPtr(iface_guid, sizeof(GUID))) g1 = *iface_guid;
    OBS_WARN("hle",
             "xgameruntime!QueryApiImpl(api={%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}, iid={%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}, out=%p)",
             static_cast<unsigned long>(g0.Data1), g0.Data2, g0.Data3,
             g0.Data4[0], g0.Data4[1], g0.Data4[2], g0.Data4[3],
             g0.Data4[4], g0.Data4[5], g0.Data4[6], g0.Data4[7],
             static_cast<unsigned long>(g1.Data1), g1.Data2, g1.Data3,
             g1.Data4[0], g1.Data4[1], g1.Data4[2], g1.Data4[3],
             g1.Data4[4], g1.Data4[5], g1.Data4[6], g1.Data4[7],
             static_cast<void*>(out_impl));
    RecordHleCallTrace("QueryApiImpl", "", _ReturnAddress(), g0.Data1, reinterpret_cast<uint64_t>(out_impl));
    if (out_impl && !::IsBadWritePtr(out_impl, sizeof(void*))) {
        *out_impl = nullptr;
    }
    return E_NOINTERFACE;
}

BOOL WINAPI Hle_XErrorReport(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    OBS_WARN("hle", "xgameruntime!XErrorReport(0x%llx, 0x%llx, 0x%llx, 0x%llx)",
             static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
             static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
    return TRUE;
}

void WINAPI Hle_UninitializeApiImpl(uint64_t a0) {
    OBS_INFO("hle", "xgameruntime!UninitializeApiImpl(0x%llx)", static_cast<unsigned long long>(a0));
}

void RegisterKernelxAndWin32Shims() {
    RegisterHostKernelForwards();

    // Wrap VirtualAlloc & VirtualProtect to sanitize Xbox-specific MEM_*/PAGE_* flags on fallback
    for (const char* mod : {"kernel32.dll", "kernelbase.dll", "kernelx.dll"}) {
        RegisterHleExport(mod, "HeapAlloc", reinterpret_cast<void*>(&Hle_HeapAlloc));
        RegisterHleExport(mod, "HeapReAlloc", reinterpret_cast<void*>(&Hle_HeapReAlloc));
        RegisterHleExport(mod, "HeapFree", reinterpret_cast<void*>(&Hle_HeapFree));
        RegisterHleExport(mod, "HeapSize", reinterpret_cast<void*>(&Hle_HeapSize));
        RegisterHleExport(mod, "HeapCreate", reinterpret_cast<void*>(&Hle_HeapCreate));
        RegisterHleExport(mod, "LocalAlloc", reinterpret_cast<void*>(&Hle_LocalAlloc));
        RegisterHleExport(mod, "GetSystemInfo", reinterpret_cast<void*>(&Hle_GetSystemInfo));
        RegisterHleExport(mod, "GetNativeSystemInfo", reinterpret_cast<void*>(&Hle_GetNativeSystemInfo));
        RegisterHleExport(mod, "GlobalMemoryStatusEx", reinterpret_cast<void*>(&Hle_GlobalMemoryStatusEx));
        RegisterHleExport(mod, "VirtualQuery", reinterpret_cast<void*>(&Hle_VirtualQuery));
        RegisterHleExport(mod, "TlsAlloc", reinterpret_cast<void*>(&Hle_TlsAlloc));
        RegisterHleExport(mod, "FlsAlloc", reinterpret_cast<void*>(&Hle_FlsAlloc));
        RegisterHleExport(mod, "VirtualAlloc", reinterpret_cast<void*>(&Hle_VirtualAlloc));
        RegisterHleExport(mod, "VirtualFree", reinterpret_cast<void*>(&Hle_VirtualFree));
        RegisterHleExport(mod, "VirtualProtect", reinterpret_cast<void*>(&Hle_VirtualProtect));
        RegisterHleExport(mod, "CreateThread", reinterpret_cast<void*>(&Hle_CreateThread));
        RegisterHleExport(mod, "SetUnhandledExceptionFilter", reinterpret_cast<void*>(&Hle_SetUnhandledExceptionFilter));
        RegisterHleExport(mod, "TerminateProcess", reinterpret_cast<void*>(&Hle_TerminateProcess));
    }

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
        RegisterHleExport(mmod, "XMemMapPhysicalPagesScatter", reinterpret_cast<void*>(&Hle_XMemMapPhysicalPagesScatter));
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
    RegisterHleExport("xgameruntime.dll", "InitializeApiImpl", reinterpret_cast<void*>(&Hle_InitializeApiImpl));
    RegisterHleExport("xgameruntime.dll", "InitializeApiImplEx", reinterpret_cast<void*>(&Hle_InitializeApiImplEx));
    RegisterHleExport("xgameruntime.dll", "InitializeApiImplEx2", reinterpret_cast<void*>(&Hle_InitializeApiImplEx2));
    RegisterHleExport("xgameruntime.dll", "QueryApiImpl", reinterpret_cast<void*>(&Hle_QueryApiImpl));
    RegisterHleExport("xgameruntime.dll", "XErrorReport", reinterpret_cast<void*>(&Hle_XErrorReport));
    RegisterHleExport("xgameruntime.dll", "UninitializeApiImpl", reinterpret_cast<void*>(&Hle_UninitializeApiImpl));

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
                         m.rfind("api-ms-win-crt-runtime", 0) == 0 ||
                         m.rfind("api-ms-win-crt-heap", 0) == 0);
    if (!is_crt) return nullptr;
    if (name == "exit" || name == "_exit" || name == "_Exit" || name == "quick_exit") {
        return reinterpret_cast<void*>(&Hle_CrtExit);
    }
    if (name == "_beginthreadex") return reinterpret_cast<void*>(&Hle_BeginThreadEx);
    if (name == "_beginthread") return reinterpret_cast<void*>(&Hle_BeginThread);
    if (name == "malloc") return reinterpret_cast<void*>(&Hle_Malloc);
    if (name == "calloc") return reinterpret_cast<void*>(&Hle_Calloc);
    if (name == "realloc") return reinterpret_cast<void*>(&Hle_Realloc);
    if (name == "free") return reinterpret_cast<void*>(&Hle_Free);
    if (name == "_malloc_base") return reinterpret_cast<void*>(&Hle_MallocBase);
    if (name == "_calloc_base") return reinterpret_cast<void*>(&Hle_CallocBase);
    if (name == "_realloc_base") return reinterpret_cast<void*>(&Hle_ReallocBase);
    if (name == "_free_base") return reinterpret_cast<void*>(&Hle_FreeBase);
    if (name == "_msize") return reinterpret_cast<void*>(&Hle_Msize);
    if (name == "_recalloc") return reinterpret_cast<void*>(&Hle_Recalloc);
    return nullptr;
}

void DumpCrashDiagnostics(const uint64_t* addrs, size_t count) {
    const uint64_t guest_base = GetRuntimeConfig().guest_image_base;
    RawErrPrintf("[diag] ph_used=%zu alloc_pos=%zu call_pos=%zu", g_ph_used, g_alloc_pos, g_call_pos);
    for (size_t ai = 0; ai < count; ++ai) {
        const uint64_t a = addrs[ai];
        if (a < 0x10000ULL) continue;
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi))) {
            RawErrPrintf("[diag] vq[%zu]=0x%llx alloc=%p base=%p size=0x%llx state=0x%lx prot=0x%lx type=0x%lx",
                         ai, static_cast<unsigned long long>(a),
                         mbi.AllocationBase, mbi.BaseAddress,
                         static_cast<unsigned long long>(mbi.RegionSize),
                         static_cast<unsigned long>(mbi.State),
                         static_cast<unsigned long>(mbi.Protect),
                         static_cast<unsigned long>(mbi.Type));
        }
    }
    ::AcquireSRWLockExclusive(&g_ph_lock);
    for (size_t ai = 0; ai < count; ++ai) {
        const uint64_t a = addrs[ai];
        if (a < 0x10000ULL) continue;
        for (size_t k = 0; k < g_ph_used; ++k) {
            const PageHeapSlot& s = g_ph_slots[k];
            if (a >= s.alloc_base && a < s.alloc_base + s.commit_bytes + 4096ULL) {
                RawErrPrintf("[diag] addr[%zu]=0x%llx IN PageHeap(%s user=0x%llx req=0x%llx off=%lld freed=%d caller=0x%llx rva=0x%llx)",
                             ai, static_cast<unsigned long long>(a),
                             s.kind ? s.kind : "?",
                             static_cast<unsigned long long>(s.user_ptr),
                             static_cast<unsigned long long>(s.req_size),
                             static_cast<long long>(static_cast<int64_t>(a) - static_cast<int64_t>(s.user_ptr)),
                             s.freed ? 1 : 0,
                             static_cast<unsigned long long>(s.caller),
                             static_cast<unsigned long long>(guest_base && s.caller >= guest_base ? s.caller - guest_base : 0ULL));
                break;
            }
        }
    }
    const size_t show_ph = (g_ph_used <= 64) ? g_ph_used : 0;
    for (size_t k = 0; k < show_ph; ++k) {
        const PageHeapSlot& s = g_ph_slots[k];
        RawErrPrintf("[diag] ph[%zu]: %s user=0x%llx req=0x%llx freed=%d caller=0x%llx rva=0x%llx",
                     k, s.kind ? s.kind : "?",
                     static_cast<unsigned long long>(s.user_ptr),
                     static_cast<unsigned long long>(s.req_size),
                     s.freed ? 1 : 0,
                     static_cast<unsigned long long>(s.caller),
                     static_cast<unsigned long long>(guest_base && s.caller >= guest_base ? s.caller - guest_base : 0ULL));
    }
    ::ReleaseSRWLockExclusive(&g_ph_lock);

    ::AcquireSRWLockExclusive(&g_diag_lock);
    const size_t n_allocs = std::min<size_t>(g_alloc_pos, kAllocTraceCap);
    for (size_t ai = 0; ai < count; ++ai) {
        const uint64_t a = addrs[ai];
        if (a < 0x10000ULL) continue;
        for (size_t k = 0; k < n_allocs; ++k) {
            const size_t idx = (g_alloc_pos - 1 - k) % kAllocTraceCap;
            const AllocTraceRec& r = g_alloc_ring[idx];
            if (a >= r.ptr && a < r.ptr + r.size + 0x400ULL) {
                RawErrPrintf("[diag] addr[%zu]=0x%llx matches %s(ptr=0x%llx, size=0x%llx, off=+0x%llx, caller=0x%llx rva=0x%llx)",
                             ai, static_cast<unsigned long long>(a),
                             r.kind ? r.kind : "?",
                             static_cast<unsigned long long>(r.ptr),
                             static_cast<unsigned long long>(r.size),
                             static_cast<unsigned long long>(a - r.ptr),
                             static_cast<unsigned long long>(r.caller),
                             static_cast<unsigned long long>(guest_base && r.caller >= guest_base ? r.caller - guest_base : 0ULL));
                break;
            }
        }
    }
    const size_t n_calls = std::min<size_t>(g_call_pos, 160);
    for (size_t i = n_calls; i > 0; --i) {
        const size_t idx = (g_call_pos - i) % kHleCallCap;
        const HleCallRec& c = g_call_ring[idx];
        RawErrPrintf("[diag] recent_hle[-%zu]: %s caller=0x%llx (rva=0x%llx) arg0=0x%llx ret=0x%llx",
                     i, c.tag,
                     static_cast<unsigned long long>(c.caller),
                     static_cast<unsigned long long>(guest_base && c.caller >= guest_base ? c.caller - guest_base : 0ULL),
                     static_cast<unsigned long long>(c.arg0),
                     static_cast<unsigned long long>(c.ret));
    }
    ::ReleaseSRWLockExclusive(&g_diag_lock);
}

void TraceImportCall(const char* tag, const void* caller) {
    InvokeGuestTlsSyncHook();
    if (tag && std::strstr(tag, "xboxbvh")) {
        OBS_INFO("hle", "CALL %s (caller=%p)", tag, caller);
    }
    if (tag && (std::strstr(tag, "WaitFor") || std::strstr(tag, "Sleep") ||
                std::strstr(tag, "CriticalSection") || std::strstr(tag, "SRWLock") ||
                std::strstr(tag, "GetCurrentThread") || std::strstr(tag, "SetEvent") ||
                std::strstr(tag, "ResetEvent"))) {
        return;
    }
    RecordHleCallTrace("IMP", tag, const_cast<void*>(caller), 0, 0);
}

} // namespace platform

// loader/import_binder.cpp — see import_binder.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "loader/import_binder.h"
#include "loader/import_resolver.h"
#include "observability/trace.h"
#include "platform/hle_registry.h"
#include "platform/perf_monitor.h"

#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace loader {

#if defined(_WIN32)

namespace {

std::mutex g_stub_mu;
std::vector<std::string> g_stub_tags;
std::mutex g_trace_mu;
std::vector<std::string> g_trace_tags;

void __cdecl OnTraceImportHit(uint32_t trace_id, const void* caller) {
    const char* tag = "<imp>";
    {
        std::lock_guard<std::mutex> lk(g_trace_mu);
        if (trace_id < g_trace_tags.size()) {
            tag = g_trace_tags[trace_id].c_str();
        }
    }
    platform::TraceImportCall(tag, caller);
}

bool ShouldSkipTrace(std::string_view name) {
    if (name.empty()) return false;
    static const char* const kSkip[] = {
        "EnterCriticalSection", "LeaveCriticalSection", "TryEnterCriticalSection",
        "InitializeCriticalSection", "InitializeCriticalSectionEx", "InitializeCriticalSectionAndSpinCount",
        "DeleteCriticalSection", "AcquireSRWLockExclusive", "ReleaseSRWLockExclusive",
        "AcquireSRWLockShared", "ReleaseSRWLockShared", "InitializeSRWLock",
        "TlsGetValue", "TlsSetValue", "FlsGetValue", "FlsSetValue",
        "GetLastError", "SetLastError", "GetCurrentThreadId", "GetCurrentProcessId",
        "QueryPerformanceCounter", "GetTickCount64", "GetSystemTimeAsFileTime",
        "GetSystemTimePreciseAsFileTime", "EncodePointer", "DecodePointer",
        "HeapAlloc", "HeapFree", "HeapReAlloc", "HeapSize",
        "malloc", "calloc", "realloc", "free", "_malloc_base", "_calloc_base", "_realloc_base", "_free_base",
        "memcpy", "memmove", "memset", "memcmp", "strlen", "wcslen", "strcmp", "strncmp",
        "InterlockedPushEntrySList", "InterlockedPopEntrySList", "InterlockedFlushSList",
    };
    for (const char* s : kSkip) {
        if (name == s) return true;
    }
    return false;
}

uint64_t AllocateTraceWrapper(StubThunkPool* pool, const std::string& tag, uint64_t real_target) {
    if (!pool || real_target == 0) return real_target;
    constexpr size_t kTraceStride = 128;
    if (!pool->code_page) {
        pool->capacity_bytes = 256u * 1024u;
        pool->code_page = static_cast<uint8_t*>(
            ::VirtualAlloc(nullptr, pool->capacity_bytes,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!pool->code_page) return real_target;
    }
    if ((pool->used_slots + 1) * kTraceStride > pool->capacity_bytes) return real_target;

    DWORD old_prot = 0;
    ::VirtualProtect(pool->code_page, pool->capacity_bytes, PAGE_READWRITE, &old_prot);

    uint32_t tid = 0;
    {
        std::lock_guard<std::mutex> lk(g_trace_mu);
        tid = static_cast<uint32_t>(g_trace_tags.size());
        g_trace_tags.push_back(tag);
    }
    const uint64_t hook_fn = reinterpret_cast<uint64_t>(&OnTraceImportHit);

    uint8_t* dst = pool->code_page + pool->used_slots * kTraceStride;
    std::memset(dst, 0xCC, kTraceStride);
    size_t o = 0;
    // pushfq; push rax,rcx,rdx,r8,r9,r10,r11
    dst[o++] = 0x9C;
    dst[o++] = 0x50; dst[o++] = 0x51; dst[o++] = 0x52;
    dst[o++] = 0x41; dst[o++] = 0x50;
    dst[o++] = 0x41; dst[o++] = 0x51;
    dst[o++] = 0x41; dst[o++] = 0x52;
    dst[o++] = 0x41; dst[o++] = 0x53;
    // sub rsp, 0x68
    dst[o++] = 0x48; dst[o++] = 0x83; dst[o++] = 0xEC; dst[o++] = 0x68;
    // movdqu [rsp+0x20..0x50], xmm0..xmm3
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x7F; dst[o++] = 0x44; dst[o++] = 0x24; dst[o++] = 0x20;
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x7F; dst[o++] = 0x4C; dst[o++] = 0x24; dst[o++] = 0x30;
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x7F; dst[o++] = 0x54; dst[o++] = 0x24; dst[o++] = 0x40;
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x7F; dst[o++] = 0x5C; dst[o++] = 0x24; dst[o++] = 0x50;
    // mov ecx, tid
    dst[o++] = 0xB9;
    std::memcpy(dst + o, &tid, 4); o += 4;
    // mov rdx, [rsp + 0xA8]
    dst[o++] = 0x48; dst[o++] = 0x8B; dst[o++] = 0x94; dst[o++] = 0x24;
    dst[o++] = 0xA8; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00;
    // mov rax, hook_fn; call rax
    dst[o++] = 0x48; dst[o++] = 0xB8;
    std::memcpy(dst + o, &hook_fn, 8); o += 8;
    dst[o++] = 0xFF; dst[o++] = 0xD0;
    // movdqu xmm3..xmm0, [rsp+0x50..0x20]
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x6F; dst[o++] = 0x5C; dst[o++] = 0x24; dst[o++] = 0x50;
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x6F; dst[o++] = 0x54; dst[o++] = 0x24; dst[o++] = 0x40;
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x6F; dst[o++] = 0x4C; dst[o++] = 0x24; dst[o++] = 0x30;
    dst[o++] = 0xF3; dst[o++] = 0x0F; dst[o++] = 0x6F; dst[o++] = 0x44; dst[o++] = 0x24; dst[o++] = 0x20;
    // add rsp, 0x68
    dst[o++] = 0x48; dst[o++] = 0x83; dst[o++] = 0xC4; dst[o++] = 0x68;
    // pop r11..rax; popfq
    dst[o++] = 0x41; dst[o++] = 0x5B;
    dst[o++] = 0x41; dst[o++] = 0x5A;
    dst[o++] = 0x41; dst[o++] = 0x59;
    dst[o++] = 0x41; dst[o++] = 0x58;
    dst[o++] = 0x5A; dst[o++] = 0x59; dst[o++] = 0x58;
    dst[o++] = 0x9D;
    // jmp qword ptr [rip + 0]; <real_target>
    dst[o++] = 0xFF; dst[o++] = 0x25; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00;
    std::memcpy(dst + o, &real_target, 8); o += 8;

    ++pool->used_slots;
    return reinterpret_cast<uint64_t>(dst);
}

uint64_t __cdecl OnStubThunkHit(uint32_t slot_id) {
    std::string tag = "<unknown>";
    {
        std::lock_guard<std::mutex> lk(g_stub_mu);
        if (slot_id < g_stub_tags.size()) {
            tag = g_stub_tags[slot_id];
        }
    }
    obs::MarkUnimplemented(tag, "runtime:stub-thunk-hit");
    platform::perf::RecordStubHit();
    return 0;
}

uint32_t RegisterStubTag(const std::string& tag) {
    std::lock_guard<std::mutex> lk(g_stub_mu);
    const uint32_t id = static_cast<uint32_t>(g_stub_tags.size());
    g_stub_tags.push_back(tag);
    return id;
}

uint64_t AllocateThunkSlot(StubThunkPool* pool, const std::string& tag) {
    if (!pool) return 0;
    constexpr size_t kSlotStride = 128;
    if (!pool->code_page) {
        pool->capacity_bytes = 256u * 1024u;
        pool->code_page = static_cast<uint8_t*>(
            ::VirtualAlloc(nullptr, pool->capacity_bytes,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!pool->code_page) return 0;
    }
    if ((pool->used_slots + 1) * kSlotStride > pool->capacity_bytes) return 0;

    // Ensure writable before patching (in case called across multiple images on same pool).
    DWORD old_prot = 0;
    ::VirtualProtect(pool->code_page, pool->capacity_bytes, PAGE_READWRITE, &old_prot);

    const uint32_t slot_id = RegisterStubTag(tag);
    const uint64_t target_fn = reinterpret_cast<uint64_t>(&OnStubThunkHit);

    uint8_t* dst = pool->code_page + pool->used_slots * kSlotStride;
    std::memset(dst, 0xCC, kSlotStride);
    // Win64 ABI thunk (23 bytes):
    //   48 83 EC 28         sub rsp, 0x28
    //   B9 <imm32 slot_id>  mov ecx, slot_id
    //   48 B8 <imm64 fn>    mov rax, OnStubThunkHit
    //   FF D0               call rax
    //   48 83 C4 28         add rsp, 0x28
    //   33 C0               xor eax, eax
    //   C3                  ret
    size_t o = 0;
    dst[o++] = 0x48; dst[o++] = 0x83; dst[o++] = 0xEC; dst[o++] = 0x28;
    dst[o++] = 0xB9;
    std::memcpy(dst + o, &slot_id, 4); o += 4;
    dst[o++] = 0x48; dst[o++] = 0xB8;
    std::memcpy(dst + o, &target_fn, 8); o += 8;
    dst[o++] = 0xFF; dst[o++] = 0xD0;
    dst[o++] = 0x48; dst[o++] = 0x83; dst[o++] = 0xC4; dst[o++] = 0x28;
    dst[o++] = 0x33; dst[o++] = 0xC0;
    dst[o++] = 0xC3;

    ++pool->used_slots;
    return reinterpret_cast<uint64_t>(dst);
}

void FinalizeThunkPool(StubThunkPool* pool) {
    if (!pool || !pool->code_page || pool->used_slots == 0) return;
    DWORD old_prot = 0;
    ::VirtualProtect(pool->code_page, pool->capacity_bytes, PAGE_EXECUTE_READ, &old_prot);
    ::FlushInstructionCache(::GetCurrentProcess(), pool->code_page, pool->capacity_bytes);
}

std::string MakeTag(const PeImport& imp) {
    std::string t = imp.module;
    t += '!';
    if (imp.by_ordinal) {
        t += '#';
        t += std::to_string(imp.ordinal);
    } else {
        t += imp.name;
    }
    return t;
}

} // namespace

void StubThunkPool::Release() {
    if (code_page) {
        ::VirtualFree(code_page, 0, MEM_RELEASE);
        code_page = nullptr;
    }
    capacity_bytes = 0;
    used_slots = 0;
}

uint64_t ResolveHostProc(const std::string& module, const std::string& name,
                         uint16_t ordinal, bool by_ordinal) {
    HMODULE h = ::GetModuleHandleA(module.c_str());
    if (!h) {
        h = ::LoadLibraryA(module.c_str());
    }
    if (!h) {
        return 0;
    }
    FARPROC p = by_ordinal
                    ? ::GetProcAddress(h, MAKEINTRESOURCEA(ordinal))
                    : ::GetProcAddress(h, name.c_str());
    return reinterpret_cast<uint64_t>(p);
}

BindStats BindImportsEx(MappedImage& img, const PeInfo& pe, StubThunkPool* thunks,
                        uint64_t trap_addr, GameExportFn game_resolver,
                        void* game_ctx) {
    BindStats st;
    const uint32_t slot = pe.is_pe64 ? 8u : 4u;

    for (const auto& imp : pe.imports) {
        ++st.total;

        // First check if a mapped local game DLL supplies this module!
        uint64_t game_addr = 0;
        if (game_resolver) {
            game_addr = game_resolver(game_ctx, imp.module, imp.name, imp.ordinal, imp.by_ordinal);
        }

        uint64_t addr = 0;
        if (game_addr != 0) {
            ++st.game;
            ++st.game_resolved;
            addr = game_addr;
        } else {
            const std::string_view name_sv =
                imp.by_ordinal ? std::string_view{} : std::string_view{imp.name};
            const Resolution res = Resolve(imp.module, name_sv, imp.ordinal, /*importing*/ {});

            switch (res.outcome) {
                case Outcome::HleReplacement:
                    ++st.hle;
                    addr = reinterpret_cast<uint64_t>(res.fn);
                    break;
                case Outcome::HostDll:
                    ++st.host;
                    if (!imp.by_ordinal && thunks) {
                        if (void* ov = platform::LookupHostOverride(imp.module, imp.name)) {
                            addr = reinterpret_cast<uint64_t>(ov);
                        }
                    }
                    if (!addr) {
                        addr = ResolveHostProc(imp.module, imp.name, imp.ordinal, imp.by_ordinal);
                    }
                    if (addr) ++st.host_resolved;
                    break;
                case Outcome::GameDll:
                    ++st.game;
                    break;
                case Outcome::Stub:
                    ++st.stub;
                    addr = reinterpret_cast<uint64_t>(res.fn);
                    break;
            }
        }

        if (addr == 0) {
            uint64_t stub_fn = thunks ? AllocateThunkSlot(thunks, MakeTag(imp)) : 0;
            addr = stub_fn ? stub_fn : trap_addr;
            ++st.trapped;
        } else {
            ++st.bound;
            const bool trace_bvh = (_strnicmp(imp.module.c_str(), "xboxbvh", 7) == 0) ||
                                   (pe.is_dll && pe.imports.size() == 57 && game_addr == 0);
            if (((!pe.is_dll && game_addr == 0) || trace_bvh) && thunks && !ShouldSkipTrace(imp.name)) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) &&
                    (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
                    addr = AllocateTraceWrapper(thunks, MakeTag(imp), addr);
                }
            }
        }

        if (imp.iat_rva != 0 && imp.iat_rva <= img.size &&
            slot <= img.size - imp.iat_rva && img.base) {
            if (pe.is_pe64) {
                std::memcpy(img.base + imp.iat_rva, &addr, 8);
            } else {
                const uint32_t a32 = static_cast<uint32_t>(addr);
                std::memcpy(img.base + imp.iat_rva, &a32, 4);
            }
        }
    }

    FinalizeThunkPool(thunks);
    OBS_INFO("binder",
             "bound %zu imports: hle=%zu host=%zu(res=%zu) game=%zu(res=%zu) stub=%zu | real=%zu trap=%zu",
             st.total, st.hle, st.host, st.host_resolved, st.game, st.game_resolved, st.stub,
             st.bound, st.trapped);
    return st;
}

BindStats BindImports(MappedImage& img, const PeInfo& pe, uint64_t trap_addr) {
    return BindImportsEx(img, pe, nullptr, trap_addr, nullptr, nullptr);
}

#else  // non-Windows

void StubThunkPool::Release() {}
uint64_t ResolveHostProc(const std::string&, const std::string&, uint16_t, bool) {
    return 0;
}
BindStats BindImportsEx(MappedImage&, const PeInfo&, StubThunkPool*, uint64_t, GameExportFn, void*) {
    return BindStats{};
}
BindStats BindImports(MappedImage&, const PeInfo&, uint64_t) {
    return BindStats{};
}

#endif

} // namespace loader

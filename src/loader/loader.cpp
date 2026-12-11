// loader/loader.cpp — Full unpacked PE64/PE32+ loader & clean-room execution host:
//   parse PE -> map EXE + local GameDlls -> mount VFS G:\ -> bind imports (HLE,
//   host CRT, GameDll, W^X logging stub thunks) -> register .pdata -> ProtectExecutable ->
//   run DllMain + .tls callbacks + entry point on guest worker thread -> clean shutdown.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "loader/loader.h"
#include "loader/image_mapper.h"
#include "loader/import_binder.h"
#include "loader/import_resolver.h"
#include "loader/pe_image.h"
#include "observability/crash.h"
#include "observability/trace.h"
#include "platform/emu_config.h"
#include "platform/hle_input.h"
#include "platform/hle_registry.h"
#include "vfs/vfs.h"

#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace loader {
namespace {

std::string LowerStr(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

struct MappedModule {
    std::string name_lower;
    std::string path;
    PeInfo      pe;
    MappedImage img;
};

struct GuestTlsSlot {
    uint32_t              slot = 0;
    uint8_t*              mod_base = nullptr;
    const uint8_t*        raw_src = nullptr;
    size_t                raw_size = 0;
    size_t                zero_fill = 0;
    std::vector<uint32_t> callbacks;
};

struct ModuleTable {
    std::vector<std::unique_ptr<MappedModule>> ordered;  // dependencies before exe
    std::unordered_map<std::string, MappedModule*> by_name;
    std::vector<GuestTlsSlot> tls_slots;
    uint32_t                  tls_next_slot = 256;
    uint32_t                  exe_tls_slot = 0;
};

uint64_t LookupGameExportAddr(void* ctx, const std::string& module,
                              const std::string& name, uint16_t ordinal,
                              bool by_ordinal) {
    auto* mt = static_cast<ModuleTable*>(ctx);
    if (!mt) return 0;

    auto resolve_fwd = [&](const std::string& fwd) -> uint64_t {
        if (fwd.empty()) return 0;
        const size_t dot = fwd.rfind('.');
        if (dot == std::string::npos) return 0;
        std::string fmod = LowerStr(fwd.substr(0, dot));
        if (fmod.find('.') == std::string::npos) fmod += ".dll";
        const std::string fsym = fwd.substr(dot + 1);
        uint16_t ford = 0;
        bool fby_ord = false;
        if (!fsym.empty() && fsym[0] == '#') {
            fby_ord = true;
            ford = static_cast<uint16_t>(std::atoi(fsym.c_str() + 1));
        }
        // Check HLE/passthrough first, then host DLL, then another guest DLL
        if (void* h = platform::LookupHle(fmod, fby_ord ? std::string_view{} : std::string_view(fsym), ford)) {
            return reinterpret_cast<uint64_t>(h);
        }
        if (uint64_t g = LookupGameExportAddr(ctx, fmod, fby_ord ? std::string{} : fsym, ford, fby_ord)) {
            return g;
        }
        return ResolveHostProc(fmod, fsym, ford, fby_ord);
    };

    auto find_in = [&](MappedModule* mod) -> uint64_t {
        if (!mod || !mod->img.base) return 0;
        const PeExport* ex = FindExport(mod->pe, name, ordinal, by_ordinal);
        if (!ex) {
            OBS_WARN("loader", "guest export MISS in %s: %s (#%u)",
                     mod->name_lower.c_str(), by_ordinal ? "" : name.c_str(), ordinal);
            return 0;
        }
        if (ex->rva != 0) {
            return reinterpret_cast<uint64_t>(mod->img.base + ex->rva);
        }
        if (!ex->forwarder.empty()) {
            const uint64_t faddr = resolve_fwd(ex->forwarder);
            OBS_INFO("loader", "guest export FWD %s!%s -> %s (addr=0x%llx)",
                     mod->name_lower.c_str(), by_ordinal ? "#" : name.c_str(),
                     ex->forwarder.c_str(), static_cast<unsigned long long>(faddr));
            return faddr;
        }
        return 0;
    };

    if (!module.empty()) {
        auto it = mt->by_name.find(LowerStr(module));
        return (it != mt->by_name.end()) ? find_in(it->second) : 0;
    }
    for (const auto& m : mt->ordered) {
        if (uint64_t a = find_in(m.get())) return a;
    }
    return 0;
}

void* GuestExportResolverBridge(void* ctx, std::string_view module,
                                std::string_view name, uint16_t ordinal) {
    const uint64_t a = LookupGameExportAddr(ctx, std::string(module), std::string(name),
                                            ordinal, name.empty());
    return reinterpret_cast<void*>(static_cast<uintptr_t>(a));
}

void* GuestModuleResolverBridge(void* ctx, std::string_view module) {
    auto* mt = static_cast<ModuleTable*>(ctx);
    if (!mt || module.empty()) return nullptr;
    std::string key = LowerStr(module);
    if (auto it = mt->by_name.find(key); it != mt->by_name.end() && it->second) {
        return it->second->img.base;
    }
    if (key.find('.') == std::string::npos) {
        key += ".dll";
        if (auto it = mt->by_name.find(key); it != mt->by_name.end() && it->second) {
            return it->second->img.base;
        }
    }
    return nullptr;
}

bool TryMapLocalDllRecursive(const std::string& game_dir, const std::string& mod_name,
                             ModuleTable* mt) {
    const std::string key = LowerStr(mod_name);
    if (mt->by_name.count(key)) return true;
    // Never load local files shadowed by our console HLE or host CRT allowlist.
    if (platform::HasHleModule(key)) return false;

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path cand = fs::path(game_dir) / mod_name;
    if (!fs::exists(cand, ec) || !fs::is_regular_file(cand, ec)) return false;

    auto mod = std::make_unique<MappedModule>();
    mod->name_lower = key;
    mod->path = cand.string();

    std::string err;
    if (!ParsePe(mod->path, &mod->pe, &err) || mod->pe.machine != kMachineAmd64) {
        OBS_WARN("loader", "ignoring local DLL %s: %s", mod->path.c_str(), err.c_str());
        return false;
    }
    constexpr uint64_t kImportTrap = 0xBADC0DE0DEAD0000ULL;
    if (!MapImage(mod->path, mod->pe, kImportTrap, &mod->img, &err)) {
        OBS_WARN("loader", "failed mapping local DLL %s: %s", mod->path.c_str(), err.c_str());
        return false;
    }

    MappedModule* raw = mod.get();
    mt->by_name[key] = raw;

    // Recursively map any dependencies first.
    for (const auto& imp : raw->pe.imports) {
        TryMapLocalDllRecursive(game_dir, imp.module, mt);
    }
    mt->ordered.push_back(std::move(mod));
    OBS_INFO("loader", "mapped guest DLL %s at %p (exports=%zu)",
             key.c_str(), static_cast<void*>(raw->img.base), raw->pe.exports.size());
    return true;
}

struct GuestAddrCtx {
    ModuleTable*  mods = nullptr;
    MappedModule* exe = nullptr;
};

void* GuestAddrLookupBridge(void* ctx, const void* addr, std::string* out_name) {
    auto* ac = static_cast<GuestAddrCtx*>(ctx);
    if (!ac || !addr) return nullptr;
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    if (ac->exe && ac->exe->img.base) {
        const uintptr_t b = reinterpret_cast<uintptr_t>(ac->exe->img.base);
        if (p >= b && p < b + ac->exe->img.size) {
            if (out_name) *out_name = ac->exe->name_lower;
            return ac->exe->img.base;
        }
    }
    if (ac->mods) {
        for (const auto& m : ac->mods->ordered) {
            if (!m || !m->img.base) continue;
            const uintptr_t b = reinterpret_cast<uintptr_t>(m->img.base);
            if (p >= b && p < b + m->img.size) {
                if (out_name) *out_name = m->name_lower;
                return m->img.base;
            }
        }
    }
    return nullptr;
}

#ifdef _WIN32
struct GuestRunContext {
    ModuleTable*  mods = nullptr;
    MappedModule* exe = nullptr;
    int           exit_code = 0;
    bool          crashed = false;
    uint32_t      exception_code = 0;
    uint64_t      exception_addr = 0;
};

static std::atomic<int> g_safe_probe_depth{0};

static bool SafeReadU64Raw(const uint64_t* p, uint64_t* out) {
    __try {
        *out = *p;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeReadU64(const uint64_t* p, uint64_t* out) {
    g_safe_probe_depth.fetch_add(1, std::memory_order_relaxed);
    const bool ok = SafeReadU64Raw(p, out);
    g_safe_probe_depth.fetch_sub(1, std::memory_order_relaxed);
    return ok;
}

static void RegisterModuleTlsSlot(ModuleTable* mt, MappedModule* mod, bool is_exe) {
    if (!mt || !mod || !mod->img.base) return;
    if (mod->pe.tls_dir_rva == 0 || mod->pe.tls_index_rva == 0) return;

    const uint32_t slot = mt->tls_next_slot++;
    std::memcpy(mod->img.base + mod->pe.tls_index_rva, &slot, sizeof(slot));
    if (is_exe) {
        mt->exe_tls_slot = slot;
    }

    GuestTlsSlot gs{};
    gs.slot = slot;
    gs.mod_base = mod->img.base;
    if (mod->pe.tls_raw_end_rva > mod->pe.tls_raw_start_rva) {
        gs.raw_src = mod->img.base + mod->pe.tls_raw_start_rva;
        gs.raw_size = static_cast<size_t>(mod->pe.tls_raw_end_rva - mod->pe.tls_raw_start_rva);
    }
    gs.zero_fill = mod->pe.tls_zero_fill;
    gs.callbacks = mod->pe.tls_callbacks;
    mt->tls_slots.push_back(std::move(gs));
    OBS_INFO("loader", "assigned TLS slot #%u for %s (raw=%zu zero=%u cbs=%zu)",
             slot, mod->name_lower.c_str(), gs.raw_size, mod->pe.tls_zero_fill,
             mod->pe.tls_callbacks.size());
}

struct GuestTlsThreadState {
    uint64_t* table = nullptr;
    uint64_t  exe_blk = 0;
    uint32_t  exe_slot = 0;
    uint32_t  guest_slot_ids[32]{};
    uint64_t  guest_blks[32]{};
    size_t    num_guest = 0;
};

static DWORD GetGuestTlsStateSlot() {
    static const DWORD slot = ::TlsAlloc();
    return slot;
}

static GuestTlsThreadState* GetOrCreateGuestTlsState() {
    const DWORD slot = GetGuestTlsStateSlot();
    if (slot == TLS_OUT_OF_INDEXES) return nullptr;
    auto* st = static_cast<GuestTlsThreadState*>(::TlsGetValue(slot));
    if (!st) {
        st = new GuestTlsThreadState{};
        ::TlsSetValue(slot, st);
    }
    return st;
}

static void GuestTlsSyncBridge(void*) {
    const DWORD slot = GetGuestTlsStateSlot();
    if (slot == TLS_OUT_OF_INDEXES) return;
    auto* st = static_cast<GuestTlsThreadState*>(::TlsGetValue(slot));
    if (!st || !st->table) return;
    const uint64_t cur = __readgsqword(0x58);
    if (cur == reinterpret_cast<uint64_t>(st->table)) return;
    const size_t total_slots = 512;
    auto* fresh = static_cast<uint64_t*>(
        ::HeapAlloc(::GetProcessHeap(), HEAP_ZERO_MEMORY, total_slots * sizeof(uint64_t)));
    if (!fresh) return;
    if (cur != 0) {
        const auto* host_tbl = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(cur));
        for (size_t i = 1; i < 192; ++i) {
            uint64_t val = 0;
            if (!SafeReadU64(&host_tbl[i], &val)) break;
            if (val != 0) fresh[i] = val;
        }
    }
    for (size_t k = 0; k < st->num_guest; ++k) {
        if (st->guest_slot_ids[k] < total_slots) {
            fresh[st->guest_slot_ids[k]] = st->guest_blks[k];
        }
    }
    if (st->exe_blk != 0) {
        fresh[0] = st->exe_blk;
        if (st->exe_slot != 0) fresh[st->exe_slot] = st->exe_blk;
    }
    st->table = fresh;
    __writegsqword(0x58, reinterpret_cast<DWORD64>(fresh));
}

static uint64_t InstallGuestTlsOnCurrentThread(const ModuleTable* mt, bool run_thread_attach) {
    if (!mt || mt->tls_slots.empty()) return 0;
    const uint64_t orig_val = __readgsqword(0x58);
    const uint64_t* orig = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(orig_val));

    const size_t total_slots = std::max<size_t>(512, mt->tls_next_slot + 64);
    auto* table = static_cast<uint64_t*>(
        ::HeapAlloc(::GetProcessHeap(), HEAP_ZERO_MEMORY, total_slots * sizeof(uint64_t)));
    if (!table) return 0;

    if (orig) {
        for (size_t i = 0; i < 192; ++i) {
            uint64_t v = 0;
            if (!SafeReadU64(&orig[i], &v)) break;
            table[i] = v;
        }
    }

    for (const auto& gs : mt->tls_slots) {
        if (gs.slot >= total_slots) continue;
        const size_t blk_sz = std::max<size_t>(64, gs.raw_size + gs.zero_fill);
        void* blk = ::VirtualAlloc(nullptr, blk_sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (blk && gs.raw_src && gs.raw_size > 0) {
            std::memcpy(blk, gs.raw_src, gs.raw_size);
        }
        table[gs.slot] = reinterpret_cast<uint64_t>(blk);
    }
    // Mirror the guest EXE's .tls block into slot 0 too: EXEs built with MSVC /GA
    // hardcode gs:[0x58][0] instead of indexing via _tls_index.
    if (GuestTlsThreadState* st = GetOrCreateGuestTlsState()) {
        st->table = table;
        st->exe_blk = (mt->exe_tls_slot != 0 && mt->exe_tls_slot < total_slots) ? table[mt->exe_tls_slot] : 0;
        st->exe_slot = mt->exe_tls_slot;
        st->num_guest = 0;
        for (const auto& gs : mt->tls_slots) {
            if (gs.slot < total_slots && st->num_guest < 32) {
                st->guest_slot_ids[st->num_guest] = gs.slot;
                st->guest_blks[st->num_guest] = table[gs.slot];
                ++st->num_guest;
            }
        }
    }
    if (mt->exe_tls_slot != 0 && mt->exe_tls_slot < total_slots && table[mt->exe_tls_slot] != 0) {
        table[0] = table[mt->exe_tls_slot];
    }

    __writegsqword(0x58, reinterpret_cast<DWORD64>(table));

    if (run_thread_attach) {
        for (const auto& gs : mt->tls_slots) {
            for (uint32_t cb_rva : gs.callbacks) {
                using TlsFn = void (NTAPI*)(PVOID, DWORD, PVOID);
                auto fn = reinterpret_cast<TlsFn>(gs.mod_base + cb_rva);
                fn(gs.mod_base, DLL_THREAD_ATTACH, nullptr);
            }
        }
    }
    return orig_val;
}

static void GuestThreadInitBridge(void* ctx) {
    (void)InstallGuestTlsOnCurrentThread(static_cast<const ModuleTable*>(ctx), true);
}

static LONG FilterSeh(EXCEPTION_POINTERS* ep, GuestRunContext* ctx) {
    if (ep && ep->ExceptionRecord) {
        ctx->crashed = true;
        ctx->exception_code = ep->ExceptionRecord->ExceptionCode;
        ctx->exception_addr = reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress);

        auto format_sym = [&](uint64_t addr, char* out_buf, size_t cap) -> bool {
            const uint64_t eb = reinterpret_cast<uint64_t>(ctx->exe->img.base);
            if (addr >= eb && addr < eb + ctx->exe->img.size) {
                std::snprintf(out_buf, cap, "%s+0x%llx", ctx->exe->name_lower.c_str(),
                              static_cast<unsigned long long>(addr - eb));
                return true;
            }
            if (ctx->mods) {
                for (const auto& m : ctx->mods->ordered) {
                    const uint64_t mb = reinterpret_cast<uint64_t>(m->img.base);
                    if (addr >= mb && addr < mb + m->img.size) {
                        std::snprintf(out_buf, cap, "%s+0x%llx", m->name_lower.c_str(),
                                      static_cast<unsigned long long>(addr - mb));
                        return true;
                    }
                }
            }
            out_buf[0] = '\0';
            return false;
        };

        const uint64_t base = reinterpret_cast<uint64_t>(ctx->exe->img.base);
        const uint64_t rva = (ctx->exception_addr >= base &&
                              ctx->exception_addr < base + ctx->exe->img.size)
                                 ? (ctx->exception_addr - base)
                                 : 0;
        const uint64_t info0 = ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0;
        const uint64_t info1 = ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
        {
            char raw[256];
            int rn = std::snprintf(raw, sizeof(raw),
                                   "[SEH] code=0x%08x rip=0x%llx (rva=0x%llx) info0=0x%llx info1=0x%llx\n",
                                   ctx->exception_code,
                                   static_cast<unsigned long long>(ctx->exception_addr),
                                   static_cast<unsigned long long>(rva),
                                   static_cast<unsigned long long>(info0),
                                   static_cast<unsigned long long>(info1));
            if (rn > 0) {
                DWORD wr = 0;
                ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), raw, static_cast<DWORD>(rn), &wr, nullptr);
            }
        }
        OBS_ERROR("loader", "SEH exception code=0x%08x rip=0x%llx (rva=0x%llx) info0=0x%llx info1=0x%llx",
                  ctx->exception_code,
                  static_cast<unsigned long long>(ctx->exception_addr),
                  static_cast<unsigned long long>(rva),
                  static_cast<unsigned long long>(info0),
                  static_cast<unsigned long long>(info1));
        {
            HMODULE hmod = nullptr;
            if (::GetModuleHandleExA(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCSTR>(ctx->exception_addr), &hmod) && hmod) {
                char modpath[MAX_PATH]{};
                ::GetModuleFileNameA(hmod, modpath, MAX_PATH);
                const uint64_t mod_off = ctx->exception_addr - reinterpret_cast<uintptr_t>(hmod);
                OBS_ERROR("loader", "SEH host_mod=%s +0x%llx", modpath, static_cast<unsigned long long>(mod_off));
            }
        }

        if (info1 != 0) {
            MEMORY_BASIC_INFORMATION mbi{};
            const SIZE_T vq = ::VirtualQuery(reinterpret_cast<LPCVOID>(info1), &mbi, sizeof(mbi));
            char target_sym[128]{};
            if (!format_sym(info1, target_sym, sizeof(target_sym))) {
                std::snprintf(target_sym, sizeof(target_sym), "<external>");
            }
            if (vq != 0) {
                OBS_ERROR("loader", "SEH target: sym=%s alloc=%p base=%p size=0x%llx state=0x%lx prot=0x%lx allocProt=0x%lx type=0x%lx",
                          target_sym,
                          mbi.AllocationBase, mbi.BaseAddress,
                          static_cast<unsigned long long>(mbi.RegionSize),
                          static_cast<unsigned long>(mbi.State),
                          static_cast<unsigned long>(mbi.Protect),
                          static_cast<unsigned long>(mbi.AllocationProtect),
                          static_cast<unsigned long>(mbi.Type));
            } else {
                OBS_ERROR("loader", "SEH target: sym=%s VirtualQuery failed err=%lu",
                          target_sym,
                          ::GetLastError());
            }
        }
        {
            uint64_t m6 = 0, m5 = 0, m4 = 0, m3 = 0, m2 = 0, m1 = 0, b0 = 0, b1 = 0;
            (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr - 48), &m6);
            (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr - 40), &m5);
            (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr - 32), &m4);
            (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr - 24), &m3);
            (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr - 16), &m2);
            (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr - 8), &m1);
            if (SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr), &b0)) {
                (void)SafeReadU64(reinterpret_cast<const uint64_t*>(ctx->exception_addr + 8), &b1);
                OBS_ERROR("loader", "SEH code_bytes: [-48:%016llx %016llx %016llx %016llx] [-16:%016llx %016llx] [0:%016llx %016llx]",
                          static_cast<unsigned long long>(m6),
                          static_cast<unsigned long long>(m5),
                          static_cast<unsigned long long>(m4),
                          static_cast<unsigned long long>(m3),
                          static_cast<unsigned long long>(m2),
                          static_cast<unsigned long long>(m1),
                          static_cast<unsigned long long>(b0),
                          static_cast<unsigned long long>(b1));
            }
        }

        if (ep->ContextRecord) {
            const CONTEXT* c = ep->ContextRecord;
            OBS_ERROR("loader", "SEH regs: rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsp=0x%llx rbp=0x%llx",
                      static_cast<unsigned long long>(c->Rax),
                      static_cast<unsigned long long>(c->Rcx),
                      static_cast<unsigned long long>(c->Rdx),
                      static_cast<unsigned long long>(c->Rbx),
                      static_cast<unsigned long long>(c->Rsp),
                      static_cast<unsigned long long>(c->Rbp));
            OBS_ERROR("loader", "SEH regs2: rsi=0x%llx rdi=0x%llx r8=0x%llx r9=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx",
                      static_cast<unsigned long long>(c->Rsi),
                      static_cast<unsigned long long>(c->Rdi),
                      static_cast<unsigned long long>(c->R8),
                      static_cast<unsigned long long>(c->R9),
                      static_cast<unsigned long long>(c->R12),
                      static_cast<unsigned long long>(c->R13),
                      static_cast<unsigned long long>(c->R14),
                      static_cast<unsigned long long>(c->R15));
            {
                uint64_t sq[16]{};
                for (int k = 0; k < 16; ++k) {
                    (void)SafeReadU64(reinterpret_cast<const uint64_t*>(c->Rsp + k * 8), &sq[k]);
                }
                OBS_ERROR("loader", "SEH sp+60..78: [+60:%llx +68:%llx +70:%llx +78:%llx]",
                          static_cast<unsigned long long>(sq[12]),
                          static_cast<unsigned long long>(sq[13]),
                          static_cast<unsigned long long>(sq[14]),
                          static_cast<unsigned long long>(sq[15]));
                uint64_t rcxd[4]{};
                for (int k = 0; k < 4; ++k) {
                    (void)SafeReadU64(reinterpret_cast<const uint64_t*>(c->Rcx + k * 8), &rcxd[k]);
                }
                OBS_ERROR("loader", "SEH *rcx=[%llx %llx %llx %llx]",
                          static_cast<unsigned long long>(rcxd[0]),
                          static_cast<unsigned long long>(rcxd[1]),
                          static_cast<unsigned long long>(rcxd[2]),
                          static_cast<unsigned long long>(rcxd[3]));
                if (ep->ExceptionRecord->ExceptionCode == 0xE06D7363u && info1 >= 0x10000ull) {
                    uint64_t exq[6]{};
                    for (int k = 0; k < 6; ++k) {
                        (void)SafeReadU64(reinterpret_cast<const uint64_t*>(info1 + k * 8), &exq[k]);
                    }
                    OBS_ERROR("loader", "SEH CxxObj[%llx]: [%llx %llx %llx %llx %llx %llx]",
                              static_cast<unsigned long long>(info1),
                              static_cast<unsigned long long>(exq[0]),
                              static_cast<unsigned long long>(exq[1]),
                              static_cast<unsigned long long>(exq[2]),
                              static_cast<unsigned long long>(exq[3]),
                              static_cast<unsigned long long>(exq[4]),
                              static_cast<unsigned long long>(exq[5]));
                }
            }

            const uint64_t probes[] = {info1, c->Rcx, c->Rsi, c->Rdx, c->Rax, c->R12, c->R13};
            platform::DumpCrashDiagnostics(probes, sizeof(probes) / sizeof(probes[0]));

            // Walk raw stack slots matching mapped guest modules OR host DLLs to capture caller chain.
            char chain[2048]{};
            size_t chain_len = 0;
            const uint64_t* sp = reinterpret_cast<const uint64_t*>(c->Rsp);
            int hits = 0;
            for (int i = 0; i < 512 && hits < 28; ++i) {
                uint64_t val = 0;
                if (!SafeReadU64(&sp[i], &val)) break;
                char sym[192]{};
                bool ok_sym = format_sym(val, sym, sizeof(sym));
                if (!ok_sym && val > 0x7FF000000000ULL) {
                    HMODULE hm = nullptr;
                    if (::GetModuleHandleExA(
                            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(val), &hm) && hm) {
                        char mp[MAX_PATH]{};
                        ::GetModuleFileNameA(hm, mp, MAX_PATH);
                        const char* fname = std::strrchr(mp, '\\');
                        std::snprintf(sym, sizeof(sym), "%s+0x%llx",
                                      fname ? fname + 1 : mp,
                                      static_cast<unsigned long long>(val - reinterpret_cast<uintptr_t>(hm)));
                        ok_sym = true;
                    }
                }
                if (ok_sym) {
                    const int w = std::snprintf(chain + chain_len, sizeof(chain) - chain_len,
                                                "%s%s", chain_len ? " <- " : "", sym);
                    if (w > 0 && chain_len + static_cast<size_t>(w) < sizeof(chain)) {
                        chain_len += static_cast<size_t>(w);
                    }
                    ++hits;
                }
            }
            if (chain_len > 0) {
                OBS_ERROR("loader", "SEH stack: %s", chain);
            }
            {
                char gchain[1500]{};
                size_t glen = 0;
                int ghits = 0;
                for (int i = 0; i < 1024 && ghits < 24; ++i) {
                    uint64_t val = 0;
                    if (!SafeReadU64(&sp[i], &val)) break;
                    char sym[192]{};
                    if (format_sym(val, sym, sizeof(sym))) {
                        const int w = std::snprintf(gchain + glen, sizeof(gchain) - glen,
                                                    "%s%s", ghits ? " <- " : "", sym);
                        if (w > 0 && glen + static_cast<size_t>(w) < sizeof(gchain)) {
                            glen += static_cast<size_t>(w);
                        }
                        ++ghits;
                    }
                }
                if (glen > 0) {
                    OBS_ERROR("loader", "SEH guest_stack: %s", gchain);
                }
            }
            {
                CONTEXT uc = *c;
                char uchain[1500]{};
                size_t ulen = 0;
                int uhits = 0;
                for (int fi = 0; fi < 20; ++fi) {
                    DWORD64 img_base = 0;
                    PRUNTIME_FUNCTION rf = ::RtlLookupFunctionEntry(uc.Rip, &img_base, nullptr);
                    if (rf) {
                        void* hdata = nullptr;
                        DWORD64 est = 0;
                        ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, img_base, uc.Rip, rf, &uc, &hdata, &est, nullptr);
                    } else {
                        uint64_t next_rip = 0;
                        if (!SafeReadU64(reinterpret_cast<const uint64_t*>(uc.Rsp), &next_rip) || !next_rip) break;
                        uc.Rip = next_rip;
                        uc.Rsp += 8;
                    }
                    if (!uc.Rip) break;
                    char sym[192]{};
                    if (!format_sym(uc.Rip, sym, sizeof(sym))) {
                        HMODULE hm = nullptr;
                        if (::GetModuleHandleExA(
                                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>(uc.Rip), &hm) && hm) {
                            char mp[MAX_PATH]{};
                            ::GetModuleFileNameA(hm, mp, MAX_PATH);
                            const char* fname = std::strrchr(mp, '\\');
                            fname = fname ? fname + 1 : mp;
                            std::snprintf(sym, sizeof(sym), "%s+0x%llx", fname,
                                          static_cast<unsigned long long>(uc.Rip - reinterpret_cast<uintptr_t>(hm)));
                        } else {
                            std::snprintf(sym, sizeof(sym), "0x%llx", static_cast<unsigned long long>(uc.Rip));
                        }
                    }
                    const int w = std::snprintf(uchain + ulen, sizeof(uchain) - ulen, "%s%s", uhits ? " <- " : "", sym);
                    if (w > 0 && ulen + static_cast<size_t>(w) < sizeof(uchain)) ulen += static_cast<size_t>(w);
                    ++uhits;
                }
                if (ulen > 0) OBS_ERROR("loader", "SEH real_unwind: %s", uchain);
            }
            const uint64_t gs58 = __readgsqword(0x58);
            uint64_t exe_tls_blk = 0;
            uint32_t exe_tls_idx = 0;
            if (ctx->exe && ctx->exe->pe.tls_index_rva != 0 && ctx->exe->img.base) {
                std::memcpy(&exe_tls_idx, ctx->exe->img.base + ctx->exe->pe.tls_index_rva, 4);
                if (gs58) (void)SafeReadU64(reinterpret_cast<const uint64_t*>(gs58 + static_cast<uint64_t>(exe_tls_idx) * 8), &exe_tls_blk);
            }
            uint64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0;
            if (gs58) {
                (void)SafeReadU64(reinterpret_cast<const uint64_t*>(gs58 + 0), &t0);
                (void)SafeReadU64(reinterpret_cast<const uint64_t*>(gs58 + 8), &t1);
                (void)SafeReadU64(reinterpret_cast<const uint64_t*>(gs58 + 16), &t2);
                (void)SafeReadU64(reinterpret_cast<const uint64_t*>(gs58 + 24), &t3);
            }
            OBS_ERROR("loader", "SEH TLS: gs58=0x%llx exe_idx=%u exe_blk=0x%llx s0..3=[%llx %llx %llx %llx]",
                      static_cast<unsigned long long>(gs58), exe_tls_idx,
                      static_cast<unsigned long long>(exe_tls_blk),
                      static_cast<unsigned long long>(t0), static_cast<unsigned long long>(t1),
                      static_cast<unsigned long long>(t2), static_cast<unsigned long long>(t3));
            if (ctx->mods) {
                for (const auto& m : ctx->mods->ordered) {
                    OBS_ERROR("loader", "MOD: %s [%p .. %p)", m->name_lower.c_str(),
                              static_cast<void*>(m->img.base),
                              static_cast<void*>(m->img.base + m->img.size));
                }
            }
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static GuestRunContext* g_veh_ctx = nullptr;
static std::atomic<bool> g_veh_logged{false};

// Decode the base GP register of the first memory operand of the x64 instruction at p.
// Handles legacy prefixes, REX, 2/3-byte VEX, 0F/0F38/0F3A escapes, ModRM + SIB.
// Returns a pointer to that register in C, or nullptr if there is no simple [base+...] operand.
static uint64_t* DecodeMemBaseReg(const uint8_t* p, CONTEXT& C) {
    bool rex_b = false;
    for (;;) { // legacy prefixes
        const uint8_t b = *p;
        if (b==0xF0||b==0xF2||b==0xF3||b==0x2E||b==0x36||b==0x3E||b==0x26||
            b==0x64||b==0x65||b==0x66||b==0x67) { ++p; continue; }
        break;
    }
    const uint8_t b0 = *p;
    if (b0==0xC5) {            // VEX2: C5 <byte1> opcode  (B,X implicitly 0)
        p += 2; ++p;
    } else if (b0==0xC4) {     // VEX3: C4 <byte1> <byte2> opcode ; VEX.B = inverted bit5 of byte1
        rex_b = !(p[1] & 0x20);
        p += 3; ++p;
    } else {
        if ((b0 & 0xF0)==0x40) { rex_b = (b0 & 0x01)!=0; ++p; }  // REX
        if (*p==0x0F) { ++p; if (*p==0x38 || *p==0x3A) ++p; }    // 0F / 0F38 / 0F3A escape
        ++p;                                                     // opcode
    }
    const uint8_t modrm = *p++;
    const uint8_t mod = modrm >> 6, rm = modrm & 7;
    if (mod==3) return nullptr;                 // register-direct, no memory operand
    int base_idx;
    if (rm==4) {                                // SIB
        const uint8_t sib = *p++;
        const uint8_t base = sib & 7;
        if (base==5 && mod==0) return nullptr;  // disp32 with no base
        base_idx = base | (rex_b?8:0);
    } else if (rm==5 && mod==0) {
        return nullptr;                         // RIP-relative
    } else {
        base_idx = rm | (rex_b?8:0);
    }
    uint64_t* gp[16] = {&C.Rax,&C.Rcx,&C.Rdx,&C.Rbx,&C.Rsp,&C.Rbp,&C.Rsi,&C.Rdi,
                        &C.R8,&C.R9,&C.R10,&C.R11,&C.R12,&C.R13,&C.R14,&C.R15};
    return (base_idx>=0 && base_idx<16) ? gp[base_idx] : nullptr;
}

static LONG CALLBACK OnVectoredDiag(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (g_safe_probe_depth.load(std::memory_order_relaxed) > 0) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Allow bounded non-fatal guest __debugbreak() checks to proceed after logging, so out-of-core diagnostics can trace past assert/budget checks.
    if (code == EXCEPTION_BREAKPOINT && ep->ContextRecord && g_veh_ctx && g_veh_ctx->exe) {
        const uint64_t rip = reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress);
        const uint64_t eb = reinterpret_cast<uint64_t>(g_veh_ctx->exe->img.base);
        if (eb && rip >= eb && rip < eb + g_veh_ctx->exe->img.size) {
            uint64_t op = 0;
            if (SafeReadU64(reinterpret_cast<const uint64_t*>(rip), &op) && (op & 0xFFu) == 0xCCu) {
                static std::atomic<int> g_guest_bp{0};
                const int bpn = g_guest_bp.fetch_add(1);
                if (bpn < 1000000) {
                    if (bpn < 16 || (bpn % 4096) == 0)
                        OBS_WARN("loader", "guest __debugbreak() #%d at rva=0x%llx rax=0x%llx -> continuing (+1)",
                                 bpn, static_cast<unsigned long long>(rip - eb),
                                 static_cast<unsigned long long>(ep->ContextRecord->Rax));
                    ep->ContextRecord->Rip += 1;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
        }
    }
    // Bounded experiment: survive guest null-pointer access violations by pointing the faulting
    // base register at a scratch page and retrying the instruction, to trace how far boot gets past
    // a semantic null deref we can't fix without guest symbols. Mirrors the bounded __debugbreak()
    // continue above. Diagnostic only, and OFF by default: it corrupts the base register for
    // downstream use so it cascades into wild accesses. Enable with XBSX_AV_SURVIVE=1.
    static const bool s_av_survive = (::GetEnvironmentVariableA("XBSX_AV_SURVIVE", nullptr, 0) != 0);
    if (s_av_survive && code == EXCEPTION_ACCESS_VIOLATION && ep->ContextRecord && g_veh_ctx && g_veh_ctx->exe &&
        ep->ExceptionRecord->NumberParameters >= 2) {
        const uint64_t fault = ep->ExceptionRecord->ExceptionInformation[1];
        const uint64_t rip   = reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress);
        const uint64_t eb    = reinterpret_cast<uint64_t>(g_veh_ctx->exe->img.base);
        // Only null-page faults from inside the guest image, and only register-base [reg] accesses
        // where the fault address equals a GP register value (so we can identify the base safely).
        if (fault < 0x10000ull && eb && rip >= eb && rip < eb + g_veh_ctx->exe->img.size) {
            static std::atomic<int> g_guest_av{0};
            static uint8_t* g_av_scratch = nullptr;
            const int avn = g_guest_av.fetch_add(1);
            if (avn < 4096) {
                if (!g_av_scratch)
                    g_av_scratch = static_cast<uint8_t*>(
                        ::VirtualAlloc(nullptr, 0x100000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                auto& C = *ep->ContextRecord;
                uint64_t* base = g_av_scratch ? DecodeMemBaseReg(
                    reinterpret_cast<const uint8_t*>(rip), C) : nullptr;
                // Only redirect a base register that is itself null/tiny (a genuine null-base deref),
                // so we don't corrupt a wild but non-null pointer.
                if (base && *base < 0x10000ull) {
                    const uint64_t s = reinterpret_cast<uint64_t>(g_av_scratch) + 0x40000; // mid-buffer
                    const uint64_t old = *base;
                    *base = s - old;  // effective addr = (s-old)+old+index+disp lands inside scratch
                    if (avn < 24 || (avn % 256) == 0)
                        OBS_WARN("loader", "guest null-AV #%d at rva=0x%llx fault=0x%llx base=0x%llx -> redirect+retry",
                                 avn, static_cast<unsigned long long>(rip - eb),
                                 static_cast<unsigned long long>(fault),
                                 static_cast<unsigned long long>(old));
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
        }
    }
    // Log fatal heap/stack corruption (0xC0000374, 0xC0000409) and access violations (first hit) before SEH unwind.
    static std::atomic<int> g_veh_av{0};
    const bool is_fatal = (code == 0xC0000374u || code == 0xC0000409u) && !g_veh_logged.exchange(true);
    const bool is_av = (code == EXCEPTION_ACCESS_VIOLATION) && (g_veh_av.fetch_add(1) < 10);
    if (is_fatal || is_av) {
        char buf[512];
        const uint64_t rip = reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress);
        const uint64_t info0 = ep->ExceptionRecord->NumberParameters >= 1 ? ep->ExceptionRecord->ExceptionInformation[0] : 0;
        const uint64_t info1 = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
        const uint64_t eb = (g_veh_ctx && g_veh_ctx->exe)
                                ? reinterpret_cast<uint64_t>(g_veh_ctx->exe->img.base)
                                : 0ULL;
        const uint64_t rva = (eb && rip >= eb && rip < eb + g_veh_ctx->exe->img.size) ? (rip - eb) : 0ULL;
        int n = std::snprintf(buf, sizeof(buf),
                              "[VEH] code=0x%08lx rip=0x%llx (rva=0x%llx) info0=0x%llx info1=0x%llx tid=%lu\n",
                              static_cast<unsigned long>(code),
                              static_cast<unsigned long long>(rip),
                              static_cast<unsigned long long>(rva),
                              static_cast<unsigned long long>(info0),
                              static_cast<unsigned long long>(info1),
                              static_cast<unsigned long>(::GetCurrentThreadId()));
        DWORD wr = 0;
        if (n > 0) ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &wr, nullptr);
        {
            HMODULE hm = nullptr;
            if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     reinterpret_cast<LPCSTR>(rip), &hm) && hm) {
                char mp[MAX_PATH]{};
                ::GetModuleFileNameA(hm, mp, MAX_PATH);
                n = std::snprintf(buf, sizeof(buf), "[VEH] host_mod=%s+0x%llx\n",
                                  mp, static_cast<unsigned long long>(rip - reinterpret_cast<uintptr_t>(hm)));
                if (n > 0) ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &wr, nullptr);
            }
        }
        if (ep->ContextRecord && g_veh_ctx && g_veh_ctx->exe) {
            const CONTEXT* c = ep->ContextRecord;
            n = std::snprintf(buf, sizeof(buf),
                              "[VEH] rcx=0x%llx rdx=0x%llx rbx=0x%llx rsi=0x%llx rdi=0x%llx rsp=0x%llx\n",
                              static_cast<unsigned long long>(c->Rcx),
                              static_cast<unsigned long long>(c->Rdx),
                              static_cast<unsigned long long>(c->Rbx),
                              static_cast<unsigned long long>(c->Rsi),
                              static_cast<unsigned long long>(c->Rdi),
                              static_cast<unsigned long long>(c->Rsp));
            if (n > 0) ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &wr, nullptr);
            const uint64_t* sp = reinterpret_cast<const uint64_t*>(c->Rsp);
            int hits = 0;
            for (int i = 0; i < 2048 && hits < 24; ++i) {
                uint64_t val = 0;
                if (!SafeReadU64(&sp[i], &val)) break;
                const char* mname = nullptr;
                uint64_t moff = 0;
                if (val >= eb && val < eb + g_veh_ctx->exe->img.size) {
                    mname = g_veh_ctx->exe->name_lower.c_str();
                    moff = val - eb;
                } else if (g_veh_ctx->mods) {
                    for (const auto& m : g_veh_ctx->mods->ordered) {
                        const uint64_t mb = reinterpret_cast<uint64_t>(m->img.base);
                        if (val >= mb && val < mb + m->img.size) {
                            mname = m->name_lower.c_str();
                            moff = val - mb;
                            break;
                        }
                    }
                }
                if (mname) {
                    n = std::snprintf(buf, sizeof(buf), "[VEH] stack[%d]: %s+0x%llx\n",
                                      i, mname, static_cast<unsigned long long>(moff));
                    if (n > 0) ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &wr, nullptr);
                    ++hits;
                } else if (val > 0x7FF000000000ULL) {
                    HMODULE hm = nullptr;
                    if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                             reinterpret_cast<LPCSTR>(val), &hm) && hm) {
                        char mp[MAX_PATH]{};
                        ::GetModuleFileNameA(hm, mp, MAX_PATH);
                        const char* bn = std::strrchr(mp, '\\');
                        n = std::snprintf(buf, sizeof(buf), "[VEH] stack[%d]: %s+0x%llx\n",
                                          i, bn ? bn + 1 : mp, static_cast<unsigned long long>(val - reinterpret_cast<uintptr_t>(hm)));
                        if (n > 0) ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &wr, nullptr);
                        ++hits;
                    }
                }
            }
            const uint64_t probes[] = {info1, c->Rcx, c->Rdx, c->Rbx, c->Rsi, c->Rdi};
            platform::DumpCrashDiagnostics(probes, sizeof(probes) / sizeof(probes[0]));
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG ChildCrashFilter(void* ep, void* ctx) {
    return FilterSeh(static_cast<EXCEPTION_POINTERS*>(ep), static_cast<GuestRunContext*>(ctx));
}

static int RunWithSeh(GuestRunContext* ctx) {
    g_veh_ctx = ctx;
    g_veh_logged.store(false);
    PVOID veh = ::AddVectoredExceptionHandler(1, &OnVectoredDiag);
    platform::SetGuestCrashFilter(&ChildCrashFilter, ctx);
    auto check_heap = [](const char* stage) {
        if (!::HeapValidate(::GetProcessHeap(), 0, nullptr)) {
            OBS_ERROR("loader", "HEAP CORRUPTED at stage: %s", stage);
        }
    };
    check_heap("before_tls");
    const uint64_t saved_tls = InstallGuestTlsOnCurrentThread(ctx->mods, false);
    OBS_INFO("loader", "RunWithSeh: TLS installed (saved=0x%llx)",
             static_cast<unsigned long long>(saved_tls));
    check_heap("after_tls");
    int rc = -1;
    __try {
        // 1) Invoke TLS callbacks & DllMain(DLL_PROCESS_ATTACH) on local guest DLLs
        for (const auto& m : ctx->mods->ordered) {
            if (!m->pe.is_dll) continue;
            void* base = m->img.base;
            OBS_INFO("loader", "RunWithSeh: attach DLL %s (%p)", m->name_lower.c_str(), base);
            for (uint32_t cb_rva : m->pe.tls_callbacks) {
                using TlsFn = void (NTAPI*)(PVOID, DWORD, PVOID);
                auto fn = reinterpret_cast<TlsFn>(m->img.base + cb_rva);
                fn(base, DLL_PROCESS_ATTACH, nullptr);
            }
            if (m->pe.entry_rva != 0) {
                using DllMainFn = BOOL (WINAPI*)(HINSTANCE, DWORD, LPVOID);
                auto dm = reinterpret_cast<DllMainFn>(m->img.base + m->pe.entry_rva);
                dm(static_cast<HINSTANCE>(base), DLL_PROCESS_ATTACH, nullptr);
            }
            check_heap(m->name_lower.c_str());
        }

        // 2) Invoke main EXE TLS callbacks
        void* exe_base = ctx->exe->img.base;
        for (size_t i = 0; i < ctx->exe->pe.tls_callbacks.size(); ++i) {
            uint32_t cb_rva = ctx->exe->pe.tls_callbacks[i];
            OBS_INFO("loader", "RunWithSeh: EXE TLS cb #%zu rva=0x%x", i, cb_rva);
            using TlsFn = void (NTAPI*)(PVOID, DWORD, PVOID);
            auto fn = reinterpret_cast<TlsFn>(ctx->exe->img.base + cb_rva);
            fn(exe_base, DLL_PROCESS_ATTACH, nullptr);
            check_heap("exe_tls_cb");
        }

        // 3) Transfer control to EXE entry point
        OBS_INFO("loader", "RunWithSeh: invoking EXE entry rva=0x%x", ctx->exe->pe.entry_rva);
        using ExeEntryFn = int (*)();
        auto entry = reinterpret_cast<ExeEntryFn>(ctx->exe->img.base + ctx->exe->pe.entry_rva);
        rc = entry();
    } __except (FilterSeh(GetExceptionInformation(), ctx)) {
        rc = static_cast<int>(ctx->exception_code ? ctx->exception_code : 0xDEADu);
    }
    if (saved_tls != 0) {
        const DWORD slot = GetGuestTlsStateSlot();
        if (slot != TLS_OUT_OF_INDEXES) {
            if (auto* st = static_cast<GuestTlsThreadState*>(::TlsGetValue(slot))) {
                st->table = nullptr;
            }
        }
        __writegsqword(0x58, saved_tls);
    }
    if (veh) ::RemoveVectoredExceptionHandler(veh);
    return rc;
}

static DWORD WINAPI GuestThreadProc(LPVOID param) {
    auto* ctx = static_cast<GuestRunContext*>(param);
    platform::BeginGuestThread(::GetCurrentThreadId());
    const int rc = RunWithSeh(ctx);
    ctx->exit_code = rc;
    platform::EndGuestThread();
    return static_cast<DWORD>(rc);
}
#endif

} // namespace

int LoadAndRun(const LoadOptions& opts) {
    obs::Init(opts.log_dir);
    obs::InstallCrashHandler(opts.log_dir);

    namespace fs = std::filesystem;
    std::error_code ec;

    std::string exe_path;
    std::string resolved_game_dir;
    if (fs::is_directory(opts.game_dir, ec)) {
        resolved_game_dir = opts.game_dir;
        for (const auto& e : fs::directory_iterator(opts.game_dir, ec)) {
            if (e.path().extension() == ".exe") {
                exe_path = e.path().string();
                break;
            }
        }
    } else {
        exe_path = opts.game_dir;
        resolved_game_dir = fs::path(exe_path).parent_path().string();
        if (resolved_game_dir.empty()) resolved_game_dir = ".";
    }
    if (exe_path.empty()) {
        OBS_ERROR("loader", "no .exe found under %s", opts.game_dir.c_str());
        obs::Shutdown();
        return -1;
    }

    OBS_INFO("loader", "loading guest exe: %s (game_dir=%s)",
             exe_path.c_str(), resolved_game_dir.c_str());

    // Mount console roots G:\ (content), D:\ (title/dev data), S:\ (saves), T:\ (temp)
    // when not explicitly mounted by CLI flags.
    std::string probe_host;
    if (!vfs::Resolve("G:\\__probe__", &probe_host)) {
        vfs::AddMount({"G:\\", resolved_game_dir, vfs::Mount::ReadOnlyBase});
    }
    if (!vfs::Resolve("D:\\__probe__", &probe_host)) {
        vfs::AddMount({"D:\\", resolved_game_dir, vfs::Mount::ReadOnlyBase});
    }
    if (!vfs::Resolve("S:\\__probe__", &probe_host)) {
        const fs::path save_dir = fs::path(resolved_game_dir) / "xbsx-saves";
        fs::create_directories(save_dir, ec);
        vfs::AddMount({"S:\\", save_dir.string(), vfs::Mount::WritableOverlay});
    }
    if (!vfs::Resolve("T:\\__probe__", &probe_host)) {
        const fs::path temp_dir = fs::path(resolved_game_dir) / "xbsx-temp";
        fs::create_directories(temp_dir, ec);
        vfs::AddMount({"T:\\", temp_dir.string(), vfs::Mount::WritableOverlay});
    }

    auto exe_mod = std::make_unique<MappedModule>();
    exe_mod->path = exe_path;
    exe_mod->name_lower = LowerStr(fs::path(exe_path).filename().string());

    std::string err;
    if (!ParsePe(exe_path, &exe_mod->pe, &err)) {
        OBS_ERROR("loader", "PE parse failed (%s): %s", exe_path.c_str(), err.c_str());
        obs::Shutdown();
        return -1;
    }
    if (exe_mod->pe.machine != kMachineAmd64) {
        OBS_ERROR("loader", "not x86-64 (machine=0x%04x)", exe_mod->pe.machine);
        obs::Shutdown();
        return -1;
    }

    constexpr uint64_t kImportTrap = 0xBADC0DE0DEAD0000ULL;
    if (!MapImage(exe_path, exe_mod->pe, kImportTrap, &exe_mod->img, &err)) {
        OBS_ERROR("loader", "image mapping failed: %s", err.c_str());
        obs::Shutdown();
        return -1;
    }
    OBS_INFO("loader", "mapped %s at %p (size=%u, entry_rva=0x%08x, relocs=%zu, tls=%zu)",
             exe_mod->name_lower.c_str(), static_cast<void*>(exe_mod->img.base),
             exe_mod->img.size, exe_mod->pe.entry_rva,
             exe_mod->img.relocs_applied, exe_mod->pe.tls_callbacks.size());

    // Initialize full clean-room HLE shims BEFORE binding imports.
    platform::RuntimeConfig rcfg{};
    rcfg.game_dir = resolved_game_dir;
    rcfg.pso_cache_dir = opts.pso_cache_dir.empty() ? "pso-cache" : opts.pso_cache_dir;
    rcfg.log_dir = opts.log_dir;
    rcfg.guest_exe_path = exe_path;
    rcfg.guest_cmdline = opts.cmdline.empty() ? exe_path : opts.cmdline;
    rcfg.guest_image_base = reinterpret_cast<uint64_t>(exe_mod->img.base);
    rcfg.guest_image_size = exe_mod->img.size;
    platform::RegisterRuntimeShims(rcfg);

    // Inspect imports and physical controllers to auto-configure or load controls.ini
    {
        std::vector<std::string> import_mods;
        import_mods.reserve(exe_mod->pe.imports.size());
        for (const auto& imp : exe_mod->pe.imports) {
            if (std::find(import_mods.begin(), import_mods.end(), imp.module) == import_mods.end()) {
                import_mods.push_back(imp.module);
            }
        }
        platform::EmuConfig acfg = platform::GetActiveConfig();
        const std::string ctrl_path = acfg.controls_file.empty()
                                          ? (fs::path(resolved_game_dir) / "controls.ini").string()
                                          : acfg.controls_file;
        platform::AutoConfigureControls(resolved_game_dir, import_mods, ctrl_path, &acfg);
        platform::SetActiveConfig(acfg);
        OBS_INFO("config", "active settings: %s", platform::FormatConfigSummary(acfg).c_str());
    }

    // Map any local non-HLE DLLs shipped beside the executable.
    ModuleTable mods;
    for (const auto& imp : exe_mod->pe.imports) {
        TryMapLocalDllRecursive(resolved_game_dir, imp.module, &mods);
    }
    platform::SetGuestExportResolver(&GuestExportResolverBridge, &mods);
    platform::SetGuestModuleResolver(&GuestModuleResolverBridge, &mods);
    GuestAddrCtx addr_ctx{&mods, exe_mod.get()};
    platform::SetGuestAddrLookup(&GuestAddrLookupBridge, &addr_ctx);

    // Initialize PE .tls slot indices before W^X protection marks .rdata/.data RO.
    mods.tls_next_slot = 256;
    for (const auto& m : mods.ordered) {
        RegisterModuleTlsSlot(&mods, m.get(), false);
    }
    RegisterModuleTlsSlot(&mods, exe_mod.get(), true);
    platform::SetGuestThreadInitHook(&GuestThreadInitBridge, &mods);
    platform::SetGuestTlsSyncHook(&GuestTlsSyncBridge, nullptr);

    // Bind imports & apply W^X + .pdata registration across all mapped modules + EXE.
    StubThunkPool thunks;
    for (const auto& m : mods.ordered) {
        BindImportsEx(m->img, m->pe, &thunks, kImportTrap, &LookupGameExportAddr, &mods);
        if (!RegisterExceptionTable(m->img, m->pe, &err)) {
            OBS_WARN("loader", "pdata (%s): %s", m->name_lower.c_str(), err.c_str());
        }
        if (!ProtectImageSections(m->img, m->pe, &err)) {
            OBS_ERROR("loader", "W^X failed (%s): %s", m->name_lower.c_str(), err.c_str());
        }
    }

    const BindStats bs = BindImportsEx(exe_mod->img, exe_mod->pe, &thunks, kImportTrap,
                                       &LookupGameExportAddr, &mods);
    OBS_INFO("loader", "EXE imports: total=%zu hle=%zu host=%zu(res=%zu) game=%zu(res=%zu) stub_thunks=%zu",
             bs.total, bs.hle, bs.host, bs.host_resolved, bs.game, bs.game_resolved, bs.trapped);

    if (RegisterExceptionTable(exe_mod->img, exe_mod->pe, &err)) {
        OBS_INFO("loader", "exception table: %zu RUNTIME_FUNCTIONs registered", exe_mod->img.fn_count);
    } else {
        OBS_WARN("loader", "exception table not registered: %s", err.c_str());
    }
    if (!ProtectImageSections(exe_mod->img, exe_mod->pe, &err)) {
        OBS_ERROR("loader", "W^X failed on EXE: %s", err.c_str());
        thunks.Release();
        for (auto it = mods.ordered.rbegin(); it != mods.ordered.rend(); ++it) {
            UnmapImage(&(*it)->img);
        }
        UnmapImage(&exe_mod->img);
        platform::ShutdownRuntimeShims();
        obs::Shutdown();
        return -1;
    }

    int final_rc = -1;
    bool guest_crashed = false;
#ifdef _WIN32
    GuestRunContext ctx{};
    ctx.mods = &mods;
    ctx.exe = exe_mod.get();

    HANDLE th = ::CreateThread(nullptr, 0, &GuestThreadProc, &ctx, 0, nullptr);
    if (!th) {
        OBS_ERROR("loader", "CreateThread for guest failed (err=%lu)", ::GetLastError());
    } else {
        if (::WaitForSingleObject(th, 4000) == WAIT_TIMEOUT) {
            OBS_WARN("loader", "guest still running after 4s; dumping recent_hle snapshot");
            platform::DumpCrashDiagnostics(nullptr, 0);
            ::WaitForSingleObject(th, INFINITE);
        }
        DWORD thread_ec = 0;
        ::GetExitCodeThread(th, &thread_ec);
        ::CloseHandle(th);

        uint32_t exit_code = 0;
        if (ctx.crashed) {
            guest_crashed = true;
            OBS_ERROR("loader", "guest crashed with SEH code 0x%08x", ctx.exception_code);
            final_rc = ctx.exit_code;
        } else if (platform::HasGuestExited(&exit_code)) {
            final_rc = static_cast<int>(exit_code);
        } else {
            final_rc = static_cast<int>(thread_ec);
        }
    }
#else
    OBS_ERROR("loader", "PE execution requires Windows x64");
#endif

    OBS_INFO("loader", "guest finished with exit code %d (stub_slots=%zu)",
             final_rc, thunks.used_slots);

    platform::ShutdownRuntimeShims();
    if (!guest_crashed) {
        thunks.Release();
        for (auto it = mods.ordered.rbegin(); it != mods.ordered.rend(); ++it) {
            UnmapImage(&(*it)->img);
        }
        UnmapImage(&exe_mod->img);
    }
    obs::Shutdown();
    return final_rc;
}

} // namespace loader

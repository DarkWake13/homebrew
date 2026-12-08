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
#endif

#include <algorithm>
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

struct ModuleTable {
    std::vector<std::unique_ptr<MappedModule>> ordered;  // dependencies before exe
    std::unordered_map<std::string, MappedModule*> by_name;
};

uint64_t LookupGameExportAddr(void* ctx, const std::string& module,
                              const std::string& name, uint16_t ordinal,
                              bool by_ordinal) {
    auto* mt = static_cast<ModuleTable*>(ctx);
    if (!mt) return 0;

    auto find_in = [&](MappedModule* mod) -> uint64_t {
        if (!mod || !mod->img.base) return 0;
        const PeExport* ex = FindExport(mod->pe, name, ordinal, by_ordinal);
        if (!ex || ex->rva == 0) return 0;
        return reinterpret_cast<uint64_t>(mod->img.base + ex->rva);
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

#ifdef _WIN32
struct GuestRunContext {
    ModuleTable*  mods = nullptr;
    MappedModule* exe = nullptr;
    int           exit_code = 0;
    bool          crashed = false;
    uint32_t      exception_code = 0;
    uint64_t      exception_addr = 0;
};

static bool SafeReadU64(const uint64_t* p, uint64_t* out) {
    __try {
        *out = *p;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static LONG FilterSeh(EXCEPTION_POINTERS* ep, GuestRunContext* ctx) {
    if (ep && ep->ExceptionRecord) {
        ctx->crashed = true;
        ctx->exception_code = ep->ExceptionRecord->ExceptionCode;
        ctx->exception_addr = reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress);

        auto format_sym = [&](uint64_t addr) -> std::string {
            const uint64_t eb = reinterpret_cast<uint64_t>(ctx->exe->img.base);
            if (addr >= eb && addr < eb + ctx->exe->img.size) {
                char b[96]{};
                std::snprintf(b, sizeof(b), "%s+0x%llx", ctx->exe->name_lower.c_str(),
                              static_cast<unsigned long long>(addr - eb));
                return b;
            }
            if (ctx->mods) {
                for (const auto& m : ctx->mods->ordered) {
                    const uint64_t mb = reinterpret_cast<uint64_t>(m->img.base);
                    if (addr >= mb && addr < mb + m->img.size) {
                        char b[96]{};
                        std::snprintf(b, sizeof(b), "%s+0x%llx", m->name_lower.c_str(),
                                      static_cast<unsigned long long>(addr - mb));
                        return b;
                    }
                }
            }
            return {};
        };

        const uint64_t base = reinterpret_cast<uint64_t>(ctx->exe->img.base);
        const uint64_t rva = (ctx->exception_addr >= base &&
                              ctx->exception_addr < base + ctx->exe->img.size)
                                 ? (ctx->exception_addr - base)
                                 : 0;
        OBS_ERROR("loader", "SEH exception code=0x%08x rip=0x%llx (rva=0x%llx) info0=0x%llx info1=0x%llx",
                  ctx->exception_code,
                  static_cast<unsigned long long>(ctx->exception_addr),
                  static_cast<unsigned long long>(rva),
                  static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0),
                  static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));

        if (ep->ContextRecord) {
            const CONTEXT* c = ep->ContextRecord;
            OBS_ERROR("loader", "SEH regs: rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsp=0x%llx rbp=0x%llx",
                      static_cast<unsigned long long>(c->Rax),
                      static_cast<unsigned long long>(c->Rcx),
                      static_cast<unsigned long long>(c->Rdx),
                      static_cast<unsigned long long>(c->Rbx),
                      static_cast<unsigned long long>(c->Rsp),
                      static_cast<unsigned long long>(c->Rbp));

            // Walk raw stack slots matching mapped guest modules to capture caller chain.
            std::string chain;
            const uint64_t* sp = reinterpret_cast<const uint64_t*>(c->Rsp);
            int hits = 0;
            for (int i = 0; i < 256 && hits < 10; ++i) {
                uint64_t val = 0;
                if (!SafeReadU64(&sp[i], &val)) break;
                const std::string sym = format_sym(val);
                if (!sym.empty()) {
                    if (!chain.empty()) chain += " <- ";
                    chain += sym;
                    ++hits;
                }
            }
            if (!chain.empty()) {
                OBS_ERROR("loader", "SEH stack: %s", chain.c_str());
            }
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static int RunWithSeh(GuestRunContext* ctx) {
    __try {
        // 1) Invoke TLS callbacks & DllMain(DLL_PROCESS_ATTACH) on local guest DLLs
        for (const auto& m : ctx->mods->ordered) {
            if (!m->pe.is_dll) continue;
            void* base = m->img.base;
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
        }

        // 2) Invoke main EXE TLS callbacks
        void* exe_base = ctx->exe->img.base;
        for (uint32_t cb_rva : ctx->exe->pe.tls_callbacks) {
            using TlsFn = void (NTAPI*)(PVOID, DWORD, PVOID);
            auto fn = reinterpret_cast<TlsFn>(ctx->exe->img.base + cb_rva);
            fn(exe_base, DLL_PROCESS_ATTACH, nullptr);
        }

        // 3) Transfer control to EXE entry point
        using ExeEntryFn = int (*)();
        auto entry = reinterpret_cast<ExeEntryFn>(ctx->exe->img.base + ctx->exe->pe.entry_rva);
        return entry();
    } __except (FilterSeh(GetExceptionInformation(), ctx)) {
        return -static_cast<int>(ctx->exception_code ? ctx->exception_code : 0xDEADu);
    }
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

    // Mount console root G:\ -> game_dir if caller hasn't mounted G:\ already.
    std::string probe_host;
    if (!vfs::Resolve("G:\\__probe__", &probe_host)) {
        vfs::AddMount({"G:\\", resolved_game_dir, vfs::Mount::ReadOnlyBase});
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
        ::WaitForSingleObject(th, INFINITE);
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

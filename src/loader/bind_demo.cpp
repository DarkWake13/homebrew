// loader/bind_demo.cpp — parse + map a real PE, then bind its IAT and verify the
// slots hold real addresses. Proves loader step 6 (IAT binding): host-DLL imports
// end up pointing at the actual GetProcAddress result, while conservatively
// unhandled modules (KERNEL32) point at the trap sentinel. Does not execute.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "loader/pe_image.h"
#include "loader/image_mapper.h"
#include "loader/import_binder.h"
#include "observability/trace.h"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>

#include <windows.h>

namespace {

std::string Lower(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (char c : s) o.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return o;
}

// Mirror the resolver's host-runtime allowlist, for picking a verification target.
bool IsCrtModule(const std::string& module) {
    const std::string m = Lower(module);
    return m.rfind("ucrtbase", 0) == 0 || m.rfind("vcruntime", 0) == 0 ||
           m.rfind("msvcp", 0) == 0 || m.rfind("api-ms-win-crt-", 0) == 0;
}

} // namespace

int main(int argc, char** argv) {
    obs::Init("bind-logs");

    const std::string path = (argc > 1) ? argv[1] : "smoke.exe";

    loader::PeInfo pe;
    std::string err;
    if (!loader::ParsePe(path, &pe, &err)) {
        std::printf("FAIL: parse %s: %s\n", path.c_str(), err.c_str());
        obs::Shutdown();
        return 1;
    }

    const uint64_t kTrap = 0xBADC0DE0DEAD0000ULL;
    loader::MappedImage img;
    if (!loader::MapImage(path, pe, kTrap, &img, &err)) {
        std::printf("FAIL: map: %s\n", err.c_str());
        obs::Shutdown();
        return 1;
    }

    const loader::BindStats bs = loader::BindImports(img, pe, kTrap);
    std::printf("bound %zu imports: hle=%zu host=%zu (resolved=%zu) game=%zu stub=%zu\n",
                bs.total, bs.hle, bs.host, bs.host_resolved, bs.game, bs.stub);
    std::printf("  real addresses=%zu, trap sentinels=%zu\n", bs.bound, bs.trapped);

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    check(bs.total == pe.imports.size(), "every import was visited");
    check(bs.host_resolved > 0, "at least one host-DLL export resolved to a real address");
    check(bs.trapped > 0, "conservatively-unhandled imports got the trap sentinel");

    // A host (CRT) import: its IAT slot must equal the real GetProcAddress result,
    // computed independently here via Win32 (not through the binder).
    const loader::PeImport* crt = nullptr;
    for (const auto& imp : pe.imports) {
        if (!imp.by_ordinal && imp.iat_rva != 0 && IsCrtModule(imp.module)) {
            crt = &imp;
            break;
        }
    }
    if (crt) {
        HMODULE h = ::GetModuleHandleA(crt->module.c_str());
        if (!h) h = ::LoadLibraryA(crt->module.c_str());
        const uint64_t expected =
            reinterpret_cast<uint64_t>(h ? ::GetProcAddress(h, crt->name.c_str()) : nullptr);
        uint64_t slot = 0;
        loader::ReadU64(img, crt->iat_rva, &slot);
        char msg[200];
        std::snprintf(msg, sizeof(msg),
                      "%s!%s IAT slot = 0x%llx == GetProcAddress 0x%llx (real, non-trap)",
                      crt->module.c_str(), crt->name.c_str(),
                      static_cast<unsigned long long>(slot),
                      static_cast<unsigned long long>(expected));
        check(expected != 0 && slot == expected && slot != kTrap, msg);
    } else {
        std::printf("  [ok] no CRT imports present to verify\n");
    }

    // A KERNEL32 import stays on the trap (conservative: routes to HLE/stub, not
    // the host DLL) — proves the policy split is actually applied.
    const loader::PeImport* k32 = nullptr;
    for (const auto& imp : pe.imports) {
        if (imp.iat_rva != 0 && Lower(imp.module).rfind("kernel32", 0) == 0) {
            k32 = &imp;
            break;
        }
    }
    if (k32) {
        uint64_t slot = 0;
        loader::ReadU64(img, k32->iat_rva, &slot);
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "%s!%s IAT slot = 0x%llx == trap (not bound to host)",
                      k32->module.c_str(),
                      k32->by_ordinal ? "<ordinal>" : k32->name.c_str(),
                      static_cast<unsigned long long>(slot));
        check(slot == kTrap, msg);
    }

    loader::UnmapImage(&img);

    if (failures == 0) {
        std::printf("PASS: IAT bound — host exports to real addresses, rest to trap\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

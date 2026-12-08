// loader/import_resolver.cpp — see import_resolver.h.
// STATUS: reviewed-for-shape skeleton, NOT compiled.
#include "loader/import_resolver.h"
#include "platform/hle_registry.h"
#include "observability/trace.h"

#include <cctype>
#include <string>

namespace loader {
namespace {

// A curated allowlist of Windows modules whose behavior matches the console's
// closely enough to use the real host DLL (e.g. a C-runtime memcpy). Start tiny
// and grow only with evidence — a wrong match here is a subtle correctness bug.
//
// The starting set is the C/C++ runtime redistributable: standard-library
// primitives (memcpy, malloc, operator new, math) whose semantics don't depend
// on the console. KERNEL32 and the console libraries are deliberately NOT here —
// those route to HLE or a logged stub. Per-export narrowing (carving out the
// locale/IO/process corners of the CRT that DO differ) is a later refinement.
bool IsHostCompatibleModule(std::string_view module) {
    std::string m;
    m.reserve(module.size());
    for (char c : module) {
        m.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    static const char* const kHostRuntime[] = {
        "ucrtbase.dll",      "ucrtbased.dll",
        "vcruntime140.dll",  "vcruntime140d.dll",
        "vcruntime140_1.dll", "vcruntime140_1d.dll",
        "msvcp140.dll",      "msvcp140d.dll",
    };
    for (const char* h : kHostRuntime) {
        if (m == h) return true;
    }
    // The umbrella CRT apiset forwarders (api-ms-win-crt-runtime-l1-1-0.dll, …).
    if (m.rfind("api-ms-win-crt-", 0) == 0) return true;
    return false;
}

void* MakeLoggingStub(std::string_view module, std::string_view name) {
    // TODO: trampoline to a stub that records the hit (obs::MarkUnimplemented is
    // already done at resolve time) and returns a safe default / raises a soft
    // fault. For now the loader patches in a shared stub when fn == nullptr.
    (void)module; (void)name;
    return nullptr;
}

std::string ApiTag(std::string_view module, std::string_view name, uint16_t ordinal) {
    std::string tag(module);
    tag += '!';
    if (name.empty()) { tag += '#'; tag += std::to_string(ordinal); }
    else              { tag += name; }
    return tag;
}

} // namespace

Resolution Resolve(std::string_view module, std::string_view name,
                   uint16_t ordinal, std::string_view importing_module) {
    (void)importing_module;

    // (1) HLE reimplementation of a console library.
    if (platform::HasHleModule(module)) {
        if (void* fn = platform::LookupHle(module, name, ordinal))
            return {Outcome::HleReplacement, fn, "hle"};
        // Known console module, export not implemented yet → stub + record it.
        obs::MarkUnimplemented(ApiTag(module, name, ordinal), "import_resolver:hle-miss");
        return {Outcome::Stub, MakeLoggingStub(module, name), "stub:hle-miss"};
    }

    // (2) Outcome::GameDll is handled upstream by the loader's module map.

    // (3) The real Windows DLL, only for allowlisted compatible modules.
    if (IsHostCompatibleModule(module)) {
        // TODO: LoadLibrary/GetModuleHandle + GetProcAddress on the host DLL.
        return {Outcome::HostDll, nullptr, "host"};
    }

    // (4) Everything else: logged stub — this is the auto-generated to-do list.
    obs::MarkUnimplemented(ApiTag(module, name, ordinal), "import_resolver:unknown");
    return {Outcome::Stub, MakeLoggingStub(module, name), "stub:unknown"};
}

} // namespace loader

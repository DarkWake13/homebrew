// loader/loader_demo.cpp — parse a real PE from disk and run its imports through
// the four-outcome resolver. Proves pe_image + import_resolver on real data.
// Usage: loader_demo [path-to-pe]   (defaults to smoke.exe next to this exe)
#include "loader/pe_image.h"
#include "loader/import_resolver.h"
#include "platform/hle_registry.h"
#include "observability/trace.h"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    const std::string path = (argc > 1) ? argv[1] : "smoke.exe";

    obs::Init("loader-logs");
    platform::RegisterHleModules();

    loader::PeInfo pe;
    std::string err;
    if (!loader::ParsePe(path, &pe, &err)) {
        std::printf("FAIL: parse '%s': %s\n", path.c_str(), err.c_str());
        obs::Shutdown();
        return 1;
    }

    std::printf("PE %s\n", path.c_str());
    std::printf("  pe64=%d machine=0x%04x base=0x%llx entry=0x%08x subsystem=%u\n",
                pe.is_pe64, pe.machine, (unsigned long long)pe.image_base, pe.entry_rva,
                pe.subsystem);
    std::printf("  sections=%zu imports=%zu\n", pe.sections.size(), pe.imports.size());
    for (const auto& s : pe.sections) {
        std::printf("    %-8s vaddr=0x%08x vsize=0x%-8x raw=0x%08x\n",
                    s.name.c_str(), s.vaddr, s.vsize, s.raw_ptr);
    }

    int hle = 0, host = 0, game = 0, stub = 0;
    std::string last_module;
    int shown = 0;
    for (const auto& imp : pe.imports) {
        const loader::Resolution res =
            loader::Resolve(imp.module, imp.by_ordinal ? "" : imp.name, imp.ordinal, path);
        switch (res.outcome) {
            case loader::Outcome::HleReplacement: hle++; break;
            case loader::Outcome::HostDll:        host++; break;
            case loader::Outcome::GameDll:        game++; break;
            case loader::Outcome::Stub:           stub++; break;
        }
        if (imp.module != last_module) {  // show a sample of each module's first import
            last_module = imp.module;
            if (shown++ < 12) {
                std::printf("    import %s!%s -> %s\n", imp.module.c_str(),
                            imp.by_ordinal ? "(ordinal)" : imp.name.c_str(), res.source);
            }
        }
    }
    std::printf("resolved %zu imports: hle=%d host=%d game=%d stub=%d\n",
                pe.imports.size(), hle, host, game, stub);

    const bool ok = (pe.machine == loader::kMachineAmd64) && !pe.imports.empty();
    std::printf("%s PE parse + four-outcome resolve\n", ok ? "PASS" : "FAIL");

    obs::Shutdown();
    return ok ? 0 : 1;
}

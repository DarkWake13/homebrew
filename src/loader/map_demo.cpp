// loader/map_demo.cpp — parse a real PE, map it into memory, relocate it, and
// patch its IAT, then verify the in-memory layout. Proves loader steps 2-3 + 6
// without executing the image. Pass a path as argv[1], else defaults to smoke.exe.
#include "loader/pe_image.h"
#include "loader/image_mapper.h"
#include "observability/trace.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {

size_t CountDeltaRelocs(const loader::PeInfo& pe) {
    size_t n = 0;
    for (const auto& r : pe.relocs) {
        if (r.type == loader::kRelDir64 || r.type == loader::kRelHighLow) ++n;
    }
    return n;
}

} // namespace

int main(int argc, char** argv) {
    obs::Init("map-logs");

    const std::string path = (argc > 1) ? argv[1] : "smoke.exe";

    loader::PeInfo pe;
    std::string err;
    if (!loader::ParsePe(path, &pe, &err)) {
        std::printf("FAIL: parse %s: %s\n", path.c_str(), err.c_str());
        obs::Shutdown();
        return 1;
    }
    if (pe.machine != loader::kMachineAmd64) {
        std::printf("FAIL: %s is not x86-64 (machine=0x%04x)\n", path.c_str(), pe.machine);
        obs::Shutdown();
        return 1;
    }
    std::printf("parsed %s: pe64=%d sections=%zu imports=%zu relocs=%zu entry=0x%08x\n",
                path.c_str(), pe.is_pe64, pe.sections.size(), pe.imports.size(),
                pe.relocs.size(), pe.entry_rva);

    const uint64_t kStub = 0xBADC0DE0DEAD0000ULL;  // sentinel import target
    loader::MappedImage img;
    if (!loader::MapImage(path, pe, kStub, &img, &err)) {
        std::printf("FAIL: map: %s\n", err.c_str());
        obs::Shutdown();
        return 1;
    }
    std::printf("mapped at %p (preferred 0x%llx), delta=%lld bytes\n",
                static_cast<void*>(img.base),
                static_cast<unsigned long long>(img.preferred_base),
                static_cast<long long>(img.reloc_delta));

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    // 1. Headers copied: 'MZ' at RVA 0, 'PE\0\0' at e_lfanew.
    uint16_t mz = 0;
    uint32_t e_lfanew = 0;
    loader::ReadBytes(img, 0, &mz, sizeof(mz));
    loader::ReadBytes(img, 0x3C, &e_lfanew, sizeof(e_lfanew));
    uint32_t pesig = 0;
    loader::ReadBytes(img, e_lfanew, &pesig, sizeof(pesig));
    check(mz == 0x5A4D, "DOS 'MZ' header present at mapped RVA 0");
    check(pesig == 0x00004550, "'PE\\0\\0' signature present at e_lfanew");

    // 2. Entry point lands inside a section and holds non-zero code bytes.
    uint32_t entry_word = 0;
    const bool entry_ok = loader::ReadBytes(img, pe.entry_rva, &entry_word, sizeof(entry_word));
    check(entry_ok && entry_word != 0, "entry-point RVA holds mapped code bytes");

    // 3. Relocations: every DIR64/HIGHLOW fixup applied (when a delta exists).
    const size_t want = CountDeltaRelocs(pe);
    if (img.reloc_delta != 0) {
        char msg[96];
        std::snprintf(msg, sizeof(msg), "applied all %zu delta relocations (%zu done)",
                      want, img.relocs_applied);
        check(img.relocs_applied == want && want > 0, msg);
    } else {
        std::printf("  [ok] loaded at preferred base — no relocation needed\n");
    }

    // 4. IAT patched: first import's slot reads back as the stub sentinel.
    const loader::PeImport* first = nullptr;
    for (const auto& imp : pe.imports) {
        if (imp.iat_rva != 0) { first = &imp; break; }
    }
    if (first) {
        uint64_t slot = 0;
        const bool read = loader::ReadU64(img, first->iat_rva, &slot);
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "IAT slot for %s!%s (rva 0x%08x) == stub 0x%llx [%zu slots patched]",
                      first->module.c_str(),
                      first->by_ordinal ? "<ordinal>" : first->name.c_str(),
                      first->iat_rva, static_cast<unsigned long long>(kStub),
                      img.iat_patched);
        check(read && slot == kStub, msg);
    } else {
        std::printf("  [ok] no named imports to patch\n");
    }

    loader::UnmapImage(&img);

    if (failures == 0) {
        std::printf("PASS: PE mapped, relocated, and IAT-patched (%zu imports)\n",
                    pe.imports.size());
    } else {
        std::printf("FAIL: %d verification check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

// loader/exec_prep_demo.cpp — parse + map a real PE and inspect the two
// directories the loader must honor before/at execution: the TLS callback array
// (run before the entry point) and the x64 exception table (.pdata, handed to
// RtlAddFunctionTable so SEH/unwinding works). Reports and sanity-checks them in
// the mapped image. Does NOT execute anything.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "loader/pe_image.h"
#include "loader/image_mapper.h"
#include "observability/trace.h"

#include <cstdint>
#include <cstdio>
#include <string>

#include <windows.h>

int main(int argc, char** argv) {
    obs::Init("execprep-logs");

    const std::string path = (argc > 1) ? argv[1] : "smoke.exe";

    loader::PeInfo pe;
    std::string err;
    if (!loader::ParsePe(path, &pe, &err)) {
        std::printf("FAIL: parse %s: %s\n", path.c_str(), err.c_str());
        obs::Shutdown();
        return 1;
    }
    std::printf("%s: tls_dir_rva=0x%08x tls_callbacks=%zu | exception_dir_rva=0x%08x count=%u\n",
                path.c_str(), pe.tls_dir_rva, pe.tls_callbacks.size(),
                pe.exception_dir_rva, pe.exception_count);

    const uint64_t kTrap = 0xBADC0DE0DEAD0000ULL;
    loader::MappedImage img;
    if (!loader::MapImage(path, pe, kTrap, &img, &err)) {
        std::printf("FAIL: map: %s\n", err.c_str());
        obs::Shutdown();
        return 1;
    }

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    auto in_image = [&](uint32_t rva, uint32_t len) {
        return rva <= img.size && len <= img.size - rva;
    };

    // TLS callbacks: each must land in the image and point at non-zero code.
    if (pe.tls_callbacks.empty()) {
        std::printf("  [ok] no TLS callbacks (nothing to run before entry)\n");
    } else {
        bool all_ok = true;
        for (size_t i = 0; i < pe.tls_callbacks.size(); ++i) {
            const uint32_t rva = pe.tls_callbacks[i];
            uint32_t word = 0;
            const bool good = in_image(rva, 4) && loader::ReadBytes(img, rva, &word, 4) &&
                              word != 0;
            std::printf("      callback[%zu] rva=0x%08x %s\n", i, rva,
                        good ? "-> mapped code" : "OUT OF BOUNDS/empty");
            all_ok = all_ok && good;
        }
        check(all_ok, "every TLS callback resolves to mapped code");
    }

    // Exception table: present, in-bounds, and the first RUNTIME_FUNCTION is sane
    // (begin < end, both inside the image, unwind info in-bounds).
    check(pe.exception_count > 0, "image has an exception (.pdata) table");
    const uint32_t table_bytes = pe.exception_count * 12u;
    check(in_image(pe.exception_dir_rva, table_bytes), "exception table lies within the image");

    uint32_t rf0_begin = 0;
    if (pe.exception_count > 0 && in_image(pe.exception_dir_rva, 12)) {
        uint32_t rf[3] = {0, 0, 0};  // BeginAddress, EndAddress, UnwindInfoAddress
        loader::ReadBytes(img, pe.exception_dir_rva, rf, sizeof(rf));
        rf0_begin = rf[0];
        std::printf("      RUNTIME_FUNCTION[0]: begin=0x%08x end=0x%08x unwind=0x%08x\n",
                    rf[0], rf[1], rf[2]);
        const bool sane = rf[0] < rf[1] && in_image(rf[0], 1) && in_image(rf[1], 0) &&
                          in_image(rf[2], 4);
        check(sane, "first RUNTIME_FUNCTION is well-formed");
    }

    // Register the table with the OS unwinder, then independently confirm the OS
    // can now find unwind info for an address in the mapped image — proof the
    // registration took effect (RtlLookupFunctionEntry searches dynamic tables).
    if (loader::RegisterExceptionTable(img, pe, &err)) {
        if (rf0_begin != 0) {
            DWORD64 found_base = 0;
            const DWORD64 pc = reinterpret_cast<DWORD64>(img.base) + rf0_begin;
            PRUNTIME_FUNCTION f = ::RtlLookupFunctionEntry(pc, &found_base, nullptr);
            char msg[160];
            std::snprintf(msg, sizeof(msg),
                          "RtlLookupFunctionEntry(pc in mapped image) -> %s, base=0x%llx",
                          f ? "found unwind entry" : "NOT FOUND",
                          static_cast<unsigned long long>(found_base));
            check(f != nullptr && found_base == reinterpret_cast<DWORD64>(img.base), msg);
        }
    } else {
        std::printf("  [FAIL] RegisterExceptionTable: %s\n", err.c_str());
        ++failures;
    }

    loader::UnmapImage(&img);

    if (failures == 0) {
        std::printf("PASS: TLS + exception directories parsed and verified in the mapped image\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

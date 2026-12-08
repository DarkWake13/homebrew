// loader/exec_demo.cpp — prove the loader's map -> make-executable -> transfer-
// control path end to end, safely.
//
// Jumping to a real game/CRT entry point is NOT what this does: that entry would
// immediately call its trapped KERNEL32 imports and fault (full HLE is future
// work). Instead this maps a real PE (smoke.exe — our own build artifact) through
// the real loader path (map + relocate + IAT-patch), INSPECTS the bytes currently
// at the entry point and prints them, then overwrites the entry with a tiny,
// self-authored, trivially-inspectable payload:
//
//     mov eax, 0x2A   ; B8 2A 00 00 00
//     ret             ; C3
//
// i.e. "return 42". The image is then marked executable (W^X) and control is
// transferred to the entry exactly as the loader would, verifying the machinery
// (correct mapping, executable page protection, instruction-cache flush, and a
// real call/return into mapped memory). We only ever execute this 6-byte payload
// we wrote ourselves — never the game, never any foreign code.
#include "loader/pe_image.h"
#include "loader/image_mapper.h"
#include "observability/trace.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    obs::Init("exec-logs");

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
    std::printf("parsed %s: pe64=%d entry=0x%08x size_of_image=%u\n",
                path.c_str(), pe.is_pe64, pe.entry_rva, pe.size_of_image);

    const uint64_t kStub = 0xBADC0DE0DEAD0000ULL;  // sentinel import target
    loader::MappedImage img;
    if (!loader::MapImage(path, pe, kStub, &img, &err)) {
        std::printf("FAIL: map: %s\n", err.c_str());
        obs::Shutdown();
        return 1;
    }
    std::printf("mapped at %p, delta=%lld\n", static_cast<void*>(img.base),
                static_cast<long long>(img.reloc_delta));

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    // --- Safety inspection: read and print the bytes currently at the entry. ---
    // (Per the operator's "inspect the code first" instruction. We never execute
    // these original bytes — we only look at them, then replace them with our own.)
    uint8_t orig[16] = {0};
    const bool read_ok = loader::ReadBytes(img, pe.entry_rva, orig, sizeof(orig));
    check(read_ok, "read original entry-point bytes for inspection");
    if (read_ok) {
        std::printf("  entry bytes @0x%08x:", pe.entry_rva);
        for (size_t i = 0; i < sizeof(orig); ++i) std::printf(" %02X", orig[i]);
        std::printf("  (inspected, NOT executed)\n");
    }

    // --- Patch our self-authored benign payload at the entry point. ---
    // mov eax, 0x2A ; ret  — returns 42, no memory access, no imports, no syscalls.
    const uint8_t kPayload[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};
    const uint32_t need = pe.entry_rva + static_cast<uint32_t>(sizeof(kPayload));
    if (need > img.size) {
        std::printf("FAIL: entry + payload (%u) exceeds image size (%u)\n", need, img.size);
        loader::UnmapImage(&img);
        obs::Shutdown();
        return 1;
    }
    // The image is still PAGE_READWRITE here (ProtectExecutable not yet called),
    // so writing through the data mapping is valid.
    std::memcpy(img.base + pe.entry_rva, kPayload, sizeof(kPayload));
    std::printf("  patched %zu-byte payload (mov eax,42 ; ret) at entry\n", sizeof(kPayload));

    // --- Make the image executable (W^X) and transfer control to the entry. ---
    if (!loader::ProtectExecutable(img, &err)) {
        std::printf("FAIL: protect-executable: %s\n", err.c_str());
        loader::UnmapImage(&img);
        obs::Shutdown();
        return 1;
    }
    check(true, "image marked PAGE_EXECUTE_READ + icache flushed");

    using EntryFn = int (*)();
    EntryFn entry = reinterpret_cast<EntryFn>(img.base + pe.entry_rva);
    std::printf("  transferring control to entry at %p ...\n",
                reinterpret_cast<void*>(entry));
    const int rc = entry();
    std::printf("  entry returned %d\n", rc);
    check(rc == 42, "control transferred into mapped code and returned 42");

    loader::UnmapImage(&img);

    if (failures == 0) {
        std::printf("PASS: loader map -> protect -> execute verified on %s\n", path.c_str());
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

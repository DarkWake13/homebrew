// bench/emu_bench_demo.cpp — Full emulator integration test:
// Mounts G:\ at research/testdata/xbox-shaders, runs the standalone Xbox-imported
// PE guest (xbsx_bench.exe) through loader::LoadAndRun TWICE:
//   Run 1 (Cold): fresh pso-cache -> compiles Scarlett RDNA2 ISA via llvm-mc + DXC -> saves .dxil
//   Run 2 (Warm): reuses pso-cache -> exercises disk DXIL cache hits
// Asserts exit code 0 on both runs, populated .dxil cache, and observability session log.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "loader/loader.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_decoder.h"
#include "vfs/vfs.h"

#include <cstdio>
#include <filesystem>
#include <string>

namespace {

std::string FindIsaDir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const char* cands[] = {
        "research/testdata/xbox-shaders",
        "../research/testdata/xbox-shaders",
        "../../research/testdata/xbox-shaders",
        "../../../research/testdata/xbox-shaders",
    };
    for (const char* c : cands) {
        if (fs::exists(fs::path(c) / "branchy_cs_isa.s", ec)) {
            return fs::absolute(c, ec).string();
        }
    }
    return {};
}

std::string FindGuestBenchExe() {
    namespace fs = std::filesystem;
    std::error_code ec;
    char self[MAX_PATH] = {};
    if (::GetModuleFileNameA(nullptr, self, MAX_PATH) > 0) {
        const fs::path p = fs::path(self).parent_path() / "xbsx_bench.exe";
        if (fs::exists(p, ec)) return p.string();
    }
    if (fs::exists("xbsx_bench.exe", ec)) return fs::absolute("xbsx_bench.exe", ec).string();
    return {};
}

size_t CountDxilFiles(const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    size_t n = 0;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() == ".dxil") ++n;
    }
    return n;
}

} // namespace

int main() {
    if (!shaders::DxcAvailable() || !shaders::LlvmMcAvailable()) {
        std::printf("SKIP: dxc.exe or llvm-mc.exe absent\n");
        return 0;
    }
    const std::string isa_dir = FindIsaDir();
    const std::string guest_exe = FindGuestBenchExe();
    if (isa_dir.empty() || guest_exe.empty()) {
        std::printf("FAIL: missing isa_dir='%s' or xbsx_bench.exe='%s'\n",
                    isa_dir.c_str(), guest_exe.c_str());
        return 1;
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string cache_dir = (fs::path(guest_exe).parent_path() / "emu-bench-pso-cache").string();
    fs::remove_all(cache_dir, ec);

    vfs::ClearMounts();
    vfs::AddMount({"G:\\", isa_dir, vfs::Mount::ReadOnlyBase});

    std::printf("=== EmuBench Run 1 (Cold PSO Cache) ===\n");
    loader::LoadOptions opts{};
    opts.game_dir = guest_exe;
    opts.log_dir = "emu-bench-logs-cold";
    opts.pso_cache_dir = cache_dir;
    opts.cmdline = "\"" + guest_exe + "\" --frames=90 --compute-passes=4 --layers=3";
    const int rc1 = loader::LoadAndRun(opts);
    if (rc1 != 0) {
        std::printf("FAIL: cold guest run returned %d\n", rc1);
        return 2;
    }
    const size_t cached = CountDxilFiles(cache_dir);
    std::printf("  [ok] cold run passed; cached %zu DXIL files in %s\n", cached, cache_dir.c_str());
    if (cached < 4) {
        std::printf("FAIL: expected >= 4 cached .dxil shaders (branchy+trans+VS+PS)\n");
        return 3;
    }

    std::printf("=== EmuBench Run 2 (Warm PSO Cache) ===\n");
    opts.log_dir = "emu-bench-logs-warm";
    const int rc2 = loader::LoadAndRun(opts);
    if (rc2 != 0) {
        std::printf("FAIL: warm guest run returned %d\n", rc2);
        return 4;
    }

    if (!fs::exists("emu-bench-logs-warm/session.jsonl", ec)) {
        std::printf("FAIL: missing session.jsonl trace output\n");
        return 5;
    }
    std::printf("PASS: full clean-room emulator bench verified (cold+warm guest execution)\n");
    return 0;
}

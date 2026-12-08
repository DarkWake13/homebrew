// shaders/rdna2_coverage.cpp — a coverage audit of the lifter against REAL,
// compiler-generated gfx1030 ISA (as opposed to the hand-written snippets the other demos
// use). Give it a path to AMDGPU disassembly / assembly text (e.g. the output of
//   clang -x cl -target amdgcn-amd-amdhsa -mcpu=gfx1030 -S kernel.cl
// from a ROCm/LLVM toolchain) and it parses the instruction stream, lifts it as a compute
// program, and reports how many instructions the lifter actually handles vs. leaves
// UNHANDLED — plus the distinct unhandled mnemonics, so the gap between "passes our curated
// demos" and "handles real compiler output" is a number, not a guess.
//
// This is a measurement tool, not a correctness proof: it does NOT run anything on the GPU
// (real kernels use the HSA kernarg ABI, not our SRV/UAV compute model, so they would not
// execute as-is). It answers one honest question: of the instructions a real compiler emits
// for gfx1030, what fraction does the translator recognize today? Clean-room: our own tool
// over our own / open-source kernels compiled with a public toolchain; no game files.
#include "shaders/rdna2_decoder.h"
#include "shaders/shader_lifter.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace {

// Keep only instruction-bearing lines from an assembly/disassembly listing: drop blank
// lines, assembler directives (".amdhsa_kernel", ".text", ".set", …), labels ("foo:") and
// comments (';' or '//' to end of line). What remains is the tab-indented "mnemonic ops"
// form ParseDisassemblyText expects from a disassembly.
std::string KeepInstructions(const std::string& listing) {
    std::ostringstream out;
    std::istringstream in(listing);
    std::string line;
    while (std::getline(in, line)) {
        // Strip trailing comments.
        for (const char* c : {";", "//"}) {
            const size_t p = line.find(c);
            if (p != std::string::npos) line.erase(p);
        }
        // Trim.
        size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        size_t b = line.find_last_not_of(" \t\r");
        const std::string t = line.substr(a, b - a + 1);
        if (t.empty()) continue;
        if (t[0] == '.') continue;                       // directive
        if (t.back() == ':') continue;                   // label
        if (!(std::islower(static_cast<unsigned char>(t[0])) ||
              std::isupper(static_cast<unsigned char>(t[0])))) continue;
        // Real gfx1030 mnemonics never contain '.'; a dotted first token is metadata
        // (e.g. the ".amdgpu_metadata" YAML block's "amdhsa.target:" lines).
        const std::string first = t.substr(0, t.find_first_of(" \t"));
        if (first.find('.') != std::string::npos) continue;
        // Non-instruction noise when disassembling a raw cooked ISA blob (e.g. the Xbox
        // 'ACCC' CS_ISA payload): `s_code_end` is the terminator padding repeated to fill
        // the trailing cache line, and `v_illegal` is what llvm-mc emits for the few
        // container-header bytes before the real entry point — neither is shader work.
        if (first == "s_code_end" || first == "v_illegal") continue;
        out << '\t' << t << '\n';
    }
    return out.str();
}

} // namespace

int main(int argc, char** argv) {
    obs::Init("rdna2-coverage-logs");
    if (argc < 2) {
        std::printf("usage: rdna2_coverage [--wave[=N]] <disassembly-or-asm-text-file> [more...]\n");
        std::printf("  --wave[=N]  lift with the explicit per-lane wave model (N lanes, default 32),\n");
        std::printf("              so wave-parallel ISA (readlane, EXEC loops, LDS _rtn) counts as\n");
        std::printf("              handled; default is the single-invocation scalar lift.\n");
        obs::Shutdown();
        return 2;
    }

    // Optional lift-mode flags:
    //   --wave[=N]         explicit per-lane correctness-sim backend (LiftProgramToHlslWave)
    //   --wave-native[=N]  the SM6 lane-is-a-thread path (LiftProgramToHlslWaveNative), which is
    //                      the full scalar code path + WaveReadLane intrinsics — so it keeps the
    //                      structurizer and every scalar opcode handler, and is the realistic
    //                      denominator for wave-parallel code that would run on the GPU.
    bool wave_mode = false, wave_native_mode = false;
    int wave_size = 32;  // gfx1030 native Wave32
    std::string emit_path;  // if set, write each file's lifted HLSL to <emit_path>[.idx]
    for (int ai = 1; ai < argc; ++ai) {
        const std::string a = argv[ai];
        if (a == "--wave-native") {
            wave_native_mode = true;
        } else if (a.rfind("--wave-native=", 0) == 0) {
            wave_native_mode = true;
            const int n = std::atoi(a.c_str() + 14);
            if (n == 32 || n == 64) wave_size = n;
        } else if (a == "--wave") {
            wave_mode = true;
        } else if (a.rfind("--wave=", 0) == 0) {
            wave_mode = true;
            const int n = std::atoi(a.c_str() + 7);
            if (n == 32 || n == 64) wave_size = n;
        } else if (a.rfind("--emit=", 0) == 0) {
            emit_path = a.substr(7);  // dump the lifted HLSL so it can be fed to DXC
        }
    }

    int total_insts = 0, total_handled = 0, total_unhandled = 0;
    std::map<std::string, int> unhandled_hist;  // mnemonic -> count across all inputs
    int files_ok = 0;

    for (int ai = 1; ai < argc; ++ai) {
        const char* path = argv[ai];
        if (argv[ai][0] == '-') continue;  // skip flags (handled above)
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            std::printf("[skip] cannot open %s\n", path);
            continue;
        }
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string listing = KeepInstructions(ss.str());

        shaders::Rdna2Program prog;
        std::string err;
        if (!shaders::ParseDisassemblyText(listing, &prog, &err)) {
            std::printf("[skip] %s: parse failed: %s\n", path, err.c_str());
            continue;
        }

        // Resolve the numeric PC-relative branch targets llvm-mc emits into labels, so
        // the structurizer can lift s_branch/s_cbranch_* instead of marking them
        // UNHANDLED. Needs per-instruction widths (re-assembled via --show-encoding).
        // KeepInstructions drops only the trailing s_code_end/v_illegal padding and
        // non-byte lines (directives/labels), so the instruction stream here is the
        // contiguous code prefix and relative branch distances resolve unchanged. If
        // width recovery is unavailable (no llvm-mc) the branches simply stay numeric
        // and count as unhandled, exactly as before — resolution only ever helps.
        int unresolved = 0;
        std::vector<int> widths;
        std::string werr;
        if (shaders::ComputeInstWidths(prog, &widths, &werr)) {
            unresolved = shaders::ResolveNumericBranchTargets(&prog, widths, &werr);
        }

        shaders::LiftOptions opts;
        opts.stage = shaders::Stage::Compute;
        const shaders::LiftResult lr =
            wave_native_mode ? shaders::LiftProgramToHlslWaveNative(prog, wave_size)
            : wave_mode       ? shaders::LiftProgramToHlslWave(prog, wave_size)
                              : shaders::LiftProgramToHlsl(prog, opts);

        const int n = static_cast<int>(prog.insts.size());
        const double pct = n ? (100.0 * lr.handled / n) : 0.0;
        std::printf("%-40s  insts=%4d  handled=%4d  unhandled=%4d  coverage=%5.1f%%%s\n",
                    path, n, lr.handled, lr.unhandled, pct,
                    unresolved > 0 ? "  (unresolved branches!)" : "");
        total_insts += n;
        total_handled += lr.handled;
        total_unhandled += lr.unhandled;
        for (const std::string& m : lr.unhandled_mnemonics) unhandled_hist[m]++;
        if (!emit_path.empty()) {
            // Dump the lifted HLSL so it can be fed straight to DXC (the ISA->HLSL->DXIL
            // path). With multiple inputs, suffix with the file index to keep them apart.
            std::string op = (files_ok == 0) ? emit_path : emit_path + "." + std::to_string(files_ok);
            std::ofstream of(op, std::ios::binary);
            if (of) { of << lr.hlsl; std::printf("[emit] %s (%zu bytes)\n", op.c_str(), lr.hlsl.size()); }
        }
        ++files_ok;
    }

    if (files_ok == 0) {
        std::printf("no inputs parsed\n");
        obs::Shutdown();
        return 1;
    }

    const double pct = total_insts ? (100.0 * total_handled / total_insts) : 0.0;
    std::printf("\n==== TOTAL  insts=%d  handled=%d  unhandled=%d  coverage=%.1f%%  [%s lift] ====\n",
                total_insts, total_handled, total_unhandled, pct,
                wave_native_mode ? (wave_size == 64 ? "wave64-native" : "wave32-native")
                : wave_mode      ? (wave_size == 64 ? "wave64" : "wave32")
                                 : "scalar");
    if (!unhandled_hist.empty()) {
        std::printf("---- distinct unhandled mnemonics (%zu) ----\n", unhandled_hist.size());
        for (const auto& kv : unhandled_hist)
            std::printf("  %5d  %s\n", kv.second, kv.first.c_str());
    }
    obs::Shutdown();
    return 0;
}

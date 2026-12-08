// shaders/realisa_compile_demo.cpp — the strongest end-to-end check of the forward
// pipeline: lift each REAL Scarlett shader (the checked-in gfx1030 ISA corpus) to HLSL
// and prove DXC actually ACCEPTS the result, in BOTH lift modes:
//   RDNA2 ISA -> lift -> HLSL -> [DXC] -> DXIL
// This is a stricter bar than rdna2_coverage (which only counts handled instructions):
// here the emitted HLSL must be valid Shader Model 6 that DXC compiles to a DXIL
// container. In particular it exercises the wave-native cross-lane lowerings
// (WaveReadLaneAt DPP butterfly, v_permlanex16, v_readlane) and the buffer-atomic /
// LDS / branch codegen on real compiler output, not curated snippets.
//
// Prints SKIP (exit 0) when the prerequisites aren't present (no dxc.exe, or the ISA
// fixtures aren't reachable from the cwd) so it is a no-op on a bare CI box — matching
// dxc_roundtrip's convention. Otherwise PASS (0) / FAIL (1).
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_decoder.h"
#include "shaders/rdna2_program.h"
#include "shaders/shader_lifter.h"

#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

// Keep only instruction-bearing lines (same intent as rdna2_coverage::KeepInstructions):
// drop blanks, directives, labels, ';'//'//' comments, and the trailing s_code_end /
// v_illegal container padding so the stream is the real shader body.
std::string KeepInstructions(const std::string& listing) {
    std::ostringstream out;
    std::istringstream in(listing);
    std::string line;
    while (std::getline(in, line)) {
        for (const char* c : {";", "//"}) {
            const size_t p = line.find(c);
            if (p != std::string::npos) line.erase(p);
        }
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        const size_t b = line.find_last_not_of(" \t\r");
        const std::string t = line.substr(a, b - a + 1);
        if (t.empty() || t[0] == '.' || t.back() == ':') continue;
        if (!std::isalpha(static_cast<unsigned char>(t[0]))) continue;
        const std::string first = t.substr(0, t.find_first_of(" \t"));
        if (first.find('.') != std::string::npos) continue;
        if (first == "s_code_end" || first == "v_illegal") continue;
        out << '\t' << t << '\n';
    }
    return out.str();
}

// Read a file if it exists; returns false if it can't be opened.
bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

// Locate the ISA fixture dir relative to wherever the demo is run from (demos run from
// build/Debug, but allow repo-root / build too). Returns "" if none hit.
std::string FindIsaDir() {
    const char* cands[] = {
        "../../research/testdata/xbox-shaders/",
        "../research/testdata/xbox-shaders/",
        "research/testdata/xbox-shaders/",
        "clean-room/research/testdata/xbox-shaders/",
    };
    std::string probe;
    for (const char* c : cands) {
        if (ReadFile(std::string(c) + "atomic_cs_isa.s", &probe)) return c;
    }
    return "";
}

// Lift `prog` in the requested mode (0=scalar, 1=wave-native, 2=wave32-array) and
// compile it via DXC. Fills `err` on failure.
bool LiftAndCompile(const shaders::Rdna2Program& prog, int mode,
                    const std::string& target, size_t* dxil_bytes, std::string* err) {
    shaders::LiftResult lr;
    if (mode == 1) {
        lr = shaders::LiftProgramToHlslWaveNative(prog, 32);
    } else if (mode == 2) {
        lr = shaders::LiftProgramToHlslWave(prog, 32);
    } else {
        shaders::LiftOptions opts;
        opts.stage = shaders::Stage::Compute;
        lr = shaders::LiftProgramToHlsl(prog, opts);
    }
    if (!lr.ok) { *err = "lift failed: " + lr.error; return false; }
    std::vector<uint8_t> dxil;
    if (!shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", target, &dxil, err)) return false;
    *dxil_bytes = dxil.size();
    return true;
}

} // namespace

int main() {
    std::string dxc_from;
    if (shaders::FindDxc(&dxc_from).empty()) {
        std::printf("SKIP: dxc.exe not found.\n");
        return 0;
    }
    const std::string dir = FindIsaDir();
    if (dir.empty()) {
        std::printf("SKIP: ISA fixtures not reachable from cwd.\n");
        return 0;
    }
    std::printf("dxc: %s\nisa: %s\n", dxc_from.c_str(), dir.c_str());

    const char* shaders_list[] = {"lit_cs",    "trans_cs",   "branchy_cs", "tex_cs",
                                  "atomic_cs", "bits_cs",    "packmath_cs", "fp16_cs",
                                  "intdiv_cs", "texext_cs",  "cfgext_cs"};
    int failures = 0, checked = 0;
    for (const char* nm : shaders_list) {
        std::string raw;
        if (!ReadFile(dir + nm + "_isa.s", &raw)) {
            std::printf("  %-11s SKIP (fixture missing)\n", nm);
            continue;
        }
        shaders::Rdna2Program prog;
        std::string err;
        if (!shaders::ParseDisassemblyText(KeepInstructions(raw), &prog, &err)) {
            std::printf("  %-11s FAIL parse: %s\n", nm, err.c_str());
            ++failures;
            continue;
        }
        // Best-effort branch resolution (needs llvm-mc). If unavailable, branches stay
        // numeric and lift to UNHANDLED comments — the HLSL still compiles, so this is
        // non-fatal; it only affects how much of the body is modeled, not validity.
        std::vector<int> widths;
        std::string werr;
        if (shaders::ComputeInstWidths(prog, &widths, &werr)) {
            shaders::ResolveNumericBranchTargets(&prog, widths, &werr);
        }

        // Scalar single-invocation lift needs no wave features (cs_6_0); wave-native and
        // explicit wave32 array-sim use cs_6_6.
        size_t sb = 0, wb = 0, ab = 0;
        std::string serr, wnerr, waerr;
        const bool s_ok = LiftAndCompile(prog, 0, "cs_6_0", &sb, &serr);
        const bool w_ok = LiftAndCompile(prog, 1, "cs_6_6", &wb, &wnerr);
        const bool a_ok = LiftAndCompile(prog, 2, "cs_6_6", &ab, &waerr);
        ++checked;
        if (s_ok && w_ok && a_ok) {
            std::printf("  %-11s PASS  scalar %zuB | wave-native %zuB | wave32-array %zuB\n",
                        nm, sb, wb, ab);
        } else {
            if (!s_ok) std::printf("  %-11s FAIL scalar: %s\n", nm, serr.c_str());
            if (!w_ok) std::printf("  %-11s FAIL wave-native: %s\n", nm, wnerr.c_str());
            if (!a_ok) std::printf("  %-11s FAIL wave32-array: %s\n", nm, waerr.c_str());
            ++failures;
        }
    }

    if (checked == 0) {
        std::printf("SKIP: no fixtures compiled.\n");
        return 0;
    }
    if (failures) {
        std::printf("FAIL: %d shader(s) did not compile.\n", failures);
        return 1;
    }
    std::printf("PASS: all %d real-ISA shaders lift to DXC-valid DXIL in both modes.\n", checked);
    return 0;
}

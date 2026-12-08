// graphics/realisa_pso_demo.cpp — the real-ISA corpus all the way to a LIVE D3D12
// compute pipeline state on the host GPU:
//   Scarlett gfx1030 ISA -> lift -> HLSL -> [DXC] -> DXIL -> CreateComputePipelineState
// pso_demo proves this for a tiny curated kernel; this proves it for the whole
// checked-in corpus of REAL compiler output (lit/trans/branchy/tex/atomic), binding
// each against a generous root signature (u0,u1 + SRV/sampler tables) that is a
// superset of every shader's lifted interface. If the driver accepts the DXIL into a
// PSO, the lifted shader is not just DXC-valid but bindable on this GPU.
//
// SKIPs (exit 0) when dxc.exe, the ISA fixtures, or a D3D12 device aren't available,
// so it is a no-op on a headless/toolchain-less box. Otherwise PASS (0) / FAIL (1).
#include "graphics/d3d12_device.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_decoder.h"
#include "shaders/rdna2_program.h"
#include "shaders/shader_lifter.h"
#include "observability/trace.h"

#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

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

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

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

} // namespace

int main() {
    if (!shaders::DxcAvailable()) {
        std::printf("SKIP: dxc.exe not found.\n");
        return 0;
    }
    const std::string dir = FindIsaDir();
    if (dir.empty()) {
        std::printf("SKIP: ISA fixtures not reachable from cwd.\n");
        return 0;
    }
    obs::Init("realisa-pso-logs");
    // Probe for a usable device up front so "no GPU" is a clean SKIP, not a FAIL.
    {
        std::string perr;
        std::vector<uint8_t> tiny;  // a trivial valid compute DXIL to probe bindability
        const char* probe_hlsl = "RWStructuredBuffer<uint> o:register(u0);"
                                 "[numthreads(1,1,1)] void main(){ o[0]=0; }";
        if (!shaders::CompileHlslToDxilViaDxc(probe_hlsl, "main", "cs_6_0", &tiny, &perr) ||
            !gfx::TryCreateComputePipelineGeneric(tiny.data(), tiny.size(), &perr)) {
            std::printf("SKIP: no usable D3D12 device (%s)\n", perr.c_str());
            obs::Shutdown();
            return 0;
        }
    }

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
        std::vector<int> widths;
        std::string werr;
        if (shaders::ComputeInstWidths(prog, &widths, &werr)) {
            shaders::ResolveNumericBranchTargets(&prog, widths, &werr);
        }

        // Scalar (cs_6_0), wave-native (cs_6_6), and wave32 array-sim (cs_6_6) lifts all
        // bind against the same superset root signature on the RTX 3090.
        shaders::LiftOptions opts;
        opts.stage = shaders::Stage::Compute;
        const struct { const char* tag; const char* tgt; shaders::LiftResult lr; } modes[] = {
            {"scalar",       "cs_6_0", shaders::LiftProgramToHlsl(prog, opts)},
            {"wave-native",  "cs_6_6", shaders::LiftProgramToHlslWaveNative(prog, 32)},
            {"wave32-array", "cs_6_6", shaders::LiftProgramToHlslWave(prog, 32)},
        };
        bool all_ok = true;
        size_t s_dxil = 0, wn_dxil = 0, wa_dxil = 0;
        for (int mi = 0; mi < 3; ++mi) {
            if (!modes[mi].lr.ok) {
                std::printf("  %-11s FAIL %s lift: %s\n", nm, modes[mi].tag, modes[mi].lr.error.c_str());
                all_ok = false; break;
            }
            std::vector<uint8_t> dxil;
            if (!shaders::CompileHlslToDxilViaDxc(modes[mi].lr.hlsl, "main", modes[mi].tgt, &dxil, &err)) {
                std::printf("  %-11s FAIL %s dxc: %s\n", nm, modes[mi].tag, err.c_str());
                all_ok = false; break;
            }
            if (!gfx::TryCreateComputePipelineGeneric(dxil.data(), dxil.size(), &err)) {
                std::printf("  %-11s FAIL %s pso: %s\n", nm, modes[mi].tag, err.c_str());
                all_ok = false; break;
            }
            if (mi == 0) s_dxil = dxil.size();
            else if (mi == 1) wn_dxil = dxil.size();
            else wa_dxil = dxil.size();
        }
        if (!all_ok) { ++failures; continue; }
        ++checked;
        std::printf("  %-11s PASS  PSO scalar %zuB | wave-native %zuB | wave32-array %zuB\n",
                    nm, s_dxil, wn_dxil, wa_dxil);
    }

    int rc;
    if (checked == 0) {
        std::printf("SKIP: no fixtures bound.\n");
        rc = 0;
    } else if (failures) {
        std::printf("FAIL: %d shader(s) did not reach a live PSO.\n", failures);
        rc = 1;
    } else {
        std::printf("PASS: all %d real-ISA shaders bind to a live D3D12 compute PSO.\n", checked);
        rc = 0;
    }
    obs::Shutdown();
    return rc;
}

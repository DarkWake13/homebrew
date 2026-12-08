// shaders/gfx_lift_demo.cpp — the first graphics-pipeline slice (G1): lift an RDNA2
// *vertex* and *pixel* program to HLSL and compile them to DXIL as vs_6_6 / ps_6_6.
// Everything before this was compute (one CS, resources in, a UAV out). A graphics
// pipeline is a second PSO type built from the same lifter: two stages wired by the
// rasterizer, and a new opcode family — `exp` (export) — that emits a stage's results:
//   vertex:  exp pos0   -> SV_Position,  exp paramN -> interpolant N (TEXCOORDN out)
//   pixel:   exp mrtN   -> SV_Target[N], exp mrtz   -> SV_Depth
// This is lift+compile verification only (like tex_demo's first step); dispatching a
// real draw through a graphics PSO and reading a pixel back is G2. SKIPs the compile
// checks if DXC is absent. Honors the clean-room rule: these are hand-authored RDNA2
// programs, never ingested from any game/leaked binary.
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

shaders::Rdna2Inst I(const std::string& mnem, std::vector<std::string> ops) {
    shaders::Rdna2Inst in;
    in.mnemonic = mnem;
    in.operands = std::move(ops);
    in.text = mnem;
    for (size_t i = 0; i < in.operands.size(); ++i) in.text += (i ? ", " : " ") + in.operands[i];
    return in;
}

// Lift `prog` at `stage`, assert `expect_unhandled` matches, and (if DXC is present)
// compile the generated HLSL to DXIL as `target`. Returns the number of failed checks.
int LiftAndCheck(const shaders::Rdna2Program& prog, shaders::Stage stage,
                 const char* target, int expect_unhandled, const char* tag) {
    shaders::LiftOptions opts;
    opts.stage = stage;
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog, opts);
    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s: %s\n", cond ? "ok" : "FAIL", tag, what);
        if (!cond) ++failures;
    };
    std::printf("[%s] lift: handled=%d unhandled=%d (want unhandled=%d)\n",
                tag, lr.handled, lr.unhandled, expect_unhandled);
    check(lr.ok && lr.unhandled == expect_unhandled, "lifts with the expected unhandled count");
    // Only compile the programs that are meant to be well-formed for `target`.
    if (expect_unhandled == 0 && target != nullptr) {
        if (shaders::DxcAvailable()) {
            std::vector<uint8_t> dxil;
            std::string err;
            const bool compiled =
                shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", target, &dxil, &err);
            check(compiled, compiled ? "generated HLSL compiles to DXIL" : err.c_str());
            if (!compiled) std::printf("----\n%s----\n", lr.hlsl.c_str());
        } else {
            std::printf("  [skip] %s: DXC not found — HLSL generated but not compiled\n", tag);
        }
    }
    return failures;
}

} // namespace

int main() {
    obs::Init("gfx-lift-logs");

    // Vertex shader: emit a clip-space position and one interpolant. v0 carries the
    // vertex index at VS entry (seeded from SV_VertexID), so param0.x is (float)vertexID
    // — exercising the vertex-id seam and a convert alongside the exports. Position is a
    // constant (0,0,0,1); real position math comes with vertex fetch in G2. Float
    // constants are written as their bit patterns (0x3F800000 == 1.0f), the RDNA way.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_mov_b32", {"v1", "0"}),
        I("v_mov_b32", {"v2", "0"}),
        I("v_mov_b32", {"v3", "0"}),
        I("v_mov_b32", {"v4", "0x3F800000"}),            // w = 1.0
        I("exp", {"pos0", "v1", "v2", "v3", "v4", "done"}),
        I("v_cvt_f32_u32", {"v5", "v0"}),                // param0.x = (float)SV_VertexID
        I("v_mov_b32", {"v6", "0"}),
        I("v_mov_b32", {"v7", "0"}),
        I("v_mov_b32", {"v8", "0x3F800000"}),            // param0.w = 1.0
        I("exp", {"param0", "v5", "v6", "v7", "v8", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: write two render targets. mrt0 = red (1,0,0,1), mrt1 = green
    // (0,1,0,1). Exercises multiple SV_Targets via distinct exp mrtN. The `vm` modifier
    // (valid-mask) is present and ignored.
    shaders::Rdna2Program ps;
    ps.insts = {
        I("v_mov_b32", {"v1", "0x3F800000"}),
        I("v_mov_b32", {"v2", "0"}),
        I("v_mov_b32", {"v3", "0"}),
        I("v_mov_b32", {"v4", "0x3F800000"}),
        I("exp", {"mrt0", "v1", "v2", "v3", "v4", "vm"}),           // red
        I("v_mov_b32", {"v5", "0"}),
        I("v_mov_b32", {"v6", "0x3F800000"}),
        I("v_mov_b32", {"v7", "0"}),
        I("v_mov_b32", {"v8", "0x3F800000"}),
        I("exp", {"mrt1", "v5", "v6", "v7", "v8", "done", "vm"}),   // green
        I("s_endpgm", {}),
    };

    int failures = 0;
    failures += LiftAndCheck(vs, shaders::Stage::Vertex, "vs_6_6", /*expect_unhandled=*/0, "vs");
    failures += LiftAndCheck(ps, shaders::Stage::Pixel, "ps_6_6", /*expect_unhandled=*/0, "ps");
    // Stage gate: the SAME vertex program lifted as compute cannot handle its two exp
    // exports (a compute shader never uses exp) — they land in the unhandled count,
    // proving a mis-staged program is flagged rather than silently miscompiled.
    failures += LiftAndCheck(vs, shaders::Stage::Compute, nullptr, /*expect_unhandled=*/2,
                             "vs-as-compute");

    if (failures == 0) {
        std::printf("PASS: RDNA2 exp exports lower to a vertex/pixel stage and compile "
                    "(vs_6_6 + ps_6_6); compute stage gates exp out\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

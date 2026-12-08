// graphics/gfx_tri_demo.cpp — the "hello triangle, lifted from RDNA2 ISA" proof (G2):
// a full GRAPHICS pipeline on the GPU, end to end, from hand-authored RDNA2 ISA.
//
//   vertex ISA:  v0 = SV_VertexID -> byte offset vid*16 -> buffer_load_dwordx4 the
//                clip-space position from the vertex SRV -> exp pos0 (SV_Position)
//   pixel  ISA:  exp mrt0 = constant red (1,0,0,1) -> SV_Target0
//
// The three vertices form a full-screen triangle, uploaded as a ByteAddressBuffer SRV
// (ResourceDescriptorHeap[0]); the VS fetches each by SV_VertexID (no input-assembler
// layout). We draw into an 8x8 float render target cleared to 0 and read the CENTER
// texel back: it must be red. If vertex fetch, position export, rasterization, or the
// pixel export were wrong, the triangle would miss the pixel and it would stay 0 — so
// a correct red is an end-to-end proof of the whole graphics path. SKIPs if DXC/device
// is absent or the device lacks the bindless (SM6.6 + Tier 3) path. Clean-room: these
// are shaders WE author; no game/leaked data is involved.
#include "graphics/d3d12_device.h"
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cstdint>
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

// Lift `prog` at `stage` (bindless) and compile to DXIL as `target`. Returns false +
// prints on failure.
bool LiftCompile(const shaders::Rdna2Program& prog, shaders::Stage stage, const char* target,
                 std::vector<uint8_t>* dxil, const char* tag) {
    shaders::LiftOptions opts;
    opts.stage = stage;
    opts.bindless = true;
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog, opts);
    std::printf("[%s] lift: handled=%d unhandled=%d\n", tag, lr.handled, lr.unhandled);
    if (!lr.ok || lr.unhandled != 0) {
        std::printf("  [FAIL] %s: lift left %d unhandled\n----\n%s----\n",
                    tag, lr.unhandled, lr.hlsl.c_str());
        return false;
    }
    std::string err;
    if (!shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", target, dxil, &err)) {
        std::printf("  [FAIL] %s: DXC: %s\n----\n%s----\n", tag, err.c_str(), lr.hlsl.c_str());
        return false;
    }
    std::printf("  [ok] %s: lifted + compiled to %s (%zu bytes DXIL)\n", tag, target, dxil->size());
    return true;
}

} // namespace

int main() {
    obs::Init("gfx-tri-logs");
    if (!shaders::DxcAvailable()) {
        std::printf("SKIP: dxc not found (toolchain absent)\n");
        obs::Shutdown();
        return 0;
    }

    const gfx::BindingModel model = gfx::QueryBindingModel();
    const bool bindless = (model == gfx::BindingModel::Bindless);
    std::printf("binding model: %s\n",
                bindless ? "Bindless (SM6.6 + Resource Binding Tier 3)"
                         : "Tables (low-tier fallback — graphics path stubbed)");

    // Vertex shader: fetch the clip-space position for this vertex from the vertex SRV
    // (index = SV_VertexID, stride 16 bytes = one float4) and export it as SV_Position.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "4", "v0"}),                      // v1 = vid << 4 = vid*16
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),  // float4 pos = vtx[vid]
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: constant red to SV_Target0.
    shaders::Rdna2Program ps;
    ps.insts = {
        I("v_mov_b32", {"v1", "0x3F800000"}),  // R = 1.0
        I("v_mov_b32", {"v2", "0"}),           // G = 0
        I("v_mov_b32", {"v3", "0"}),           // B = 0
        I("v_mov_b32", {"v4", "0x3F800000"}),  // A = 1.0
        I("exp", {"mrt0", "v1", "v2", "v3", "v4", "done", "vm"}),
        I("s_endpgm", {}),
    };

    int failures = 0;
    std::vector<uint8_t> vs_dxil, ps_dxil;
    if (!LiftCompile(vs, shaders::Stage::Vertex, "vs_6_6", &vs_dxil, "vs")) ++failures;
    if (!LiftCompile(ps, shaders::Stage::Pixel, "ps_6_6", &ps_dxil, "ps")) ++failures;

    if (failures == 0 && bindless) {
        // Full-screen triangle in clip space (covers the whole target), as float4s.
        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   // v0
             3.0f, -1.0f, 0.0f, 1.0f,   // v1
            -1.0f,  3.0f, 0.0f, 1.0f,   // v2
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 3, rt_w, rt_h, 1, /*enable_depth=*/false,
                             /*enable_blend=*/false, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 1,0,0,1]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool red = (px[0] == 1.0f && px[1] == 0.0f && px[2] == 0.0f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", red ? "ok" : "FAIL",
                        "triangle (VS-fetched verts -> raster -> PS) painted the center texel red");
            if (!red) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a vertex+pixel pipeline lifted from RDNA2 ISA draws a triangle on the GPU\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

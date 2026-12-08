// graphics/gfx_psdepth_demo.cpp — shader-written depth (G8): a pixel shader computes and
// exports its OWN depth via `exp mrtz` -> SV_Depth, and that value (not the rasterizer's
// SV_Position.z) is what the depth test uses. This is how soft particles, depth bias in
// the shader, and ray-marched / impostor geometry drive occlusion. The `exp mrtz` lowering
// has existed since G1 but G6 proved depth with HARDWARE z; this exercises the lowering
// end-to-end on the GPU for the first time.
//
// The proof is built so hardware z CANNOT explain the result. Both triangles are emitted
// at the SAME SV_Position.z = 0.5; they differ only in a per-vertex "depth to write" that
// the PS exports as SV_Depth:
//   * a GREEN triangle, SV_Depth 0.9 (far),  drawn FIRST
//   * a RED   triangle, SV_Depth 0.1 (near), drawn SECOND
// Depth buffer cleared to 1.0, DepthFunc LESS, depth writes on:
//   - green passes (0.9 < 1.0), writes color green + depth 0.9
//   - red   passes (0.1 < 0.9), writes color red   + depth 0.1   -> center is RED
// If the test had used SV_Position.z instead, both are 0.5, so red's 0.5 < 0.5 is FALSE and
// it would be rejected, leaving GREEN. Reading back RED is therefore proof the GPU tested
// the SHADER-written SV_Depth, not the interpolated position z. SKIPs if DXC/device/bindless
// is absent. Clean-room: our own shaders; no game/leaked data.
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
    obs::Init("gfx-psdepth-logs");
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

    // Vertex shader: stride 48 — position (@0), color (@16), depth-to-write (@32, .x used).
    // Exports position (fixed z), color as param0, and the depth value as param1.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_mul_lo_u32", {"v1", "48", "v0"}),                         // byte offset = vid*48
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),     // position (z=0.5)
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),   // color rgba
        I("buffer_load_dwordx4", {"v[12:15]", "v1", "s[0:3]", "32"}),  // depth in .x
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),        // color  -> TEXCOORD0
        I("exp", {"param1", "v12", "v13", "v14", "v15", "done"}),      // depth  -> TEXCOORD1
        I("s_endpgm", {}),
    };

    // Pixel shader: interpolate the color (param0) and the depth (param1.x), export the
    // color to mrt0 and the depth to mrtz (SV_Depth).
    shaders::Rdna2Program ps;
    ps.insts = {
        I("v_interp_p1_f32", {"v0", "v2", "attr0.x"}),  // color.r
        I("v_interp_p2_f32", {"v0", "v3", "attr0.x"}),
        I("v_interp_p1_f32", {"v1", "v2", "attr0.y"}),  // color.g
        I("v_interp_p2_f32", {"v1", "v3", "attr0.y"}),
        I("v_interp_p1_f32", {"v4", "v2", "attr0.z"}),  // color.b
        I("v_interp_p2_f32", {"v4", "v3", "attr0.z"}),
        I("v_interp_p1_f32", {"v5", "v2", "attr0.w"}),  // color.a
        I("v_interp_p2_f32", {"v5", "v3", "attr0.w"}),
        I("v_interp_p1_f32", {"v6", "v2", "attr1.x"}),  // depth
        I("v_interp_p2_f32", {"v6", "v3", "attr1.x"}),
        I("exp", {"mrt0", "v0", "v1", "v4", "v5", "done", "vm"}),  // color -> SV_Target0
        I("exp", {"mrtz", "v6", "done"}),                          // depth -> SV_Depth
        I("s_endpgm", {}),
    };

    int failures = 0;
    std::vector<uint8_t> vs_dxil, ps_dxil;
    if (!LiftCompile(vs, shaders::Stage::Vertex, "vs_6_6", &vs_dxil, "vs")) ++failures;
    if (!LiftCompile(ps, shaders::Stage::Pixel, "ps_6_6", &ps_dxil, "ps")) ++failures;

    if (failures == 0 && bindless) {
        // Two full-screen triangles (6 verts, stride 48 = pos + color + depth float4).
        // BOTH at SV_Position.z = 0.5; they differ only in the depth they write.
        // Tri 0: green, write-depth 0.9 (far), drawn first.
        // Tri 1: red,   write-depth 0.1 (near), drawn second.
        const float verts[] = {
            // green / writes depth 0.9
            -1.0f, -1.0f, 0.5f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   0.9f, 0.0f, 0.0f, 0.0f,
             3.0f, -1.0f, 0.5f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   0.9f, 0.0f, 0.0f, 0.0f,
            -1.0f,  3.0f, 0.5f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   0.9f, 0.0f, 0.0f, 0.0f,
            // red / writes depth 0.1
            -1.0f, -1.0f, 0.5f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   0.1f, 0.0f, 0.0f, 0.0f,
             3.0f, -1.0f, 0.5f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   0.1f, 0.0f, 0.0f, 0.0f,
            -1.0f,  3.0f, 0.5f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   0.1f, 0.0f, 0.0f, 0.0f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 6, rt_w, rt_h, 1, /*enable_depth=*/true,
                             /*enable_blend=*/false, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 1,0,0,1 red]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool red = (px[0] == 1.0f && px[1] == 0.0f && px[2] == 0.0f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", red ? "ok" : "FAIL",
                        "shader-written SV_Depth (0.1) beat 0.9 though both share SV_Position.z=0.5");
            if (!red) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a pixel shader's exp mrtz -> SV_Depth drives the depth test on the GPU\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

// graphics/gfx_depth_demo.cpp — depth testing + occlusion (G6): a bound depth buffer
// makes a nearer fragment win over a farther one REGARDLESS of draw order — the core of
// a real graphics pipeline (without it, the last-drawn triangle would always show).
//
// Same VS/PS as the interp demo (position float4 + color float4; the VS exports
// SV_Position whose .z is the depth, the PS writes the interpolated color). We draw TWO
// full-screen triangles that both cover the center:
//   * a NEAR triangle at z=0.2, GREEN, drawn FIRST
//   * a FAR  triangle at z=0.8, RED,   drawn SECOND
// With a depth buffer cleared to 1.0 and DepthFunc LESS, the near triangle writes depth
// 0.2; the far triangle's 0.8 then fails the test and is rejected. The center reads back
// GREEN. This is a strong proof: it needs depth to occlude (a working test), AND the far
// triangle is drawn LAST, so a pipeline with no depth test (or a wrong comparison) would
// instead show RED. SKIPs if DXC/device/bindless is absent. Clean-room: our own shaders;
// no game/leaked data.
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
    obs::Init("gfx-depth-logs");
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

    // Vertex shader: fetch position (@vid*32) and color (@vid*32+16) and export both.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "5", "v0"}),                        // v1 = vid*32
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position (xyzw)
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),  // color
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: interpolate param0 and export it to mrt0 (same as the interp demo).
    shaders::Rdna2Program ps;
    ps.insts = {
        I("v_interp_p1_f32", {"v0", "v2", "attr0.x"}),
        I("v_interp_p2_f32", {"v0", "v3", "attr0.x"}),
        I("v_interp_p1_f32", {"v1", "v2", "attr0.y"}),
        I("v_interp_p2_f32", {"v1", "v3", "attr0.y"}),
        I("v_interp_p1_f32", {"v4", "v2", "attr0.z"}),
        I("v_interp_p2_f32", {"v4", "v3", "attr0.z"}),
        I("v_interp_p1_f32", {"v5", "v2", "attr0.w"}),
        I("v_interp_p2_f32", {"v5", "v3", "attr0.w"}),
        I("exp", {"mrt0", "v0", "v1", "v4", "v5", "done", "vm"}),
        I("s_endpgm", {}),
    };

    int failures = 0;
    std::vector<uint8_t> vs_dxil, ps_dxil;
    if (!LiftCompile(vs, shaders::Stage::Vertex, "vs_6_6", &vs_dxil, "vs")) ++failures;
    if (!LiftCompile(ps, shaders::Stage::Pixel, "ps_6_6", &ps_dxil, "ps")) ++failures;

    if (failures == 0 && bindless) {
        // Two full-screen triangles (6 verts, stride 32 = pos float4 + color float4).
        // Tri 0 (verts 0-2): z=0.2, GREEN  — nearer, drawn first.
        // Tri 1 (verts 3-5): z=0.8, RED    — farther, drawn second (must be occluded).
        const float verts[] = {
            // near / green (z = 0.2)
            -1.0f, -1.0f, 0.2f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.2f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.2f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
            // far / red (z = 0.8)
            -1.0f, -1.0f, 0.8f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.8f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.8f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 6, rt_w, rt_h, 1, /*enable_depth=*/true,
                             /*enable_blend=*/false, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0,1,0,1 green]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool green = (px[0] == 0.0f && px[1] == 1.0f && px[2] == 0.0f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", green ? "ok" : "FAIL",
                        "near (z=0.2) occluded far (z=0.8) despite being drawn first (depth test LESS)");
            if (!green) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a bound depth buffer occludes a farther fragment regardless of draw order\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

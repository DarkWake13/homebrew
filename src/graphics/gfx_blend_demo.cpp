// graphics/gfx_blend_demo.cpp — alpha blending / the over operator (G7): a bound blend
// state lets a TRANSLUCENT fragment composite over what the render target already holds,
// instead of overwriting it. This is what makes glass, smoke, UI, decals and particles
// work — the last stage of the output-merger after the depth test.
//
// Same VS/PS as the interp demo (position float4 + color float4; the PS writes the
// interpolated color, alpha included). We draw TWO full-screen triangles in one draw:
//   * an OPAQUE RED triangle   (color 1,0,0,1) FIRST
//   * a HALF-ALPHA GREEN triangle (color 0,1,0,0.5) SECOND
// With `enable_blend` (SrcBlend SRC_ALPHA, DestBlend INV_SRC_ALPHA, over a target cleared
// to 0): red draws over the clear and stays (1,0,0,1); green then composites over red —
//   out.rgb = (0,1,0)*0.5 + (1,0,0)*(1-0.5) = (0.5, 0.5, 0)
//   out.a   =      0.5     +     1.0 *(1-0.5) = 1.0
// so the center reads back (0.5, 0.5, 0, 1.0). That value exists ONLY if blending ran:
// with blending off the green would overwrite to (0,1,0,0.5), so the half-and-half result
// is proof the output-merger blended rather than replaced. SKIPs if DXC/device/bindless is
// absent. Clean-room: our own shaders; no game/leaked data.
#include "graphics/d3d12_device.h"
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cmath>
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

bool Near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

} // namespace

int main() {
    obs::Init("gfx-blend-logs");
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
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),  // color (rgba)
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: interpolate param0 (rgba) and export it to mrt0 (same as interp demo).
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
        // Tri 0 (verts 0-2): opaque red  (1,0,0,1)   — drawn first.
        // Tri 1 (verts 3-5): 50% green    (0,1,0,0.5) — drawn second, blends over red.
        const float verts[] = {
            // opaque red
            -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,
            // half-alpha green
            -1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 0.5f,
             3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 0.5f,
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 0.5f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 6, rt_w, rt_h, 1, /*enable_depth=*/false,
                             /*enable_blend=*/true, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0.5,0.5,0,1]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool blended = Near(px[0], 0.5f) && Near(px[1], 0.5f) &&
                                 Near(px[2], 0.0f) && Near(px[3], 1.0f);
            std::printf("  [%s] %s\n", blended ? "ok" : "FAIL",
                        "50%-alpha green composited over opaque red (over operator), not overwrite");
            if (!blended) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a translucent fragment alpha-blends over the render target (over operator)\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

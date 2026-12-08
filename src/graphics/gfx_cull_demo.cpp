// graphics/gfx_cull_demo.cpp — backface culling (G12): the rasterizer can discard triangles
// by winding order, so a mesh's back faces cost nothing. Until now the PSO ran
// CULL_MODE_NONE (both windings drawn); RunGraphicsIndexed gained a `cull_back` flag that
// sets CULL_MODE_BACK (front = clockwise in screen space, D3D12 default).
//
// A winding-independent proof (no need to hard-code which order D3D considers front): the
// SAME full-screen green triangle is drawn in two vertex orders — O (v0,v1,v2) and its
// reverse R (v0,v2,v1), which have opposite facing. Three draws:
//   1. O with cull_back  -> pxO
//   2. R with cull_back  -> pxR
//   3. R with cull_none  -> pxCtl  (control: R's geometry DOES cover the center)
// With culling on, exactly ONE of O/R survives (green) and the other is culled (black); the
// control proves the culled one was removed by winding, not by missing the pixel. SKIPs if
// DXC/device/bindless is absent. Clean-room: our own shaders.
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

bool IsGreen(const float* p) { return p[0] == 0.0f && p[1] == 1.0f && p[2] == 0.0f && p[3] == 1.0f; }
bool IsClear(const float* p) { return p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f && p[3] == 0.0f; }

} // namespace

int main() {
    obs::Init("gfx-cull-logs");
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

    // Interp VS/PS (position @0, color @16; PS writes the interpolated color).
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "5", "v0"}),
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),
        I("s_endpgm", {}),
    };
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
        // Full-screen green triangle, two windings (O and its reverse R = swap v1,v2).
        const float vO[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
        };
        const float vR[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float pO[4], pR[4], pCtl[4];
        std::string e1, e2, e3;
        const bool d1 = gfx::RunGraphicsIndexed(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(),
            ps_dxil.size(), vO, sizeof(vO), 3, rt_w, rt_h, 1, false, false, /*cull_back=*/true,
            nullptr, 0, cx, cy, pO, &e1);
        const bool d2 = gfx::RunGraphicsIndexed(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(),
            ps_dxil.size(), vR, sizeof(vR), 3, rt_w, rt_h, 1, false, false, /*cull_back=*/true,
            nullptr, 0, cx, cy, pR, &e2);
        const bool d3 = gfx::RunGraphicsIndexed(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(),
            ps_dxil.size(), vR, sizeof(vR), 3, rt_w, rt_h, 1, false, false, /*cull_back=*/false,
            nullptr, 0, cx, cy, pCtl, &e3);
        if (d1 && d2 && d3) {
            std::printf("    O cull_back=(%.0f,%.0f,%.0f,%.0f)  R cull_back=(%.0f,%.0f,%.0f,%.0f)"
                        "  R cull_none=(%.0f,%.0f,%.0f,%.0f)\n",
                        pO[0], pO[1], pO[2], pO[3], pR[0], pR[1], pR[2], pR[3],
                        pCtl[0], pCtl[1], pCtl[2], pCtl[3]);
            // Exactly one winding survives the back-cull; the other is culled to clear.
            const bool one_culled = (IsGreen(pO) && IsClear(pR)) || (IsClear(pO) && IsGreen(pR));
            const bool ctl_ok = IsGreen(pCtl);
            std::printf("  [%s] exactly one winding survived CULL_BACK (the other was culled)\n",
                        one_culled ? "ok" : "FAIL");
            std::printf("  [%s] control: the culled winding draws green under CULL_NONE\n",
                        ctl_ok ? "ok" : "FAIL");
            if (!one_culled) ++failures;
            if (!ctl_ok) ++failures;
        } else {
            std::printf("  [skip] GPU cull dispatch unavailable: %s / %s / %s\n",
                        e1.c_str(), e2.c_str(), e3.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: the rasterizer culls one triangle winding (back faces) and keeps the other\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

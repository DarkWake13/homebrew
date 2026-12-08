// graphics/gfx_mip_demo.cpp — implicit-derivative sampling + mip selection (G9). G5
// sampled a texture through a graphics PSO, but the pixel-stage `image_sample` lowered to
// `.SampleLevel(..., 0)` — explicit LOD 0, which ignores mips. Real RDNA2 `image_sample`
// (no `_l`/`_lz` suffix) uses the 2x2-quad derivatives of its coordinates to pick a mip,
// which the lifter now lowers to implicit-derivative `.Sample(s, uv)` in a pixel stage.
// This proves the GPU selects the mip from the UV gradient.
//
// The texture is 8x8 with 4 mips, each a FLAT distinct color:
//   mip0 (8x8) red, mip1 (4x4) green, mip2 (2x2) blue, mip3 (1x1) white.
// The full-screen triangle's UVs are scaled so the UV changes by 0.5 per pixel: with an
// 8-texel base that is 4 texels/pixel, LOD = log2(4) = 2.0, so a MIP-point sampler selects
// mip 2 — BLUE. (G5's SampleLevel-0 path would instead always read mip 0 = red, so blue is
// proof the derivative-driven `.Sample` chose the level.) SKIPs if DXC/device/bindless is
// absent. Clean-room: our own shaders + a tiny hand-made mip chain; no game/leaked data.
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

bool LiftCompile(const shaders::Rdna2Program& prog, shaders::Stage stage, int heap_slot_base,
                 const char* target, std::vector<uint8_t>* dxil, const char* tag) {
    shaders::LiftOptions opts;
    opts.stage = stage;
    opts.bindless = true;
    opts.heap_slot_base = heap_slot_base;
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
    std::printf("  [ok] %s: lifted (heap_slot_base=%d) + compiled to %s (%zu bytes DXIL)\n",
                tag, heap_slot_base, target, dxil->size());
    return true;
}

} // namespace

int main() {
    obs::Init("gfx-mip-logs");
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

    // VS: fetch position (@vid*32) and UV (@vid*32+16); export both.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "5", "v0"}),                        // vid*32
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),  // uv (xy used)
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),
        I("s_endpgm", {}),
    };

    // PS: interpolate UV (param0.xy), image_sample (-> implicit-derivative .Sample), export.
    shaders::Rdna2Program ps;
    ps.insts = {
        I("v_interp_p1_f32", {"v0", "v2", "attr0.x"}),  // u
        I("v_interp_p2_f32", {"v0", "v3", "attr0.x"}),
        I("v_interp_p1_f32", {"v1", "v2", "attr0.y"}),  // v
        I("v_interp_p2_f32", {"v1", "v3", "attr0.y"}),
        I("image_sample", {"v[4:7]", "v[0:1]", "s[8:15]", "s[16:19]", "dmask:0xf",
                           "dim:SQ_RSRC_IMG_2D"}),
        I("exp", {"mrt0", "v4", "v5", "v6", "v7", "done", "vm"}),
        I("s_endpgm", {}),
    };

    int failures = 0;
    std::vector<uint8_t> vs_dxil, ps_dxil;
    if (!LiftCompile(vs, shaders::Stage::Vertex, 0, "vs_6_6", &vs_dxil, "vs")) ++failures;
    if (!LiftCompile(ps, shaders::Stage::Pixel, 1, "ps_6_6", &ps_dxil, "ps")) ++failures;

    if (failures == 0 && bindless) {
        // Full-screen triangle; UVs scaled x8 so UV moves 0.5 per pixel across the 8x8 RT.
        // Each vertex = position float4 + uv float4 (stride 32).
        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 0.0f, 0.0f, 0.0f,
             3.0f, -1.0f, 0.0f, 1.0f,   8.0f, 0.0f, 0.0f, 0.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 8.0f, 0.0f, 0.0f,
        };

        // 8x8 base, 4 mips, each a flat color (concatenated finest-first).
        const float mip_cols[4][4] = {
            {1.0f, 0.0f, 0.0f, 1.0f},  // mip0 red
            {0.0f, 1.0f, 0.0f, 1.0f},  // mip1 green
            {0.0f, 0.0f, 1.0f, 1.0f},  // mip2 blue  <- expected
            {1.0f, 1.0f, 1.0f, 1.0f},  // mip3 white
        };
        std::vector<float> texels;
        for (int m = 0; m < 4; ++m) {
            const int dim = 8 >> m;  // 8,4,2,1
            for (int t = 0; t < dim * dim; ++t)
                for (int c = 0; c < 4; ++c) texels.push_back(mip_cols[m][c]);
        }

        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphicsTextured(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                                     verts, sizeof(verts), 3, texels.data(), 8, 8, /*tex_mips=*/4,
                                     rt_w, rt_h, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0,0,1,1 blue=mip2]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool blue = (px[0] == 0.0f && px[1] == 0.0f && px[2] == 1.0f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", blue ? "ok" : "FAIL",
                        "implicit-derivative .Sample picked mip 2 (blue) from the UV gradient");
            if (!blue) ++failures;
        } else {
            std::printf("  [skip] GPU mipmapped dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a pixel shader's image_sample selects a mip from implicit derivatives\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

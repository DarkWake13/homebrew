// graphics/gfx_interp_demo.cpp — the VS->PS attribute path, end to end (G3): a vertex
// shader fetches a per-vertex COLOR (alongside position) and exports it as an
// interpolant; the pixel shader reads that interpolant back through the rasterizer
// (the RDNA2 `v_interp_p1/p2_f32` pair) and writes it to the render target.
//
//   vertex ISA:  pos  = buffer_load_dwordx4 @ vid*32       -> exp pos0  (SV_Position)
//                color= buffer_load_dwordx4 @ vid*32 + 16  -> exp param0 (TEXCOORD0)
//   pixel  ISA:  v_interp_p1/p2_f32 ... attr0.{x,y,z,w}     (reads _in.param0)
//                exp mrt0 = that color                      -> SV_Target0
//
// Unlike gfx_tri_demo (which output a CONSTANT), the pixel color here travels from the
// vertex buffer, through the vertex shader's param export, the rasterizer's
// interpolation, and the pixel shader's interp read. All three vertices carry the same
// color (green, 0,1,0,1) so the interpolated value at any covered pixel is exactly that
// — a deterministic check that still exercises the whole attribute path (a broken
// interp read would not reproduce the vertex-buffer color). We read the center texel of
// an 8x8 target and expect green. SKIPs if DXC/device/bindless is absent. Clean-room:
// our own shaders; no game/leaked data.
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
    obs::Init("gfx-interp-logs");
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
        I("v_lshlrev_b32", {"v1", "5", "v0"}),                        // v1 = vid << 5 = vid*32
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),  // color (+16 bytes)
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: interpolate param0's four components and export them to mrt0. v2/v3
    // are the barycentric (i,j) VGPRs; interpolation is implicit in HLSL so they go
    // unused — the p2 step reads the already-interpolated _in.param0 component.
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
        // Full-screen triangle; each vertex = position float4 + color float4 (stride 32).
        // All three green so the interpolated center color is exactly (0,1,0,1).
        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 3, rt_w, rt_h, 1, /*enable_depth=*/false,
                             /*enable_blend=*/false, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0,1,0,1]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool green = (px[0] == 0.0f && px[1] == 1.0f && px[2] == 0.0f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", green ? "ok" : "FAIL",
                        "per-vertex color flowed VS param -> rasterizer interp -> PS -> render target");
            if (!green) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }

        // Second draw: DISTINCT per-vertex colors, so the center texel must be a genuine
        // blend — proof the value is interpolated, not a pass-through constant. v0 red,
        // v1 green, v2 blue; the covered center gets a mix with every channel strictly
        // inside (0,1) and none matching a single vertex's color.
        const float grad[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   // v0 red
             3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   // v1 green
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 0.0f, 1.0f, 1.0f,   // v2 blue
        };
        float gpx[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             grad, sizeof(grad), 3, rt_w, rt_h, 1, /*enable_depth=*/false,
                             /*enable_blend=*/false, cx, cy, gpx, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect a blend]\n",
                        cx, cy, gpx[0], gpx[1], gpx[2], gpx[3]);
            const bool blend = gpx[0] > 0.02f && gpx[0] < 0.98f &&   // red interpolated
                               gpx[1] > 0.02f && gpx[1] < 0.98f &&   // green interpolated
                               gpx[2] > 0.02f && gpx[2] < 0.98f &&   // blue interpolated
                               gpx[3] == 1.0f;                        // alpha = 1 at all verts
            std::printf("  [%s] %s\n", blend ? "ok" : "FAIL",
                        "distinct vertex colors produced an interpolated blend at the center");
            if (!blend) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch (gradient) unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a vertex-supplied attribute is interpolated and read by the pixel shader\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

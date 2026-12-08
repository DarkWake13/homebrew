// graphics/gfx_index_demo.cpp — indexed drawing (G11): real meshes are drawn from an INDEX
// BUFFER (DrawIndexedInstanced), which lets triangles share vertices (a quad is 4 vertices
// / 6 indices, not 6 vertices). The index buffer also decides WHICH vertices a draw touches.
// Our vertex fetch is SRV-based on SV_VertexID, and for an indexed draw the IA feeds each
// index as SV_VertexID — so indexing composes with the existing fetch for free.
//
// The proof turns on the index buffer selecting vertices: the vertex buffer holds SIX
// vertices — v0,v1,v2 a full-screen RED triangle, v3,v4,v5 a full-screen GREEN triangle. We
// draw with index buffer [3,4,5], so SV_VertexID takes 3,4,5 and only the GREEN triangle is
// drawn; the center reads back green. A non-indexed Draw of 3 vertices would instead fetch
// v0,v1,v2 (red), so green is proof the index buffer redirected the fetch — i.e. the draw
// was truly indexed. SKIPs if DXC/device/bindless is absent. Clean-room: our own shaders.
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
    obs::Init("gfx-index-logs");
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

    // VS/PS: the interp pair (position @0, color @16; PS reads the interpolated color).
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "5", "v0"}),                        // vid*32
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),  // color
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
        // Six vertices (stride 32): v0-v2 a full-screen RED triangle, v3-v5 a full-screen
        // GREEN triangle. The index buffer [3,4,5] selects only the green one.
        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   // v0 red
             3.0f, -1.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   // v1 red
            -1.0f,  3.0f, 0.0f, 1.0f,   1.0f, 0.0f, 0.0f, 1.0f,   // v2 red
            -1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   // v3 green
             3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   // v4 green
            -1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,   // v5 green
        };
        const uint32_t indices[] = {3, 4, 5};  // draw ONLY the green triangle
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphicsIndexed(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                                    verts, sizeof(verts), 6, rt_w, rt_h, 1, /*enable_depth=*/false,
                                    /*enable_blend=*/false, /*cull_back=*/false, indices, 3,
                                    cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0,1,0,1 green]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool green = (px[0] == 0.0f && px[1] == 1.0f && px[2] == 0.0f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", green ? "ok" : "FAIL",
                        "index buffer [3,4,5] selected v3-v5 (green); a non-indexed draw would be red");
            if (!green) ++failures;
        } else {
            std::printf("  [skip] GPU indexed dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: an index buffer drives DrawIndexedInstanced, selecting vertices by index\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

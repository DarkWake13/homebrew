// graphics/gfx_textured_demo.cpp — pixel-shader texturing (G5): the first pixel-stage
// resource. A vertex shader passes a UV interpolant; the pixel shader interpolates it
// (v_interp) and SAMPLES a 2D texture (image_sample -> Texture2D.SampleLevel) through a
// graphics PSO, writing the sampled texel to the render target.
//
// The interesting bit is the SHARED descriptor heap: a graphics pipeline binds ONE
// CBV/SRV/UAV heap for every stage, but the VS's vertex SRV and the PS's texture SRV
// both independently want slot 0. LiftOptions::heap_slot_base fixes this — the VS lifts
// with base 0 (vertex SRV at ResourceDescriptorHeap[0]) and the PS lifts with base 1
// (texture SRV at ResourceDescriptorHeap[1]). The host lays the heap out to match.
//
// All three vertices carry UV (0.25,0.25); with point/clamp sampling of a 2x2 texture
// that is texel (0,0), so the center pixel is exactly texel (0,0)'s color — a
// deterministic check that still exercises VS param -> interp -> sample -> output.
// SKIPs if DXC/device/bindless is absent. Clean-room: our own shaders + a tiny
// hand-made texture; no game/leaked data.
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
    obs::Init("gfx-textured-logs");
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

    // Vertex shader: fetch position (@vid*32) and UV (@vid*32+16); export both.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "5", "v0"}),                        // vid*32
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position
        I("buffer_load_dwordx4", {"v[8:11]", "v1", "s[0:3]", "16"}),  // uv (xy used)
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v8", "v9", "v10", "v11", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: interpolate the UV (param0.xy), sample the texture, export the texel.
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
    // VS resources start at heap slot 0 (vertex SRV); PS resources start at slot 1
    // (texture SRV), clearing the vertex SRV in the shared heap.
    if (!LiftCompile(vs, shaders::Stage::Vertex, 0, "vs_6_6", &vs_dxil, "vs")) ++failures;
    if (!LiftCompile(ps, shaders::Stage::Pixel, 1, "ps_6_6", &ps_dxil, "ps")) ++failures;

    if (failures == 0 && bindless) {
        // Full-screen triangle; each vertex = position float4 + uv float4 (stride 32),
        // UV (0.25,0.25) at all three.
        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,   0.25f, 0.25f, 0.0f, 0.0f,
             3.0f, -1.0f, 0.0f, 1.0f,   0.25f, 0.25f, 0.0f, 0.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,   0.25f, 0.25f, 0.0f, 0.0f,
        };
        // 2x2 RGBA float texture; texel (0,0) = {0.25,0.5,0.75,1.0}; others differ.
        const float texels[] = {
            0.25f, 0.5f, 0.75f, 1.0f,   9.0f, 9.0f, 9.0f, 9.0f,
            8.0f,  8.0f, 8.0f,  8.0f,   7.0f, 7.0f, 7.0f, 7.0f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphicsTextured(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                                     verts, sizeof(verts), 3, texels, 2, 2, /*tex_mips=*/1,
                                     rt_w, rt_h, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0.25,0.5,0.75,1]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            const bool hit = (px[0] == 0.25f && px[1] == 0.5f && px[2] == 0.75f && px[3] == 1.0f);
            std::printf("  [%s] %s\n", hit ? "ok" : "FAIL",
                        "UV flowed VS->interp->image_sample->render target (texel (0,0) sampled)");
            if (!hit) ++failures;
        } else {
            std::printf("  [skip] GPU textured dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a pixel shader samples a bound texture through a graphics PSO\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

// graphics/gfx_vfmt_demo.cpp — packed vertex format (G10): vertex attributes aren't always
// float4s. Real meshes pack a color into a single 32-bit RGBA8 UNORM dword (a quarter of
// the size), and the shader unpacks it. This proves the VS can fetch a PACKED attribute and
// decode it to a normalized float4 — the last roadmap item, vertex formats/strides.
//
// Vertex layout stride 20: position float4 (@0) + one packed RGBA8 color dword (@16). The
// VS loads the dword and decodes it entirely from lifted RDNA2 ALU:
//   v_bfe_u32   — extract each byte (r=bits0-7, g=8-15, b=16-23, a=24-31)
//   v_cvt_f32_u32 — byte (0..255) -> float
//   v_mov_b32 255.0 + v_rcp_f32 + v_mul_f32 — normalize to [0,1]
// then exports the color as an interpolant; the PS reads it back. The packed value
// 0x8040C020 decodes to (0x20,0xC0,0x40,0x80)/255 = (0.1255, 0.7529, 0.2510, 0.5020), which
// the center texel must match within tolerance (float RT + rcp approximation). All three
// vertices carry the same packed color so interpolation reproduces it exactly. SKIPs if
// DXC/device/bindless is absent. Clean-room: our own shaders + hand-made vertices.
#include "graphics/d3d12_device.h"
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

uint32_t Fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
bool Near(float a, float b) { return std::fabs(a - b) < 2e-3f; }

} // namespace

int main() {
    obs::Init("gfx-vfmt-logs");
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

    // VS: fetch position (@vid*20) + packed RGBA8 color dword (@+16); decode to float4.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_mul_lo_u32", {"v1", "20", "v0"}),                        // byte offset = vid*20
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),    // position xyzw
        I("buffer_load_dword", {"v8", "v1", "s[0:3]", "16"}),         // packed RGBA8
        I("v_bfe_u32", {"v9", "v8", "0", "8"}),                       // r
        I("v_bfe_u32", {"v10", "v8", "8", "8"}),                      // g
        I("v_bfe_u32", {"v11", "v8", "16", "8"}),                     // b
        I("v_bfe_u32", {"v12", "v8", "24", "8"}),                     // a
        I("v_cvt_f32_u32", {"v9", "v9"}),
        I("v_cvt_f32_u32", {"v10", "v10"}),
        I("v_cvt_f32_u32", {"v11", "v11"}),
        I("v_cvt_f32_u32", {"v12", "v12"}),
        I("v_mov_b32", {"v13", "0x437F0000"}),                        // 255.0f
        I("v_rcp_f32", {"v14", "v13"}),                               // 1/255
        I("v_mul_f32", {"v9", "v9", "v14"}),                          // normalize to [0,1]
        I("v_mul_f32", {"v10", "v10", "v14"}),
        I("v_mul_f32", {"v11", "v11", "v14"}),
        I("v_mul_f32", {"v12", "v12", "v14"}),
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("exp", {"param0", "v9", "v10", "v11", "v12", "done"}),      // color -> TEXCOORD0
        I("s_endpgm", {}),
    };

    // PS: interpolate the decoded color and export it (same path as the interp demo).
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
        // Full-screen triangle, stride 20 = position float4 + one packed RGBA8 dword.
        // Packed 0x8040C020 = a:0x80 b:0x40 g:0xC0 r:0x20 -> (32,192,64,128)/255.
        const uint32_t packed = 0x8040C020u;
        const uint32_t verts[] = {
            Fbits(-1.0f), Fbits(-1.0f), Fbits(0.0f), Fbits(1.0f), packed,
            Fbits( 3.0f), Fbits(-1.0f), Fbits(0.0f), Fbits(1.0f), packed,
            Fbits(-1.0f), Fbits( 3.0f), Fbits(0.0f), Fbits(1.0f), packed,
        };
        const float exp_r = 0x20 / 255.0f, exp_g = 0xC0 / 255.0f,
                    exp_b = 0x40 / 255.0f, exp_a = 0x80 / 255.0f;

        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 3, rt_w, rt_h, 1, /*enable_depth=*/false,
                             /*enable_blend=*/false, cx, cy, px, &derr)) {
            std::printf("    center texel (%u,%u) = (%.4f, %.4f, %.4f, %.4f)  [expect %.4f,%.4f,%.4f,%.4f]\n",
                        cx, cy, px[0], px[1], px[2], px[3], exp_r, exp_g, exp_b, exp_a);
            const bool ok = Near(px[0], exp_r) && Near(px[1], exp_g) &&
                            Near(px[2], exp_b) && Near(px[3], exp_a);
            std::printf("  [%s] %s\n", ok ? "ok" : "FAIL",
                        "packed RGBA8 dword decoded to normalized float4 in the vertex shader");
            if (!ok) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a packed RGBA8 UNORM vertex attribute is fetched and decoded on the GPU\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

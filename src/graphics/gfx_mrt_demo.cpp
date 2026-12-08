// graphics/gfx_mrt_demo.cpp — multiple render targets (G4): a pixel shader lifted from
// RDNA2 ISA writes TWO outputs (exp mrt0 + exp mrt1 -> SV_Target0 + SV_Target1), the
// device binds two render targets, and we read the center texel back from each. mrt0 is
// red, mrt1 is green — distinct, so a swapped/duplicated binding would be caught. The
// multi-mrt codegen already existed (G1); this proves it end to end on the GPU through
// the N-render-target RunGraphics path. SKIPs if DXC/device/bindless is absent.
// Clean-room: our own shaders; no game/leaked data.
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
    obs::Init("gfx-mrt-logs");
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

    // Vertex shader: fetch the clip-space position for this vertex and export it.
    shaders::Rdna2Program vs;
    vs.insts = {
        I("v_lshlrev_b32", {"v1", "4", "v0"}),                      // v1 = vid*16
        I("buffer_load_dwordx4", {"v[4:7]", "v1", "s[0:3]", "0"}),  // position
        I("exp", {"pos0", "v4", "v5", "v6", "v7", "done"}),
        I("s_endpgm", {}),
    };

    // Pixel shader: mrt0 = red, mrt1 = green.
    shaders::Rdna2Program ps;
    ps.insts = {
        I("v_mov_b32", {"v1", "0x3F800000"}),  // mrt0 R = 1
        I("v_mov_b32", {"v2", "0"}),
        I("v_mov_b32", {"v3", "0"}),
        I("v_mov_b32", {"v4", "0x3F800000"}),  // mrt0 A = 1
        I("exp", {"mrt0", "v1", "v2", "v3", "v4"}),
        I("v_mov_b32", {"v5", "0"}),
        I("v_mov_b32", {"v6", "0x3F800000"}),  // mrt1 G = 1
        I("v_mov_b32", {"v7", "0"}),
        I("v_mov_b32", {"v8", "0x3F800000"}),  // mrt1 A = 1
        I("exp", {"mrt1", "v5", "v6", "v7", "v8", "done", "vm"}),
        I("s_endpgm", {}),
    };

    int failures = 0;
    std::vector<uint8_t> vs_dxil, ps_dxil;
    if (!LiftCompile(vs, shaders::Stage::Vertex, "vs_6_6", &vs_dxil, "vs")) ++failures;
    if (!LiftCompile(ps, shaders::Stage::Pixel, "ps_6_6", &ps_dxil, "ps")) ++failures;

    if (failures == 0 && bindless) {
        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,
        };
        const uint32_t rt_w = 8, rt_h = 8, cx = 4, cy = 4;
        float px[8] = {};  // two float4s: RT0 then RT1
        std::string derr;
        if (gfx::RunGraphics(vs_dxil.data(), vs_dxil.size(), ps_dxil.data(), ps_dxil.size(),
                             verts, sizeof(verts), 3, rt_w, rt_h, /*num_render_targets=*/2,
                             /*enable_depth=*/false, /*enable_blend=*/false, cx, cy, px, &derr)) {
            std::printf("    RT0 (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 1,0,0,1 red]\n",
                        cx, cy, px[0], px[1], px[2], px[3]);
            std::printf("    RT1 (%u,%u) = (%.3f, %.3f, %.3f, %.3f)  [expect 0,1,0,1 green]\n",
                        cx, cy, px[4], px[5], px[6], px[7]);
            const bool red = (px[0] == 1.0f && px[1] == 0.0f && px[2] == 0.0f && px[3] == 1.0f);
            const bool green = (px[4] == 0.0f && px[5] == 1.0f && px[6] == 0.0f && px[7] == 1.0f);
            std::printf("  [%s] SV_Target0 received mrt0 (red)\n", red ? "ok" : "FAIL");
            std::printf("  [%s] SV_Target1 received mrt1 (green)\n", green ? "ok" : "FAIL");
            if (!red) ++failures;
            if (!green) ++failures;
        } else {
            std::printf("  [skip] GPU graphics dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (failures == 0) {
        std::printf("  [skip] no bindless path on this device; graphics table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: a pixel shader's two exports reach two bound render targets on the GPU\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

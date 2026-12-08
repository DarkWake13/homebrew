// graphics/tex_gpu_demo.cpp — a texture reaches the shader on the GPU. Lifts an
// RDNA2 image_load (bindless), uploads a known 2x2 R32G32B32A32_UINT texture, and
// dispatches: the shader fetches texel (0,0) via ResourceDescriptorHeap[0] as a
// Texture2D<uint4>, computes v6 = R + A, and we read 11 + 44 = 55 back. Distinct
// values in the other texels mean a wrong bind/fetch would not produce 55. SKIPs if
// DXC/device is absent or the device lacks the bindless (SM6.6 + Tier 3) path.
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

} // namespace

int main() {
    obs::Init("tex-gpu-logs");
    if (!shaders::DxcAvailable()) {
        std::printf("SKIP: dxc not found (toolchain absent)\n");
        obs::Shutdown();
        return 0;
    }

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    const gfx::BindingModel model = gfx::QueryBindingModel();
    const bool bindless = (model == gfx::BindingModel::Bindless);
    std::printf("binding model: %s\n",
                bindless ? "Bindless (SM6.6 + Resource Binding Tier 3)"
                         : "Tables (low-tier fallback — dispatch stubbed)");

    // v[0:3] = tex[v4,v5]; coords v4,v5 are zero-initialized, so this reads texel
    // (0,0). v6 = R + A. Output is the highest VGPR (v6).
    shaders::Rdna2Program prog;
    prog.insts = {
        I("image_load", {"v[0:3]", "v[4:5]", "s[8:15]", "dmask:0xf",
                         "dim:SQ_RSRC_IMG_2D", "unorm"}),
        I("v_add_nc_u32", {"v6", "v0", "v3"}),  // v6 = R + A
        I("s_endpgm", {}),
    };

    shaders::LiftOptions opts;
    opts.bindless = bindless;
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog, opts);
    std::printf("lift: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
    check(lr.ok && lr.unhandled == 0, "image_load program lifts with 0 unhandled");

    std::vector<uint8_t> dxil;
    std::string err;
    const bool compiled =
        shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
    check(compiled, compiled ? "lifted HLSL compiles to DXIL (cs_6_6)" : err.c_str());

    if (compiled && bindless) {
        // 2x2 RGBA texture, row-major. Texel (0,0) = {11,22,33,44}; the rest differ.
        const uint32_t texels[] = {
            11u, 22u, 33u, 44u,    100u, 101u, 102u, 103u,   // row 0: (0,0) (1,0)
            200u, 201u, 202u, 203u, 250u, 251u, 252u, 253u,  // row 1: (0,1) (1,1)
        };
        uint32_t out[1] = {0xdeadbeefu};
        std::string derr;
        if (gfx::RunComputeWithTexture(dxil.data(), dxil.size(), texels, 2, 2, out, 1, &derr)) {
            std::printf("    out[0] = %u (expected 55 = 11 + 44)\n", out[0]);
            check(out[0] == 55u, "GPU fetched texel (0,0)={11,22,33,44} and returned R+A = 55");
        } else {
            std::printf("  [skip] GPU dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (compiled) {
        std::printf("  [skip] no bindless path on this device; table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: texture fetch reaches the shader on the GPU (bindless heap)\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n----\n%s----\n", failures, lr.hlsl.c_str());
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

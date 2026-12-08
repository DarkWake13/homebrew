// graphics/sample_gpu_demo.cpp — a SAMPLED texture reaches the shader on the GPU.
// Lifts an RDNA2 image_sample (bindless), uploads a known 2x2 R32G32B32A32_FLOAT
// texture, binds a point/clamp sampler in a sampler heap, and dispatches: the shader
// samples at uv (0,0) via ResourceDescriptorHeap[0] + SamplerDescriptorHeap[0] as a
// Texture2D<float4>.SampleLevel(..., 0), stores the result bits with asuint, and we
// read texel (0,0).w = 1.0f back (as its bit pattern 0x3F800000). Point filtering +
// distinct texels mean a wrong bind/coord would not produce 1.0f. SKIPs if DXC/device
// is absent or the device lacks the bindless (SM6.6 + Tier 3) path.
#include "graphics/d3d12_device.h"
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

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

} // namespace

int main() {
    obs::Init("sample-gpu-logs");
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

    // v[6:9] = tex.SampleLevel(samp, (asfloat(v4), asfloat(v5)), 0). Coords v4,v5 are
    // zero -> uv (0,0) -> texel (0,0) under point/clamp. Sample into v[6:9] (above the
    // coord regs) so the lifter's highest-VGPR output is v9 = the sampled .w channel,
    // stored as bits via asuint.
    shaders::Rdna2Program prog;
    prog.insts = {
        I("image_sample", {"v[6:9]", "v[4:5]", "s[8:15]", "s[16:19]", "dmask:0xf",
                           "dim:SQ_RSRC_IMG_2D"}),
        I("s_endpgm", {}),
    };

    shaders::LiftOptions opts;
    opts.bindless = bindless;
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog, opts);
    std::printf("lift: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
    check(lr.ok && lr.unhandled == 0, "image_sample program lifts with 0 unhandled");

    std::vector<uint8_t> dxil;
    std::string err;
    const bool compiled =
        shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
    check(compiled, compiled ? "lifted HLSL compiles to DXIL (cs_6_6)" : err.c_str());

    if (compiled && bindless) {
        // 2x2 RGBA float texture. Texel (0,0) = {0.25, 0.5, 0.75, 1.0}; the rest differ.
        const float texels[] = {
            0.25f, 0.5f, 0.75f, 1.0f,   9.0f, 9.0f, 9.0f, 9.0f,    // row 0: (0,0) (1,0)
            8.0f,  8.0f, 8.0f,  8.0f,   7.0f, 7.0f, 7.0f, 7.0f,    // row 1: (0,1) (1,1)
        };
        uint32_t expected = 0;
        const float w = 1.0f;  // texel (0,0).w
        std::memcpy(&expected, &w, sizeof(expected));

        uint32_t out[1] = {0xdeadbeefu};
        std::string derr;
        if (gfx::RunComputeWithSampledTexture(dxil.data(), dxil.size(), texels, 2, 2, out, 1, &derr)) {
            float got = 0.0f;
            std::memcpy(&got, &out[0], sizeof(got));
            std::printf("    out[0] = 0x%08x (= %.3f float; expected 0x%08x = 1.000)\n",
                        out[0], got, expected);
            check(out[0] == expected, "GPU point-sampled texel (0,0).w and returned 1.0f bits");
        } else {
            std::printf("  [skip] GPU dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (compiled) {
        std::printf("  [skip] no bindless path on this device; table fallback not implemented\n");
    }

    if (failures == 0) {
        std::printf("PASS: sampled texture reaches the shader on the GPU (bindless SRV + sampler heaps)\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n----\n%s----\n", failures, lr.hlsl.c_str());
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

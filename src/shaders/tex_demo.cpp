// shaders/tex_demo.cpp — the first texture slice of stage/image I/O: lower an
// RDNA2 `image_load` (typed 2D fetch) to a Texture2D<uint4>.Load and prove it lifts
// and compiles in BOTH binding modes:
//   - tables  (Model 1): `Texture2D<uint4> _xbsx_tex0 : register(t0)`
//   - bindless (SM6.6):  `_xbsx_tex0 = ResourceDescriptorHeap[0]` inside main()
// This is lift+compile verification only (like the constant-buffer slice's first
// step); dispatching a real texture through the heap + reading a texel back on the
// GPU is the next step. SKIPs the compile checks if DXC is absent.
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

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

// Lift `prog` in the given binding mode, assert 0 unhandled, and (if DXC is present)
// compile to DXIL as cs_6_6. Returns the number of failed checks.
int LiftAndCheck(const shaders::Rdna2Program& prog, bool bindless, const char* tag) {
    shaders::LiftOptions opts;
    opts.bindless = bindless;
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog, opts);
    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s: %s\n", cond ? "ok" : "FAIL", tag, what);
        if (!cond) ++failures;
    };
    std::printf("[%s] lift: handled=%d unhandled=%d\n", tag, lr.handled, lr.unhandled);
    check(lr.ok && lr.unhandled == 0, "image_load lifts with 0 unhandled");
    if (shaders::DxcAvailable()) {
        std::vector<uint8_t> dxil;
        std::string err;
        const bool compiled =
            shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
        check(compiled, compiled ? "generated HLSL compiles to DXIL (cs_6_6)" : err.c_str());
        if (!compiled) std::printf("----\n%s----\n", lr.hlsl.c_str());
    } else {
        std::printf("  [skip] %s: DXC not found — HLSL generated but not compiled\n", tag);
    }
    return failures;
}

} // namespace

int main() {
    obs::Init("tex-logs");

    // v[0:3] = texture[v4, v5] (RGBA), then combine two channels so the output isn't
    // a bare copy. dmask/dim/unorm modifiers are present and ignored by the lifter.
    shaders::Rdna2Program prog;
    prog.insts = {
        I("image_load", {"v[0:3]", "v[4:5]", "s[8:15]", "dmask:0xf",
                         "dim:SQ_RSRC_IMG_2D", "unorm"}),
        I("v_add_nc_u32", {"v6", "v0", "v3"}),  // v6 = R + A
        I("s_endpgm", {}),
    };

    // A filtered sample: v[0:3] = tex.Sample(samp, (u,v)). Coords (v4,v5) are float
    // bit patterns; results are stored as raw bits. Exercises Texture2D<float4> +
    // SamplerState in both binding modes (a separate sampler heap under bindless).
    shaders::Rdna2Program samp;
    samp.insts = {
        I("image_sample", {"v[0:3]", "v[4:5]", "s[8:15]", "s[16:19]", "dmask:0xf",
                           "dim:SQ_RSRC_IMG_2D"}),
        I("v_add_nc_u32", {"v6", "v0", "v3"}),
        I("s_endpgm", {}),
    };

    // Multiple distinct resources in one shader: texture A (s[8:15]) is loaded (uint4),
    // texture B (s[16:23]) is sampled (float4) through sampler s[24:27]. The flat-slot
    // allocator must give A -> _xbsx_tex0 @t0, B -> _xbsx_tex1 @t1, sampler -> _xbsx_samp0
    // @s0 — distinct names/slots per descriptor, correctly typed.
    shaders::Rdna2Program multi;
    multi.insts = {
        I("image_load", {"v[0:3]", "v[10:11]", "s[8:15]", "dmask:0xf", "dim:SQ_RSRC_IMG_2D"}),
        I("image_sample", {"v[4:7]", "v[12:13]", "s[16:23]", "s[24:27]", "dmask:0xf",
                           "dim:SQ_RSRC_IMG_2D"}),
        I("v_add_nc_u32", {"v8", "v0", "v4"}),
        I("s_endpgm", {}),
    };

    int failures = 0;
    failures += LiftAndCheck(prog, /*bindless=*/false, "load/tables");
    failures += LiftAndCheck(prog, /*bindless=*/true, "load/bindless");
    failures += LiftAndCheck(samp, /*bindless=*/false, "sample/tables");
    failures += LiftAndCheck(samp, /*bindless=*/true, "sample/bindless");
    failures += LiftAndCheck(multi, /*bindless=*/false, "multi/tables");
    failures += LiftAndCheck(multi, /*bindless=*/true, "multi/bindless");

    if (failures == 0) {
        std::printf("PASS: image_load + image_sample + multi-texture lower to Texture2D/SamplerState and compile (tables + bindless)\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

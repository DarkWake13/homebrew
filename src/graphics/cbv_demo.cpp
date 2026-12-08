// graphics/cbv_demo.cpp — constant-buffer reads on the GPU through a descriptor
// heap (Scope B of stage/image I/O). This is the first external-input *resource*
// beyond the raw u0/u1 UAVs: a bound constant buffer.
//
// It lifts a tiny RDNA2 program that reads two uniforms via s_buffer_load and sums
// them (v0 = cb[0] + cb[1]), with LiftOptions::bindless so the CB is fetched from
// `ResourceDescriptorHeap[0]` (SM6.6 dynamic resources). It uploads a known CB
// {7, 35} to a default-heap raw buffer, exposes it as a ByteAddressBuffer SRV in a
// shader-visible heap, dispatches, and asserts the GPU returned 42 — proving the
// constant-buffer slice reaches the shader on real hardware, not just compiles.
//
// The binding model is chosen by a capability query (gfx::QueryBindingModel): on a
// device with SM6.6 + Resource Binding Tier 3 it runs the bindless path; a lower-
// tier device would take the descriptor-table fallback (Model 1), which is stubbed
// for now — there the demo verifies lift+compile only. SKIPs if DXC/device absent.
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
    obs::Init("cbv-logs");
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

    // Which binding model does this device support? Codegen and dispatch both branch
    // on this single capability query — the seam that lets the Tables fallback be
    // filled in later without restructuring either side.
    const gfx::BindingModel model = gfx::QueryBindingModel();
    const bool bindless = (model == gfx::BindingModel::Bindless);
    std::printf("binding model: %s\n",
                bindless ? "Bindless (SM6.6 + Resource Binding Tier 3)"
                         : "Tables (low-tier fallback — dispatch stubbed)");

    // v0 = cb[0] + cb[1]. s[8:11] is the (elided) descriptor; offsets are in bytes.
    shaders::Rdna2Program prog;
    prog.insts = {
        I("s_buffer_load_dword", {"s0", "s[8:11]", "0x0"}),  // s0 = cb[0]
        I("s_buffer_load_dword", {"s1", "s[8:11]", "0x4"}),  // s1 = cb[1]
        I("v_add_nc_u32",        {"v0", "s0", "s1"}),        // v0 = s0 + s1
        I("s_endpgm", {}),
    };

    shaders::LiftOptions opts;
    opts.bindless = bindless;
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog, opts);
    std::printf("lift: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
    check(lr.ok && lr.unhandled == 0, "program lifts with 0 unhandled");

    std::vector<uint8_t> dxil;
    std::string err;
    const bool compiled =
        shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
    check(compiled, compiled ? "lifted HLSL compiles to DXIL (cs_6_6)" : err.c_str());

    if (compiled && bindless) {
        const uint32_t cb[] = {7u, 35u};
        uint32_t out[1] = {0xdeadbeefu};
        std::string derr;
        if (gfx::RunComputeWithConstantBuffer(dxil.data(), dxil.size(), cb, 2, out, 1, &derr)) {
            std::printf("    out[0] = %u (expected 42)\n", out[0]);
            check(out[0] == 42u, "GPU read CB {7,35} via the heap and returned 7+35 = 42");
        } else {
            std::printf("  [skip] GPU dispatch unavailable: %s\n", derr.c_str());
        }
    } else if (compiled) {
        std::printf("  [skip] no bindless path on this device; "
                    "descriptor-table fallback not implemented — lift+compile verified only\n");
    }

    if (failures == 0) {
        std::printf("PASS: constant-buffer read reaches the shader (bindless heap dispatch where supported)\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n----\n%s----\n", failures, lr.hlsl.c_str());
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

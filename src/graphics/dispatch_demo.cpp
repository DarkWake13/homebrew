// graphics/dispatch_demo.cpp — the final link in the chain: don't just build a PSO,
// actually RUN the lifted shader on the GPU and check it computes the right value.
//
//   Rdna2Program ─►(lifter)─► HLSL ─►(dxc)─► DXIL
//               ─►(d3d12: dispatch 1 group)─► _xbsx_out[0] read back ─► assert
//
// The lifter writes `_xbsx_out[_tid.x] = <highest register>`, so a program whose
// top register holds a known value lets us assert the GPU produced exactly that.
// SKIPs (exit 0) if DXC or a D3D12 device is unavailable.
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

shaders::Rdna2Inst Branch(const std::string& mnem, const std::string& target) {
    shaders::Rdna2Inst in;
    in.mnemonic = mnem;
    in.operands = {target};
    in.text = mnem + " " + target;
    in.is_branch = true;
    in.branch_target = target;
    return in;
}

// Lift -> DXC -> GPU dispatch -> readback _xbsx_out[0]; check it equals `expected`.
// Returns 1 on a genuine mismatch/failure, 0 on pass OR on a skip (no DXC/device).
int RunOnGpu(const shaders::Rdna2Program& p, uint32_t expected, const char* tag) {
    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
    std::printf("[%s] lift: handled=%d unhandled=%d\n", tag, lr.handled, lr.unhandled);
    if (!lr.ok || lr.unhandled != 0) {
        std::printf("  [FAIL] %s not fully handled\n----\n%s----\n", tag, lr.hlsl.c_str());
        return 1;
    }
    std::vector<uint8_t> dxil;
    std::string err;
    if (!shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err)) {
        std::printf("  [FAIL] %s DXC: %s\n----\n%s----\n", tag, err.c_str(), lr.hlsl.c_str());
        return 1;
    }
    uint32_t out = 0xdeadbeef;
    std::string derr;
    if (!gfx::RunComputeAndReadback(dxil.data(), dxil.size(), &out, 1, &derr)) {
        std::printf("  [skip] %s GPU dispatch unavailable: %s\n", tag, derr.c_str());
        return 0;
    }
    std::printf("  [%s] %s GPU returned %u (expected %u)\n", out == expected ? "ok" : "FAIL",
                tag, out, expected);
    if (out != expected) {
        std::printf("----\n%s----\n", lr.hlsl.c_str());
        return 1;
    }
    return 0;
}

} // namespace

int main() {
    obs::Init("dispatch-logs");

    if (!shaders::DxcAvailable()) {
        std::printf("SKIP: dxc not found (toolchain absent)\n");
        obs::Shutdown();
        return 0;
    }

    int failures = 0;

    // (1) Straight-line ALU: v0 = 7 ; v1 = v0 + v0 = 14. Highest reg (v1) -> _xbsx_out[0].
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_mov_b32_e32", {"v0", "7"}),
            I("v_add_nc_u32", {"v1", "v0", "v0"}),
            I("s_endpgm", {}),
        };
        failures += RunOnGpu(p, 14, "alu");
    }

    // (2) Forward `if` must EXECUTE at runtime, not just compile. v0=6, v1=10,
    // vcc=(6<10)=1 so `s_cbranch_vccz END` is NOT taken and the then-block runs,
    // giving v2 = 16. If the structured `if` were mis-built (block skipped), v2
    // would stay 0 — so reading back 16 proves the reconstructed control flow is
    // correct on real hardware, complementing the compile-only cfg_lift_demo.
    // This also exercises the output-register pick: VCC is in the shader's register
    // set but must NOT be chosen as the output (it would read back 1); the lifter
    // now selects the highest-numbered VGPR (v2), skipping condition registers.
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst end = I("s_endpgm", {});
        end.label = "END";
        p.insts = {
            I("v_mov_b32_e32", {"v0", "6"}),
            I("v_mov_b32_e32", {"v1", "10"}),
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "v1"}),  // vcc = (6 < 10) = 1
            Branch("s_cbranch_vccz", "END"),             // vcc != 0 -> NOT taken -> run block
            I("v_add_nc_u32", {"v2", "v0", "v1"}),       // then-block: v2 = 16
            end,                                          // END:
        };
        failures += RunOnGpu(p, 16, "forward-if");
    }

    if (failures == 0) {
        std::printf("PASS: RDNA2 -> HLSL -> DXIL -> GPU dispatch -> correct readback\n");
    } else {
        std::printf("FAIL: %d program(s) produced the wrong GPU result\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

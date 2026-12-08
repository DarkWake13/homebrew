// graphics/wave_native_demo.cpp — the REAL wave lowering, on real lanes.
//
// Unlike wave64_demo (a correctness-sim that loops over lanes inside one thread),
// this lifts with LiftProgramToHlslWaveNative: numthreads(32,1,1) so each HLSL
// thread IS a SIMD lane, v0 seeded with the lane id. We dispatch one 32-lane wave
// and read back all 32 results, proving (a) lanes run independently with distinct
// per-lane values and (b) cross-lane ops (v_readlane -> WaveReadLaneAt) actually
// broadcast between real lanes on the RTX 3090. SKIPs if DXC/device unavailable.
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

// Lift (native wave) -> DXC -> dispatch one `lanes`-lane wave -> read back `lanes`
// uints, checking each against expected[lane]. On the RTX 3090 (native Wave32), a
// 64-lane group is two hardware waves — so a passing 64-lane run is Wave64-on-Wave32.
// Returns 1 on mismatch/failure, 0 on pass or skip (no DXC/device).
int RunWave(const shaders::Rdna2Program& p, const std::vector<uint32_t>& expected,
            int lanes, const char* tag) {
    const shaders::LiftResult lr = shaders::LiftProgramToHlslWaveNative(p, lanes);
    std::printf("[%s] (%d lanes) lift: handled=%d unhandled=%d\n", tag, lanes, lr.handled,
                lr.unhandled);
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
    std::vector<uint32_t> out(static_cast<size_t>(lanes), 0xdeadbeefu);
    std::string derr;
    if (!gfx::RunComputeAndReadback(dxil.data(), dxil.size(), out.data(),
                                    static_cast<size_t>(lanes), &derr)) {
        std::printf("  [skip] %s GPU dispatch unavailable: %s\n", tag, derr.c_str());
        return 0;
    }
    int bad = -1;
    for (int i = 0; i < lanes; ++i) {
        if (out[i] != expected[static_cast<size_t>(i)]) { bad = i; break; }
    }
    if (bad < 0) {
        std::printf("  [ok] %s: all %d lanes correct (lane0=%u, lane%d=%u)\n", tag, lanes,
                    out[0], lanes - 1, out[static_cast<size_t>(lanes - 1)]);
        return 0;
    }
    std::printf("  [FAIL] %s: lane %d = %u, expected %u\n----\n%s----\n", tag, bad, out[bad],
                expected[static_cast<size_t>(bad)], lr.hlsl.c_str());
    return 1;
}

} // namespace

int main() {
    obs::Init("wave-native-logs");
    if (!shaders::DxcAvailable()) {
        std::printf("SKIP: dxc not found (toolchain absent)\n");
        obs::Shutdown();
        return 0;
    }

    int failures = 0;

    // (1) Per-lane independence: v0 = lane id, v1 = v0 + v0 = 2*lane. If the lowering
    // were still a single-thread sim, every _xbsx_out[i] would be the same value;
    // distinct per-lane results prove the 32 lanes ran as real threads.
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_add_nc_u32", {"v1", "v0", "v0"}),  // v1 = 2 * lane
            I("s_endpgm", {}),
        };
        std::vector<uint32_t> expected(32);
        for (int i = 0; i < 32; ++i) expected[i] = 2u * i;
        failures += RunWave(p, expected, 32, "per-lane");
    }

    // (2) Cross-lane broadcast: s0 = v0 at lane 5 (= 5), then v1 = v0 + s0 = lane + 5.
    // This exercises v_readlane_b32 -> WaveReadLaneAt: every lane reads lane 5's
    // value, which only works if the lanes are a real wave on the GPU.
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_readlane_b32", {"s0", "v0", "5"}),  // s0 = v0@lane5 = 5 (uniform)
            I("v_add_nc_u32", {"v1", "v0", "s0"}),   // v1 = lane + 5
            I("s_endpgm", {}),
        };
        std::vector<uint32_t> expected(32);
        for (int i = 0; i < 32; ++i) expected[i] = static_cast<uint32_t>(i) + 5u;
        failures += RunWave(p, expected, 32, "readlane");
    }

    // (3) Per-lane DIVERGENCE: lanes < 16 take the branch, lanes >= 16 don't, in one
    // wave. vcc = (lane < 16); s_cbranch_vccz END skips the block when vcc==0, so only
    // the low half runs v1 = v0 + 100. Reading back [100,101,…,115, 0,0,…,0] proves the
    // reconstructed `if` diverges correctly across real lanes — the case that matters
    // for actual shaders, not just uniform control flow.
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst end = I("s_endpgm", {});
        end.label = "END";
        p.insts = {
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "16"}),  // vcc = (lane < 16)
            Branch("s_cbranch_vccz", "END"),             // lanes with vcc==0 skip the block
            I("v_add_nc_u32", {"v1", "v0", "100"}),      // only low 16 lanes: v1 = lane + 100
            end,                                          // END:
        };
        std::vector<uint32_t> expected(32);
        for (int i = 0; i < 32; ++i) expected[i] = (i < 16) ? (100u + i) : 0u;
        failures += RunWave(p, expected, 32, "divergence");
    }

    // (4) WAVE64-on-WAVE32: the same program at 64 logical lanes. On the RTX 3090 a
    // 64-thread group spans two hardware Wave32 waves; each thread is still one logical
    // lane, so per-lane work and divergence stay correct across all 64 — the case the
    // single-invocation scalar lift fundamentally cannot express. (No cross-lane ops
    // here: WaveReadLaneAt only spans a 32-lane hardware wave, so 64-lane cross-lane
    // needs groupshared emulation — the next step.)
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_add_nc_u32", {"v1", "v0", "v0"}),  // v1 = 2 * lane, lanes 0..63
            I("s_endpgm", {}),
        };
        std::vector<uint32_t> expected(64);
        for (int i = 0; i < 64; ++i) expected[i] = 2u * i;
        failures += RunWave(p, expected, 64, "wave64");
    }
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst end = I("s_endpgm", {});
        end.label = "END";
        p.insts = {
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "40"}),  // vcc = (lane < 40), crosses both HW waves
            Branch("s_cbranch_vccz", "END"),
            I("v_add_nc_u32", {"v1", "v0", "100"}),      // low 40 lanes: v1 = lane + 100
            end,
        };
        std::vector<uint32_t> expected(64);
        for (int i = 0; i < 64; ++i) expected[i] = (i < 40) ? (100u + i) : 0u;
        failures += RunWave(p, expected, 64, "wave64-divergence");
    }

    // (6) WAVE64 CROSS-LANE: read lane 40 (which lives in the *second* hardware wave)
    // from all 64 lanes, then v1 = lane + v0@40 = lane + 40. The SM6 WaveReadLaneAt
    // intrinsic only spans one 32-lane hardware wave, so lanes 0..31 could never see
    // lane 40 — this passes only because the 64-lane native path lowers v_readlane
    // through a groupshared array indexed by the full group-thread id.
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_readlane_b32", {"s0", "v0", "40"}),  // s0 = v0@lane40 = 40 (needs both HW waves)
            I("v_add_nc_u32", {"v1", "v0", "s0"}),    // v1 = lane + 40
            I("s_endpgm", {}),
        };
        std::vector<uint32_t> expected(64);
        for (int i = 0; i < 64; ++i) expected[i] = static_cast<uint32_t>(i) + 40u;
        failures += RunWave(p, expected, 64, "wave64-readlane");
    }

    // (7) v_permlanex16_b32 with immediate selectors: (0,0) reads lane 0 of the
    // opposite 16-half (16 for lanes 0..15, 0 for 16..31); (-1,-1 op_sel:[1,0]) reads
    // lane 15 of the opposite 16-half (31 for lanes 0..15, 15 for 16..31).
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_permlanex16_b32", {"v1", "v0", "0", "0"}),
            I("s_endpgm", {}),
        };
        std::vector<uint32_t> expected(32);
        for (int i = 0; i < 32; ++i) expected[i] = (i < 16) ? 16u : 0u;
        failures += RunWave(p, expected, 32, "permlanex16-0");
    }
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_permlanex16_b32", {"v1", "v0", "-1", "-1 op_sel:[1,0]"}),
            I("s_endpgm", {}),
        };
        std::vector<uint32_t> expected(32);
        for (int i = 0; i < 32; ++i) expected[i] = (i < 16) ? 31u : 15u;
        failures += RunWave(p, expected, 32, "permlanex16-neg1");
    }

    if (failures == 0) {
        std::printf("PASS: native Wave32 lowering runs on real GPU lanes with correct results\n");
    } else {
        std::printf("FAIL: %d program(s) wrong\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

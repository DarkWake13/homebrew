// shaders/wave64_demo.cpp — exercise the wave-aware lift (v1). Builds a small
// RDNA2 program that uses per-lane VALU, an SGPR broadcast, a compare->VCC mask,
// a cndmask select, and a wave-wide v_readfirstlane, then lifts it with the
// explicit N-lane model and (if DXC is present) compiles the HLSL to DXIL. Runs
// both Wave64 and Wave32 to prove the lane count is a parameter, not baked in.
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
    for (size_t i = 0; i < in.operands.size(); ++i) {
        in.text += (i ? ", " : " ") + in.operands[i];
    }
    return in;
}

bool RunWave(int lanes, const shaders::Rdna2Program& prog, size_t want) {
    const shaders::LiftResult lr = shaders::LiftProgramToHlslWave(prog, lanes);
    std::printf("wave%d: handled=%d unhandled=%d\n", lanes, lr.handled, lr.unhandled);

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };
    check(lr.ok, "lift succeeded");
    check(lr.unhandled == 0, "every instruction handled");
    check(static_cast<size_t>(lr.handled) == want, "handled count matches program");

    if (shaders::DxcAvailable()) {
        std::vector<uint8_t> dxil;
        std::string err;
        const bool ok = shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
        char msg[160];
        std::snprintf(msg, sizeof(msg), "HLSL compiles to DXIL (%zu bytes)%s%s", dxil.size(),
                      ok ? "" : " — ", ok ? "" : err.c_str());
        check(ok, msg);
        if (!ok) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    } else {
        std::printf("  [skip] DXC not found — HLSL generated but not compiled\n");
    }
    return failures == 0;
}

} // namespace

int main() {
    obs::Init("wave64-logs");

    shaders::Rdna2Program prog;
    prog.insts = {
        I("s_mov_b32", {"s0", "7"}),               // scalar (uniform) move
        I("v_mov_b32_e32", {"v0", "v1"}),          // per-lane move
        I("v_add_nc_u32", {"v2", "v0", "s0"}),     // per-lane add with SGPR broadcast
        I("v_mul_f32_e32", {"v3", "v0", "v2"}),    // per-lane float op
        I("v_cmp_lt_u32_e32", {"vcc", "v0", "v2"}), // compare -> per-lane VCC mask
        I("v_cndmask_b32", {"v4", "v0", "v2", "vcc"}), // select by VCC
        I("v_readfirstlane_b32", {"s1", "v4"}),    // wave-wide: first active lane
        I("v_cmpx_lt_u32_e32", {"v0", "v2"}),      // narrow EXEC -> lane divergence
        I("v_add_nc_u32", {"v5", "v0", "v2"}),     // runs only on the narrowed lanes
        I("s_mov_b32", {"exec_lo", "-1"}),         // restore all lanes (EXEC = all on)
        I("v_readlane_b32", {"s2", "v2", "0"}),    // read lane 0 of v2 -> s2
        I("v_writelane_b32", {"v6", "s2", "3"}),   // write s2 -> lane 3 of v6
        // per-lane ALU parity with the scalar path: min/max, float unary, fma, converts
        I("v_min_u32_e32", {"v12", "v0", "v2"}),   // per-lane unsigned min
        I("v_max_i32_e32", {"v13", "v0", "v2"}),   // per-lane signed max
        I("v_rsq_f32_e32", {"v14", "v3"}),         // per-lane float intrinsic
        I("v_fma_f32", {"v15", "v0", "v2", "v3"}), // per-lane fused multiply-add
        I("v_cvt_f32_u32_e32", {"v16", "v0"}),     // per-lane uint->float
        I("v_cvt_u32_f32_e32", {"v17", "v16"}),    // per-lane float->uint
        I("v_not_b32_e32", {"v18", "v0"}),         // per-lane bitwise not
        // per-lane shifts, 3-input combines, 3-input min/max/median + scalar shift
        I("v_lshlrev_b32_e32", {"v19", "v0", "v2"}), // v19[L] = v2[L] << (v0[L] & 31)
        I("v_or3_b32", {"v20", "v0", "v2", "v3"}),   // per-lane 3-input OR
        I("v_med3_u32", {"v21", "v0", "v2", "v3"}),  // per-lane unsigned median-of-3
        I("v_min3_f32", {"v22", "v3", "v14", "v15"}),// per-lane float min-of-3
        I("s_lshl_b32", {"s3", "s0", "s2"}),         // scalar (uniform) shift
        // per-lane memory: each active lane loads/stores from its OWN address
        I("global_load_dword", {"v7", "v[8:9]", "off"}),          // vD[L] = mem.Load(vA[L])
        I("global_store_dword", {"v[8:9]", "v7", "off offset:4"}), // mem.Store(vA[L]+4, v7[L])
        // per-lane multi-dword memory: each active lane loads/stores a uint2/uint4
        I("global_load_dwordx2", {"v[24:25]", "v[8:9]", "off"}),   // v24..25[L] = mem.Load2(vA[L])
        I("global_load_dwordx4", {"v[26:29]", "v[8:9]", "off offset:16"}), // v26..29[L] = Load4(vA[L]+16)
        I("global_store_dwordx2", {"v[8:9]", "v[24:25]", "off"}),  // mem.Store2(vA[L], v24..25[L])
        I("global_store_dwordx4", {"v[8:9]", "v[26:29]", "off offset:16"}), // Store4(vA[L]+16, v26..29[L])
        I("ds_write_b32", {"v10", "v7"}),                          // lds[vA[L]>>2] = v7[L]
        I("ds_read_b32", {"v11", "v10 offset:8"}),                 // v11[L] = lds[(vA[L]+8)>>2]
        // per-lane multi-dword LDS: each active lane reads/writes a 64/128-bit group
        I("ds_write_b64", {"v10", "v[24:25]"}),                    // lds[idx..idx+1] = v24..25[L]
        I("ds_read_b64", {"v[30:31]", "v10"}),                     // v30..31[L] = lds[idx..idx+1]
        I("ds_write_b128", {"v10", "v[26:29]"}),                   // lds[idx..idx+3] = v26..29[L]
        I("ds_read_b128", {"v[32:35]", "v10"}),                    // v32..35[L] = lds[idx..idx+3]
        // per-lane atomics: each active lane runs its own Interlocked* on its own addr
        I("ds_add_u32", {"v10", "v7"}),                            // lds atomic add (no return)
        I("ds_add_rtn_u32", {"v36", "v10", "v7"}),                 // lds atomic add, v36[L] = old
        I("global_atomic_add", {"v[8:9]", "v7", "off"}),           // global atomic add (no return)
        I("global_atomic_umax", {"v37", "v[8:9]", "v7", "off glc"}), // global atomic max, v37[L]=old
        // per-lane MUBUF: vaddr is per-lane, srsrc(s[0:3]) is the buffer base
        I("buffer_load_dword", {"v38", "v0", "s[0:3]", "s4 offset:4"}),   // v38[L]=buf[v0[L]+s4+4]
        I("buffer_store_dword", {"v38", "v0", "s[0:3]", "s4"}),           // buf[v0[L]+s4]=v38[L]
        I("buffer_load_dwordx4", {"v[40:43]", "v0", "s[0:3]", "s4"}),     // v40..43[L]=Load4(...)
        I("buffer_store_dwordx2", {"v[40:41]", "v0", "s[0:3]", "s4 offset:8"}), // Store2(...)
        // EXEC-mask idioms + cross-lane DPP / permlanex16 (09-wave-exec-model item 6)
        I("s_or_saveexec_b64", {"s[12:13]", "-1"}),
        I("v_cndmask_b32_e64", {"v44", "0", "v0", "s12"}),
        I("v_add_nc_u32_dpp", {"v44", "v44", "v44 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf fi:1"}),
        I("v_add_nc_u32_dpp", {"v44", "v44", "v44 row_shr:1 row_mask:0xf bank_mask:0xf fi:1"}),
        I("s_bitreplicate_b64_b32", {"exec", "0xff00ff00"}),
        I("v_permlanex16_b32", {"v45", "v44", "-1", "-1 op_sel:[1,0]"}),
        I("s_bfm_b64", {"exec", "32", "32"}),
        I("s_bcnt1_i32_b64", {"s14", "exec"}),
        I("s_andn2_b64", {"exec", "-1", "exec"}),
        I("s_mov_b64", {"exec", "s[12:13]"}),
        I("v_rndne_f32_e32", {"v46", "v14"}),
        I("v_ldexp_f32", {"v47", "v46", "3"}),
        I("s_endpgm", {}),
    };
    const size_t want = prog.insts.size();

    std::printf("wave-aware lift of a %zu-instruction program:\n", want);
    const bool w64 = RunWave(64, prog, want);
    const bool w32 = RunWave(32, prog, want);

    if (w64 && w32) {
        std::printf("PASS: wave64 + wave32 explicit-lane lift compiles\n");
        obs::Shutdown();
        return 0;
    }
    std::printf("FAIL: wave-aware lift failed\n");
    obs::Shutdown();
    return 1;
}

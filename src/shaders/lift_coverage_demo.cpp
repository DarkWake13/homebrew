// shaders/lift_coverage_demo.cpp — exercise the lifter's expanded opcode coverage
// without needing llvm-mc: build an Rdna2Program directly from mnemonics/operands,
// lift it, assert every instruction was handled, and (if DXC is present) compile
// the generated HLSL to DXIL to prove it's valid. Covers the opcode families
// added beyond the first slice: min/max, float unary intrinsics, FMA, bitwise
// not, bitreverse, int<->float converts, high multiply, bitfield extract/insert
// and funnel shift, plus _e64 suffix normalization.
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

} // namespace

int main() {
    obs::Init("liftcov-logs");

    shaders::Rdna2Program prog;
    prog.insts = {
        // min/max (unsigned + signed)
        I("v_min_u32_e32", {"v0", "v1", "v2"}),
        I("v_max_u32_e32", {"v3", "v0", "v1"}),
        I("v_min_i32_e32", {"v4", "v1", "v2"}),
        I("v_max_i32_e32", {"v5", "v3", "v4"}),
        // float unary intrinsics
        I("v_rcp_f32_e32", {"v6", "v0"}),
        I("v_sqrt_f32_e32", {"v7", "v6"}),
        I("v_rsq_f32_e32", {"v8", "v7"}),
        I("v_floor_f32_e32", {"v9", "v8"}),
        I("v_fract_f32_e32", {"v10", "v9"}),
        I("v_exp_f32_e32", {"v11", "v10"}),
        I("v_log_f32_e32", {"v12", "v11"}),
        // fused multiply-add (4 operands)
        I("v_fma_f32", {"v13", "v0", "v1", "v2"}),
        I("v_mad_f32", {"v14", "v6", "v7", "v8"}),
        // bitwise / bit ops
        I("v_not_b32_e32", {"v15", "v0"}),
        I("v_bfrev_b32_e32", {"v16", "v1"}),
        // int <-> float converts
        I("v_cvt_f32_u32_e32", {"v17", "v0"}),
        I("v_cvt_u32_f32_e32", {"v18", "v17"}),
        I("v_cvt_f32_i32_e32", {"v19", "v4"}),
        I("v_cvt_i32_f32_e32", {"v20", "v19"}),
        // bit-scan / popcount (single-operand integer intrinsics)
        I("v_ffbh_u32_e32", {"v21", "v0"}),
        I("v_ffbl_b32_e32", {"v22", "v1"}),
        I("s_bcnt1_i32_b32", {"v23", "v2"}),
        // 3-input min/max/median across all three domains
        I("v_max3_u32", {"v24", "v0", "v1", "v2"}),
        I("v_min3_i32", {"v25", "v4", "v5", "v0"}),
        I("v_med3_f32", {"v26", "v6", "v7", "v8"}),
        // plain scalar shifts (non-rev) + arithmetic shift
        I("s_lshl_b32", {"v27", "v0", "v1"}),
        I("s_lshr_b32", {"v28", "v1", "v2"}),
        I("s_ashr_i32", {"v29", "v4", "v1"}),
        // 3-input integer combine ops
        I("v_or3_b32", {"v30", "v0", "v1", "v2"}),
        I("v_xor3_b32", {"v31", "v0", "v1", "v2"}),
        I("v_and_or_b32", {"v32", "v0", "v1", "v2"}),
        I("v_lshl_or_b32", {"v33", "v0", "v1", "v2"}),
        I("v_add3_u32", {"v34", "v0", "v1", "v2"}),
        I("v_lshl_add_u32", {"v35", "v0", "v1", "v2"}),
        // compare + select (predication): v_cmp writes a condition, v_cndmask reads it
        I("v_cmp_lt_u32_e32", {"vcc", "v0", "v1"}),
        I("v_cndmask_b32", {"v36", "v0", "v1", "vcc"}),
        I("v_cmp_ge_i32_e32", {"vcc", "v4", "v5"}),
        I("v_cmp_eq_f32_e32", {"vcc", "v6", "v7"}),
        I("v_cmp_gt_u32_e64", {"s0", "v0", "v1"}),  // e64 form writes an SGPR
        I("v_cndmask_b32", {"v37", "v2", "v3", "s0"}),
        // _e64 suffix normalization should still match the base table
        I("v_add_f32_e64", {"v38", "v0", "v1"}),
        // high multiply (unsigned + signed), via 64-bit intermediate
        I("v_mul_hi_u32", {"v39", "v0", "v1"}),
        I("v_mul_hi_i32", {"v40", "v4", "v5"}),
        // bitfield extract / insert + funnel shift
        I("v_bfe_u32", {"v41", "v0", "v1", "v2"}),
        I("v_bfi_b32", {"v42", "v0", "v1", "v2"}),
        I("v_alignbit_b32", {"v43", "v0", "v1", "v2"}),
        // constant-buffer reads (bound uniforms) -> read-only ByteAddressBuffer @t0
        I("s_buffer_load_dword", {"s4", "s[8:11]", "0x10"}),   // s4 = cb[0x10]
        I("s_buffer_load_dwordx2", {"s[12:13]", "s[8:11]", "0x20"}),
        I("s_buffer_load_dwordx4", {"s[16:19]", "s[8:11]", "s5"}),  // dynamic byte offset
        // real-ISA scalar closes: float-literal mov, 64-bit imm mov, sub-with-borrow,
        // and SDWA cndmask predication
        I("v_mov_b32_e32", {"v44", "1.0"}),
        I("s_mov_b64", {"s[20:21]", "0x18f00000"}),
        I("v_sub_co_u32", {"v45", "vcc_lo", "31", "v21"}),
        I("v_cndmask_b32_sdwa", {"v46", "v44", "v45", "vcc_lo dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:DWORD src1_sel:BYTE_0"}),
        I("v_rndne_f32_e32", {"v47", "v44"}),
        I("v_ldexp_f32", {"v48", "v47", "3"}),
        I("s_endpgm", {}),
    };
    const size_t n = prog.insts.size();

    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog);
    std::printf("lifted %zu instructions: handled=%d unhandled=%d\n",
                n, lr.handled, lr.unhandled);

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    check(lr.ok, "lift succeeded");
    check(lr.unhandled == 0, "every instruction was handled (no UNHANDLED)");
    check(static_cast<size_t>(lr.handled) == n, "handled count equals instruction count");

    if (lr.unhandled != 0) {
        std::printf("    unhandled mnemonics:");
        for (const auto& u : lr.unhandled_mnemonics) std::printf(" %s", u.c_str());
        std::printf("\n");
    }

    // The real correctness gate: the generated HLSL must actually compile.
    if (shaders::DxcAvailable()) {
        std::vector<uint8_t> dxil;
        std::string err;
        const bool compiled =
            shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
        char msg[160];
        std::snprintf(msg, sizeof(msg), "generated HLSL compiles to DXIL (%zu bytes)%s%s",
                      dxil.size(), compiled ? "" : " — ", compiled ? "" : err.c_str());
        check(compiled, msg);
    } else {
        std::printf("  [skip] DXC not found — HLSL generated but not compiled\n");
    }

    if (failures == 0) {
        std::printf("PASS: expanded opcode coverage lifts and compiles\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
        std::printf("---- generated HLSL ----\n%s------------------------\n", lr.hlsl.c_str());
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

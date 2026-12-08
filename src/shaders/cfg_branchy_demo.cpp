// shaders/cfg_branchy_demo.cpp — the full real-ISA control-flow chain, end to end
// from machine bytes. Earlier demos proved the pieces: cfg_capture (decoder records
// labels), cfg_lift (structurizer rebuilds if/loop from labels), cfg_resolve (numeric
// SIMM16 targets -> synthetic labels via recovered widths). This wires them together
// through DisassembleToProgramWithCfg: assemble asm to a gfx1030 byte stream,
// disassemble it (llvm-mc prints bare numeric branch distances), auto-resolve those
// into labels, and lift — proving a branching shader goes bytes -> structured HLSL
// with no hand-authored label metadata.
//
// The branch operands below are written as NUMERIC dword distances (SIMM16 relative
// to the next instruction), which is exactly llvm-mc's own disassembly format. We use
// numeric (not symbolic label) operands on purpose: --show-encoding emits a fixup
// placeholder — not literal bytes — for a branch to a symbolic label, which would
// corrupt a byte stream built by concatenating encodings. A numeric operand has no
// fixup, so AssembleProgramGfx1030 yields the true machine bytes.
//
// Needs llvm-mc (assemble + width recovery). Skips cleanly if it is absent.
#include "shaders/rdna2_decoder.h"
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

bool Has(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

bool CompilesIfAvailable(const std::string& hlsl, const char* tag) {
    if (!shaders::DxcAvailable()) {
        std::printf("  [skip] DXC not found — %s HLSL generated but not compiled\n", tag);
        return true;
    }
    std::vector<uint8_t> dxil;
    std::string err;
    const bool ok = shaders::CompileHlslToDxilViaDxc(hlsl, "main", "cs_6_6", &dxil, &err);
    std::printf("  [%s] %s HLSL compiles to DXIL (%zu bytes)%s%s\n", ok ? "ok" : "FAIL", tag,
                dxil.size(), ok ? "" : " — ", ok ? "" : err.c_str());
    return ok;
}

} // namespace

int main() {
    obs::Init("cfgbranchy-logs");
    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    if (!shaders::LlvmMcAvailable()) {
        std::printf("  [skip] llvm-mc not found — bytes<->ISA control-flow chain not exercised\n");
        std::printf("PASS: nothing to do without llvm-mc\n");
        obs::Shutdown();
        return 0;
    }

    // Lower asm -> bytes -> program (numeric targets, then auto-resolved) -> HLSL.
    auto roundtrip = [&](const char* tag, const std::string& asm_text) -> shaders::LiftResult {
        std::vector<uint8_t> bytes;
        std::string err;
        if (!shaders::AssembleProgramGfx1030(asm_text, &bytes, &err)) {
            std::printf("  [FAIL] %s assemble: %s\n", tag, err.c_str());
            ++failures;
            return {};
        }
        shaders::Rdna2Program prog;
        int unresolved = -2;
        if (!shaders::DisassembleToProgramWithCfg(bytes, &prog, &err, &unresolved)) {
            std::printf("  [FAIL] %s disassemble+cfg: %s\n", tag, err.c_str());
            ++failures;
            return {};
        }
        std::printf("%s: %zu bytes, %zu insts, unresolved=%d\n", tag, bytes.size(),
                    prog.insts.size(), unresolved);
        check(unresolved == 0, (std::string(tag) + ": every branch target resolved").c_str());
        // Confirm no branch_target is still a bare number (all became labels).
        bool all_labeled = true;
        for (const auto& in : prog.insts) {
            if (in.is_branch && !in.branch_target.empty() &&
                in.branch_target.find_first_not_of("0123456789") == std::string::npos) {
                all_labeled = false;
            }
        }
        check(all_labeled, (std::string(tag) + ": no numeric branch target survives").c_str());
        return shaders::LiftProgramToHlsl(prog);
    };

    // --- forward scalar skip -> structured if ---
    {
        // s_cbranch_scc0 1: skip the next 1 dword (the v_add) -> lands on v_mov.
        const std::string asm_text =
            "\ts_cmp_lt_u32 s0, s1\n"
            "\ts_cbranch_scc0 1\n"
            "\tv_add_nc_u32 v1, v0, v0\n"
            "\tv_mov_b32_e32 v2, v0\n"
            "\ts_endpgm\n";
        const shaders::LiftResult lr = roundtrip("if", asm_text);
        check(lr.ok, "if: lift ok");
        check(Has(lr.hlsl, "if (scc != 0u) {"), "if: forward s_cbranch_scc0 -> if (scc != 0u)");
        if (!CompilesIfAvailable(lr.hlsl, "if")) ++failures;
        if (!lr.ok || !Has(lr.hlsl, "if (scc != 0u) {"))
            std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- backward scalar edge -> do/while loop ---
    {
        // s_cbranch_scc1 65533 (= -3 dwords): back-edge to the v_add loop head.
        const std::string asm_text =
            "\tv_add_nc_u32 v0, v0, v1\n"
            "\ts_cmp_lt_u32 s0, s1\n"
            "\ts_cbranch_scc1 65533\n"
            "\tv_mov_b32_e32 v2, v0\n"
            "\ts_endpgm\n";
        const shaders::LiftResult lr = roundtrip("loop", asm_text);
        check(lr.ok, "loop: lift ok");
        check(Has(lr.hlsl, "[loop] do {"), "loop: backward edge -> [loop] do {");
        check(Has(lr.hlsl, "} while (scc != 0u);"), "loop: back-edge -> } while (scc != 0u)");
        if (!CompilesIfAvailable(lr.hlsl, "loop")) ++failures;
        if (!lr.ok || !Has(lr.hlsl, "} while (scc != 0u);"))
            std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    if (failures == 0) {
        std::printf("PASS: branching shader lifts bytes -> structured HLSL end to end\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

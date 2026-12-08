// shaders/cfg_lift_demo.cpp — first slice of structurization: a forward
// s_cbranch_vcc{z,nz} that skips a block is rebuilt as a structured `if` in the
// lifted HLSL. Builds programs with the control-flow fields set (as the decoder
// now fills them — see cfg_capture_demo), lifts them, and checks the generated
// HLSL has the guarded block and compiles to DXIL.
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

// A conditional branch with its control-flow fields set (as the decoder fills them).
shaders::Rdna2Inst Branch(const std::string& mnem, const std::string& target) {
    shaders::Rdna2Inst in;
    in.mnemonic = mnem;
    in.operands = {target};
    in.text = mnem + " " + target;
    in.is_branch = true;
    in.branch_target = target;
    return in;
}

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
    obs::Init("cfglift-logs");
    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    // --- vccz skip: block runs when vcc != 0 ---
    // v_cmp sets vcc; s_cbranch_vccz END skips the add; END lands on the mov.
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst mov = I("v_mov_b32_e32", {"v3", "v2"});
        mov.label = "END";
        p.insts = {
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "v1"}),
            Branch("s_cbranch_vccz", "END"),
            I("v_add_nc_u32", {"v2", "v0", "v1"}),  // then-block
            mov,                                     // END:
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("vccz program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "vccz program fully handled");
        check(Has(lr.hlsl, "if (vcc != 0u) {"), "forward vccz skip -> if (vcc != 0u)");
        check(Has(lr.hlsl, "v2 = v0 + v1"), "then-block body is inside the lift");
        check(Has(lr.hlsl, "    }\n"), "if region is closed at the target label");
        if (!CompilesIfAvailable(lr.hlsl, "vccz")) ++failures;
        if (lr.unhandled) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- vccnz skip: guard is the negation (block runs when vcc == 0) ---
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst after = I("v_mov_b32_e32", {"v3", "v2"});
        after.label = "SKIP";
        p.insts = {
            I("v_cmp_eq_u32_e32", {"vcc", "v0", "v1"}),
            Branch("s_cbranch_vccnz", "SKIP"),
            I("v_mul_lo_u32", {"v2", "v0", "v1"}),
            after,
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("vccnz program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "vccnz program fully handled");
        check(Has(lr.hlsl, "if (vcc == 0u) {"), "forward vccnz skip -> if (vcc == 0u)");
        if (!CompilesIfAvailable(lr.hlsl, "vccnz")) ++failures;
    }

    // --- if/else diamond: s_cbranch_vccz ELSE / then / s_branch ENDIF / ELSE: / ENDIF: ---
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst elseBlk = I("v_mul_lo_u32", {"v2", "v0", "v1"});
        elseBlk.label = "ELSE";
        shaders::Rdna2Inst join = I("v_mov_b32_e32", {"v3", "v2"});
        join.label = "ENDIF";
        p.insts = {
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "v1"}),
            Branch("s_cbranch_vccz", "ELSE"),       // vcc==0 -> else
            I("v_add_nc_u32", {"v2", "v0", "v1"}),  // then-block
            Branch("s_branch", "ENDIF"),            // jump over else
            elseBlk,                                 // ELSE:
            join,                                    // ENDIF:
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("if/else program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "if/else program fully handled");
        check(Has(lr.hlsl, "if (vcc != 0u) {"), "diamond opens if (vcc != 0u)");
        check(Has(lr.hlsl, "} else {"), "s_branch over else arm -> } else {");
        check(Has(lr.hlsl, "v2 = v0 + v1"), "then-block body present");
        check(Has(lr.hlsl, "v2 = v0 * v1"), "else-block body present");
        if (!CompilesIfAvailable(lr.hlsl, "if/else")) ++failures;
        if (lr.unhandled) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- SCC skip: s_cmp sets SCC; s_cbranch_scc0 skips the block ---
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst after = I("v_mov_b32_e32", {"v2", "v0"});
        after.label = "END";
        p.insts = {
            I("s_cmp_lt_u32", {"s0", "s1"}),       // scc = (s0 < s1)
            Branch("s_cbranch_scc0", "END"),       // scc==0 -> skip block
            I("v_add_nc_u32", {"v1", "v0", "v0"}), // runs when scc != 0
            after,                                  // END:
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("scc program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "scc program fully handled");
        check(Has(lr.hlsl, "scc = (s0 < s1) ? 1u : 0u"), "s_cmp_lt_u32 -> scc assignment");
        check(Has(lr.hlsl, "if (scc != 0u) {"), "forward s_cbranch_scc0 -> if (scc != 0u)");
        check(Has(lr.hlsl, "uint scc = 0u;"), "scc declared");
        if (!CompilesIfAvailable(lr.hlsl, "scc")) ++failures;
        if (lr.unhandled) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- backward edge: a conditional branch to an earlier label is a do/while loop ---
    // LOOP: body ; s_cmp sets scc ; s_cbranch_scc1 LOOP (repeat while scc != 0) ; after
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst head = I("v_add_nc_u32", {"v0", "v0", "v1"});  // loop body
        head.label = "LOOP";
        shaders::Rdna2Inst after = I("v_mov_b32_e32", {"v2", "v0"});
        after.label = "AFTER";
        p.insts = {
            head,                                   // LOOP:
            I("s_cmp_lt_u32", {"s0", "s1"}),        // scc = (s0 < s1)
            Branch("s_cbranch_scc1", "LOOP"),       // repeat while scc != 0
            after,                                   // AFTER:
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("loop program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "loop program fully handled");
        check(Has(lr.hlsl, "[loop] do {"), "loop header -> [loop] do {");
        check(Has(lr.hlsl, "} while (scc != 0u);"), "backward s_cbranch_scc1 -> } while (scc != 0u)");
        check(Has(lr.hlsl, "v0 = v0 + v1"), "loop body is inside the do-block");
        check(Has(lr.hlsl, "v2 = v0"), "after-loop body present");
        if (!CompilesIfAvailable(lr.hlsl, "loop")) ++failures;
        if (lr.unhandled) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- backward edge with vcc: repeat while vcc != 0 ---
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst head = I("v_mul_lo_u32", {"v0", "v0", "v1"});
        head.label = "L2";
        shaders::Rdna2Inst after = I("v_mov_b32_e32", {"v3", "v0"});
        after.label = "DONE";
        p.insts = {
            head,
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "v1"}),
            Branch("s_cbranch_vccnz", "L2"),        // repeat while vcc != 0
            after,
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("loop(vcc) program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "loop(vcc) program fully handled");
        check(Has(lr.hlsl, "} while (vcc != 0u);"), "backward s_cbranch_vccnz -> } while (vcc != 0u)");
        if (!CompilesIfAvailable(lr.hlsl, "loop(vcc)")) ++failures;
        if (lr.unhandled) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- EXEC-mask if: v_cmpx sets EXEC; s_cbranch_execz skips the block ---
    // v_cmpx_lt_u32 v0, v1 ; s_cbranch_execz END ; block ; END:
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst after = I("v_mov_b32_e32", {"v2", "v0"});
        after.label = "END";
        p.insts = {
            I("v_cmpx_lt_u32_e32", {"v0", "v1"}),  // exec = (v0 < v1)
            Branch("s_cbranch_execz", "END"),       // exec==0 -> skip block
            I("v_add_nc_u32", {"v1", "v0", "v0"}),  // runs when exec != 0
            after,                                   // END:
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("exec program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "exec program fully handled");
        check(Has(lr.hlsl, "exec = ((exec != 0u) && (v0 < v1))"), "v_cmpx_lt_u32 -> exec assignment");
        check(Has(lr.hlsl, "if (exec != 0u) {"), "forward s_cbranch_execz -> if (exec != 0u)");
        check(Has(lr.hlsl, "uint exec = 1u;"), "exec declared, lane starts active");
        if (!CompilesIfAvailable(lr.hlsl, "exec")) ++failures;
        if (lr.unhandled) std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    // --- nested: a forward `if` inside a backward-edge loop ---
    // LOOP: body ; cmp->vcc ; s_cbranch_vccz SKIP (if) ; then ; SKIP: cmp->scc ;
    //       s_cbranch_scc1 LOOP (repeat) ; AFTER:
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst head = I("v_add_nc_u32", {"v0", "v0", "v1"});
        head.label = "LOOP";
        shaders::Rdna2Inst skip = I("s_cmp_lt_u32", {"s0", "s1"});  // SKIP: (closes the if)
        skip.label = "SKIP";
        shaders::Rdna2Inst after = I("v_mov_b32_e32", {"v2", "v0"});
        after.label = "AFTER";
        p.insts = {
            head,                                   // LOOP:
            I("v_cmp_lt_u32_e32", {"vcc", "v0", "v1"}),
            Branch("s_cbranch_vccz", "SKIP"),       // if (vcc != 0) { ... }
            I("v_mul_lo_u32", {"v3", "v0", "v1"}),  // then-block (inside loop)
            skip,                                    // SKIP: -> closes the if, sets scc
            Branch("s_cbranch_scc1", "LOOP"),       // repeat while scc != 0
            after,                                   // AFTER:
            I("s_endpgm", {}),
        };
        const shaders::LiftResult lr = shaders::LiftProgramToHlsl(p);
        std::printf("nested program: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
        check(lr.ok && lr.unhandled == 0, "nested if-in-loop fully handled");
        // The `if` must open and close INSIDE the do-block, before the while.
        const size_t doPos    = lr.hlsl.find("[loop] do {");
        const size_t ifPos    = lr.hlsl.find("if (vcc != 0u) {");
        const size_t whilePos = lr.hlsl.find("} while (scc != 0u);");
        check(doPos != std::string::npos && ifPos != std::string::npos &&
              whilePos != std::string::npos && doPos < ifPos && ifPos < whilePos,
              "if-region nests strictly inside the loop body");
        check(Has(lr.hlsl, "v3 = v0 * v1"), "then-block body present inside the loop");
        if (!CompilesIfAvailable(lr.hlsl, "nested")) ++failures;
        if (lr.unhandled || !(doPos < ifPos && ifPos < whilePos))
            std::printf("---- HLSL ----\n%s--------------\n", lr.hlsl.c_str());
    }

    if (failures == 0) {
        std::printf("PASS: if-regions, do/while loops, EXEC-mask branches, and nesting all rebuilt\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

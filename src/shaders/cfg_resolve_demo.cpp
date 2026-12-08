// shaders/cfg_resolve_demo.cpp — bridge real llvm-mc output to the label-based
// structurizer. `llvm-mc --disassemble` prints a branch target as a bare decimal
// SIMM16 dword-distance relative to the NEXT instruction (e.g. "s_cbranch_scc0 35";
// 65533 is -3, a back-edge) — not a label, so cfg_lift's structurizer can't consume
// it. ResolveNumericBranchTargets uses per-instruction encoding widths (from
// --show-encoding, variable 4/8 bytes on RDNA2) to compute PCs, resolve each numeric
// target to the instruction it lands on, and rewrite it into a synthetic "_bb<idx>"
// label. This demo checks that resolution against hand-computed PCs (hermetic, no
// llvm-mc), then exercises the width recovery itself when llvm-mc is present.
#include "shaders/rdna2_decoder.h"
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

// A branch as the text parser produces it from real disassembly: the numeric
// distance is captured verbatim into branch_target (see ParseDisassemblyText).
shaders::Rdna2Inst NumBranch(const std::string& mnem, const std::string& numeric) {
    shaders::Rdna2Inst in;
    in.mnemonic = mnem;
    in.operands = {numeric};
    in.text = mnem + " " + numeric;
    in.is_branch = true;
    in.branch_target = numeric;
    return in;
}

} // namespace

int main() {
    obs::Init("cfgresolve-logs");
    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    // --- Hermetic resolution against hand-computed PCs ---
    // A forward skip and a backward loop edge, both landing on the same block.
    // idx width pc    instruction
    //   0   4   0    s_cmp_lg_i32 s12, 0
    //   1   4   4    s_cbranch_scc0 3     -> 4+4 + 3*4  = 20 -> idx 4 (forward skip)
    //   2   8   8    v_add (8-byte, has literal)
    //   3   4  16    v_mov
    //   4   4  20    v_mov                <- branch target (forward + backward)
    //   5   4  24    s_cmp_lt_u32 s0, s1
    //   6   4  28    s_cbranch_scc1 65533 -> 28+4 + (-3)*4 = 20 -> idx 4 (back-edge)
    //   7   4  32    s_endpgm
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("s_cmp_lg_i32", {"s12", "0"}),
            NumBranch("s_cbranch_scc0", "3"),
            I("v_add_nc_u32", {"v0", "v1", "v2"}),
            I("v_mov_b32_e32", {"v3", "v0"}),
            I("v_mov_b32_e32", {"v4", "v0"}),
            I("s_cmp_lt_u32", {"s0", "s1"}),
            NumBranch("s_cbranch_scc1", "65533"),
            I("s_endpgm", {}),
        };
        const std::vector<int> widths = {4, 4, 8, 4, 4, 4, 4, 4};
        std::string err;
        const int unresolved = shaders::ResolveNumericBranchTargets(&p, widths, &err);
        check(unresolved == 0, "all numeric branch targets resolved");
        check(p.insts[1].branch_target == "_bb4", "forward s_cbranch_scc0 3 -> label on idx 4");
        check(p.insts[6].branch_target == "_bb4", "backward s_cbranch_scc1 65533 (-3) -> idx 4");
        check(p.insts[4].label == "_bb4", "synthetic label attaches to the target instruction");
        // Untouched: non-branches have no label, the branches now carry labels not digits.
        check(p.insts[0].label.empty() && !p.insts[0].is_branch, "straight-line inst untouched");
        check(p.insts[3].label.empty(), "non-target instruction stays unlabeled");
    }

    // --- Out-of-range target is counted unresolved and left as the raw number ---
    {
        shaders::Rdna2Program p;
        p.insts = {
            I("s_cmp_lg_i32", {"s0", "0"}),
            NumBranch("s_branch", "1000"),  // 4 + 1000*4 = far past a 3-inst program
            I("s_endpgm", {}),
        };
        const std::vector<int> widths = {4, 4, 4};
        std::string err;
        const int unresolved = shaders::ResolveNumericBranchTargets(&p, widths, &err);
        check(unresolved == 1, "target past the program end is counted unresolved");
        check(p.insts[1].branch_target == "1000", "unresolved branch target left untouched");
    }

    // --- An existing label on the target is reused, not overwritten ---
    {
        shaders::Rdna2Program p;
        shaders::Rdna2Inst tgt = I("v_mov_b32_e32", {"v0", "v1"});
        tgt.label = "ALREADY";
        p.insts = {
            NumBranch("s_branch", "0"),  // 4 + 0 = 4 -> idx 1
            tgt,
            I("s_endpgm", {}),
        };
        const std::vector<int> widths = {4, 4, 4};
        std::string err;
        const int unresolved = shaders::ResolveNumericBranchTargets(&p, widths, &err);
        check(unresolved == 0 && p.insts[0].branch_target == "ALREADY",
              "pre-existing label on the target is reused");
    }

    // --- Width mismatch is a structural error (-1) ---
    {
        shaders::Rdna2Program p;
        p.insts = {I("s_endpgm", {})};
        std::string err;
        const int r = shaders::ResolveNumericBranchTargets(&p, {4, 4}, &err);
        check(r == -1 && !err.empty(), "widths/instruction size mismatch reported as -1");
    }

    // --- Width recovery via llvm-mc (skipped cleanly when the tool is absent) ---
    if (shaders::LlvmMcAvailable()) {
        shaders::Rdna2Program p;
        p.insts = {
            I("v_mov_b32_e32", {"v2", "0"}),         // 4-byte
            I("s_mov_b32", {"s15", "0x31016fac"}),   // 8-byte (32-bit literal)
            NumBranch("s_branch", "0"),               // 4-byte SOPP; 0 -> the NEXT inst
            I("s_endpgm", {}),                        // 4-byte; the s_branch's target
        };
        std::vector<int> widths;
        std::string err;
        const bool ok = shaders::ComputeInstWidths(p, &widths, &err);
        check(ok, "ComputeInstWidths ran");
        if (ok) {
            check(widths.size() == 4 && widths[0] == 4 && widths[1] == 8 && widths[2] == 4 &&
                  widths[3] == 4, "recovered encoding widths {4, 8, 4, 4}");
            // End-to-end: compute widths, then resolve the branch to a real label.
            // s_branch 0 is a jump to the instruction right after it (idx 3).
            const int unresolved = shaders::ResolveNumericBranchTargets(&p, widths, &err);
            check(unresolved == 0 && p.insts[2].branch_target == "_bb3",
                  "s_branch 0 resolves to the next instruction via recovered widths");
        } else {
            std::printf("  [info] ComputeInstWidths error: %s\n", err.c_str());
        }
    } else {
        std::printf("  [skip] llvm-mc not found — width recovery not exercised\n");
    }

    if (failures == 0) {
        std::printf("PASS: numeric branch targets resolved to labels; widths recovered\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

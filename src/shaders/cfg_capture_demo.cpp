// shaders/cfg_capture_demo.cpp — verify the decoder captures control-flow
// structure (labels + branch targets) from disassembly text. This is the data
// foundation for structured control-flow reconstruction: the lift can't rebuild
// if/loop regions until the branch graph survives decoding. Feeds synthetic
// gfx-style asm text to ParseDisassemblyText (no llvm-mc needed) and checks that
// labels attach to the right instruction and branches record their target.
#include "shaders/rdna2_decoder.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cstdio>
#include <string>

int main() {
    obs::Init("cfg-logs");

    // A simple diamond: compare, branch-if-execz over a then-block, fall through.
    //   v_cmp_lt_u32 vcc, v0, v1
    //   s_cbranch_vccz BB_end
    //   v_add_nc_u32 v2, v0, v1      ; then-block
    //   s_branch BB_exit
    // BB_end:
    //   v_mov_b32 v2, 0
    // BB_exit:
    //   s_endpgm
    const std::string text =
        "\tv_cmp_lt_u32_e32 vcc, v0, v1\n"
        "\ts_cbranch_vccz BB_end\n"
        "\tv_add_nc_u32 v2, v0, v1\n"
        "\ts_branch BB_exit\n"
        "BB_end:\n"
        "\tv_mov_b32_e32 v2, 0\n"
        "BB_exit:\n"
        "\ts_endpgm\n";

    shaders::Rdna2Program prog;
    std::string err;
    const bool ok = shaders::ParseDisassemblyText(text, &prog, &err);

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    check(ok, "parse succeeded");
    check(prog.insts.size() == 6, "6 instructions parsed (labels are not instructions)");

    if (prog.insts.size() == 6) {
        const auto& i = prog.insts;
        // [1] s_cbranch_vccz BB_end
        check(i[1].is_branch && i[1].branch_target == "BB_end",
              "s_cbranch_vccz records target BB_end");
        // [3] s_branch BB_exit
        check(i[3].is_branch && i[3].branch_target == "BB_exit",
              "s_branch records target BB_exit");
        // [4] v_mov carries label BB_end
        check(i[4].label == "BB_end", "label BB_end attaches to the v_mov that follows it");
        // [5] s_endpgm carries label BB_exit
        check(i[5].label == "BB_exit", "label BB_exit attaches to s_endpgm");
        // straight-line ALU is not a branch and has no label
        check(!i[0].is_branch && i[0].label.empty(), "v_cmp is neither branch nor labeled");
        check(!i[2].is_branch && i[2].label.empty(), "then-block add is plain");
        // every branch target names a label that exists in the program
        bool targets_resolve = true;
        for (const auto& in : i) {
            if (!in.is_branch) continue;
            bool found = false;
            for (const auto& j : i) if (j.label == in.branch_target) { found = true; break; }
            targets_resolve = targets_resolve && found;
        }
        check(targets_resolve, "every branch target resolves to a defined label");
    }

    // IsBranchMnemonic classifier spot-check.
    check(shaders::IsBranchMnemonic("s_branch"), "s_branch classified as branch");
    check(shaders::IsBranchMnemonic("s_cbranch_execz"), "s_cbranch_execz classified as branch");
    check(!shaders::IsBranchMnemonic("v_add_nc_u32"), "v_add not a branch");

    if (failures == 0) {
        std::printf("PASS: control-flow structure (labels + branch targets) captured\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

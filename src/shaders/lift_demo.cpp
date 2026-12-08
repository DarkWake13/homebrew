// shaders/lift_demo.cpp — end-to-end first-slice lift demo:
//   Rdna2Program -> (shader_lifter) -> HLSL -> (DXC) -> DXIL
// Shows the handled/unhandled split and proves the generated HLSL is valid by
// compiling it. Uses a hand-built program so it needs no toolchain to lift
// (only the final DXC compile is skipped if dxc is absent).
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"

#include <cstdio>
#include <string>
#include <vector>

int main() {
    shaders::Rdna2Program prog;
    prog.insts.push_back({"v_mov_b32_e32", {"v0", "v1"}, "v_mov_b32_e32 v0, v1"});
    prog.insts.push_back({"v_add_nc_u32", {"v2", "v0", "v1"}, "v_add_nc_u32 v2, v0, v1"});
    prog.insts.push_back({"v_and_b32", {"v3", "v0", "v1"}, "v_and_b32 v3, v0, v1"});
    prog.insts.push_back({"v_lshlrev_b32", {"v4", "2", "v0"}, "v_lshlrev_b32 v4, 2, v0"});
    prog.insts.push_back({"v_add_f32_e32", {"v5", "v0", "v1"}, "v_add_f32_e32 v5, v0, v1"});
    prog.insts.push_back({"s_waitcnt", {"vmcnt(0)"}, "s_waitcnt vmcnt(0)"});
    prog.insts.push_back({"image_sample", {"v6", "v0"}, "image_sample v6, v0 (unmodeled)"});
    prog.insts.push_back({"s_endpgm", {}, "s_endpgm"});

    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog);
    std::printf("lift: handled=%d unhandled=%d\n", lr.handled, lr.unhandled);
    for (const auto& u : lr.unhandled_mnemonics) {
        std::printf("  unhandled opcode: %s\n", u.c_str());
    }
    std::printf("----- generated HLSL -----\n%s--------------------------\n", lr.hlsl.c_str());

    const std::string dxc = shaders::FindDxc();
    if (dxc.empty()) {
        std::printf("SKIP: dxc not found; generated HLSL not compile-checked.\n");
        return 0;
    }
    std::vector<uint8_t> dxil;
    std::string err;
    if (!shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_0", &dxil, &err)) {
        std::printf("FAIL: lifted HLSL did not compile: %s\n", err.c_str());
        return 1;
    }
    std::printf("PASS: lifted HLSL compiled -> %zu bytes DXIL (handled subset is valid)\n",
                dxil.size());
    return 0;
}

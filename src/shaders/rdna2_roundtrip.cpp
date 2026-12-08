// shaders/rdna2_roundtrip.cpp — the first real toolchain proof:
//   asm -> (llvm-mc --show-encoding) -> bytes -> (llvm-mc --disassemble) -> asm'
// and check the mnemonic survives. Proves our RDNA2 decode flags before any
// lifting logic exists. Prints SKIP (exit 0) until llvm-mc is installed.
#include "shaders/rdna2_decoder.h"

#include <cstdio>
#include <string>
#include <vector>

int main() {
    std::string from;
    const std::string mc = shaders::FindLlvmMc(&from);
    if (mc.empty()) {
        std::printf("SKIP: llvm-mc not found yet (install pending). Round-trip not run.\n");
        return 0;
    }
    std::printf("llvm-mc: %s (%s)\n", mc.c_str(), from.c_str());

    const std::string line = "v_mov_b32_e32 v0, v1";
    std::vector<uint8_t> bytes;
    std::string err;
    if (!shaders::EncodeGfx1030(line, &bytes, &err)) {
        std::printf("FAIL (encode): %s\n", err.c_str());
        return 1;
    }
    std::printf("encoded '%s' -> %zu bytes\n", line.c_str(), bytes.size());

    std::string disasm;
    if (!shaders::DisassembleGfx1030(bytes, &disasm, &err)) {
        std::printf("FAIL (disassemble): %s\n", err.c_str());
        return 1;
    }
    std::printf("disassembled -> %s", disasm.c_str());

    const bool ok = disasm.find("v_mov_b32") != std::string::npos;
    std::printf("%s round-trip (%s)\n", ok ? "PASS" : "FAIL",
                ok ? "v_mov_b32 recovered" : "mnemonic lost");

    // Structured disassembly: bytes -> Rdna2Program.
    shaders::Rdna2Program prog;
    if (!shaders::DisassembleToProgram(bytes, &prog, &err)) {
        std::printf("FAIL (structured parse): %s\n", err.c_str());
        return 1;
    }
    std::printf("parsed %zu instruction(s):\n", prog.insts.size());
    for (const auto& i : prog.insts) {
        std::printf("  mnemonic=%s operands=[", i.mnemonic.c_str());
        for (size_t k = 0; k < i.operands.size(); ++k) {
            std::printf("%s%s", k ? ", " : "", i.operands[k].c_str());
        }
        std::printf("]\n");
    }
    const bool pok = !prog.insts.empty() &&
                     prog.insts[0].mnemonic == "v_mov_b32_e32" &&
                     prog.insts[0].operands.size() == 2 &&
                     prog.insts[0].operands[0] == "v0" &&
                     prog.insts[0].operands[1] == "v1";
    std::printf("%s structured parse (mnemonic + 2 operands)\n", pok ? "PASS" : "FAIL");

    return (ok && pok) ? 0 : 1;
}

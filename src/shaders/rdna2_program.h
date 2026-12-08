// shaders/rdna2_program.h — a decoded RDNA2 program as a structured instruction
// stream. This is the IR the lift consumes: produced by the disassembler
// (rdna2_decoder), consumed by LiftToHlsl. Deliberately text-token based for
// now (mnemonic + operand strings) — enough to drive a first lift; a richer
// typed-operand form comes once the opcode coverage grows.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace shaders {

struct Rdna2Inst {
    std::string              mnemonic;  // e.g. "v_mov_b32_e32"
    std::vector<std::string> operands;  // e.g. {"v0", "v1"}
    std::string              text;      // full trimmed disassembly line
    // Control-flow structure (filled by the decoder; empty/false for straight-line
    // ALU). `label` is a jump-target label defined on this instruction; a branch
    // sets `is_branch` and `branch_target` to the label it jumps to.
    std::string              label;          // label landing on this inst, else ""
    bool                     is_branch = false;
    std::string              branch_target;  // target label of a branch, else ""
};

struct Rdna2Program {
    std::vector<Rdna2Inst> insts;
};

} // namespace shaders

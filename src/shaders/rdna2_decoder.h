// shaders/rdna2_decoder.h — disassemble/encode RDNA2 (gfx1030) machine code via
// LLVM's AMDGPU backend (llvm-mc, Apache-2.0). Clean-room: a public tool over a
// public ISA. We shell out to the licensed binary — we do not ingest its source
// (see ../../TAINT-POLICY.md, ../../research/02-graphics-and-shaders.md §decoder).
//
// This is the entry to the hard path (ISA -> lift -> HLSL -> DXC -> DXIL). The
// first milestone is a byte-exact round trip on a single instruction, proving
// the toolchain + flags before any lifting logic is written.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "shaders/rdna2_program.h"

namespace shaders {

// Locate a usable llvm-mc: the default Windows install dir first, then PATH.
// Returns "" if none is found; fills `from` (when non-null) with how it was found.
std::string FindLlvmMc(std::string* from = nullptr);
inline bool LlvmMcAvailable() { return !FindLlvmMc().empty(); }

// Disassemble gfx1030 machine-code bytes to AMDGPU assembly text.
// Returns false and fills `error` on failure (tool missing / launch failed).
bool DisassembleGfx1030(const std::vector<uint8_t>& bytes,
                        std::string* out_asm, std::string* error);

// Assemble one line of AMDGPU asm to gfx1030 bytes using --show-encoding (so no
// ELF/.text extraction is needed). Used by the round-trip test. false + `error`.
bool EncodeGfx1030(const std::string& asm_line,
                   std::vector<uint8_t>* out_bytes, std::string* error);

// Disassemble gfx1030 bytes into a structured instruction stream (runs llvm-mc
// and parses its text output into Rdna2Inst records). This is the IR entry the
// lift consumes. false + `error` on failure (tool missing / nothing parsed).
bool DisassembleToProgram(const std::vector<uint8_t>& bytes,
                          Rdna2Program* out, std::string* error);

// Like DisassembleToProgram, but additionally resolves the numeric PC-relative
// branch targets llvm-mc emits into synthetic labels (ComputeInstWidths +
// ResolveNumericBranchTargets), so the control-flow structurizer can consume real
// ISA directly. This is the full IR entry for branching shaders. A branch-free or
// already-labeled program comes out identical to DisassembleToProgram. false +
// `error` only on disassembly failure; if widths cannot be recovered the program
// is still returned with branches left numeric (and `*unresolved`, when non-null,
// is set to -1). `*unresolved` (optional) receives the count of branch targets
// that did not land on an instruction boundary (0 = all resolved).
bool DisassembleToProgramWithCfg(const std::vector<uint8_t>& bytes,
                                 Rdna2Program* out, std::string* error,
                                 int* unresolved = nullptr);

// Assemble whole AMDGPU asm text (possibly multi-instruction, with labels) to a
// gfx1030 byte stream, by running llvm-mc --show-encoding over the text and
// concatenating every instruction's encoding bytes in order. Labels are resolved
// by llvm-mc itself. The symmetric counterpart to DisassembleGfx1030, useful for
// building byte-level test fixtures from readable asm. false + `error` on failure.
bool AssembleProgramGfx1030(const std::string& asm_text,
                            std::vector<uint8_t>* out_bytes, std::string* error);

// Parse AMDGPU disassembly *text* into the structured stream: mnemonic + operands
// per line, plus control-flow structure (labels attach to the next instruction;
// s_branch / s_cbranch_* record their target label). Split out of
// DisassembleToProgram so it can be exercised without llvm-mc. false + `error`
// when nothing parses.
bool ParseDisassemblyText(const std::string& text, Rdna2Program* out,
                          std::string* error);

// True for a PC-relative branch mnemonic (s_branch, s_cbranch_scc0/1,
// s_cbranch_vccz/vccnz, s_cbranch_execz/execnz).
bool IsBranchMnemonic(const std::string& mnemonic);

// Bridge real llvm-mc output to the label-based structurizer. `llvm-mc
// --disassemble` prints a branch's target as a bare decimal SIMM16 *distance in
// dwords, relative to the next instruction* (e.g. "s_cbranch_scc0 35"; 65521 is
// -15, a back-edge) — not a label, so the structurizer can't consume it. This
// resolves each such numeric target to the instruction it lands on and rewrites
// it into a synthetic label ("_bb<index>"), attaching that label to the target
// instruction. Straight-line programs and already-label-based targets are left
// untouched.
//
// `widths[i]` is the encoding byte width of insts[i] (4 or 8 on RDNA2), as
// recovered from `--show-encoding`; see ComputeInstWidths. Returns the number of
// numeric branches that could NOT be resolved to an exact instruction boundary
// (0 = all resolved). Fills `error` and returns -1 on a structural problem
// (widths size mismatch). A branch whose target lands outside the program (e.g.
// the leading container-header decode artifacts) is counted as unresolved and
// left as-is rather than mislinked.
int ResolveNumericBranchTargets(Rdna2Program* prog, const std::vector<int>& widths,
                                std::string* error);

// Recover per-instruction encoding widths by re-assembling the program's
// disassembly text with `llvm-mc --show-encoding` and counting the encoding bytes
// of each instruction. Fills `out_widths` (one entry per inst, in order). false +
// `error` if llvm-mc is unavailable or the re-assembled instruction count does not
// match the program. This is the width source for ResolveNumericBranchTargets.
bool ComputeInstWidths(const Rdna2Program& prog, std::vector<int>* out_widths,
                       std::string* error);

} // namespace shaders

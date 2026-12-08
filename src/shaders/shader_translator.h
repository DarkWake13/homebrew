// shaders/shader_translator.h — translate the console's shaders for the host GPU.
// Confirmed input (public info): the shipped artifact is pre-compiled RDNA2 ISA.
// See ../../research/02-graphics-and-shaders.md and 06 §E.
//
//   ship:  HLSL -> DXC -> DXIL -> [GDK] -> RDNA2 ISA   (what's in the package)
//   ours:  RDNA2 ISA -> lift -> HLSL -> DXC -> DXIL -> [driver] -> host ISA
//
// Clean-room: the RDNA2 decoder is built from PUBLIC AMD ISA docs + LLVM's AMDGPU
// backend — never leaked GDK internals (see ../../TAINT-POLICY.md).
// STATUS: interface/design only — no implementation yet.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "shaders/rdna2_program.h"

namespace shaders {

enum class Stage { Vertex, Pixel, Compute, Geometry, Mesh, Amplification, Hull, Domain };

// How the console program reached us.
enum class InputForm {
    Rdna2Isa,    // pre-compiled RDNA2 machine code (the normal case)
    Dxil,        // DXIL retained in the package, if present (the shortcut)
};

// What the active graphics route wants out.
enum class OutputForm { Dxil, SpirV };

struct TranslateRequest {
    Stage       stage;
    InputForm   input;
    const uint8_t* data;   // the console shader blob (user-supplied, unpacked)
    size_t      size;
    OutputForm  output = OutputForm::Dxil;  // Route A (D3D12-native) default
};

struct TranslateResult {
    bool                 ok = false;
    std::vector<uint8_t> blob;   // DXIL (or SPIR-V) ready for the PC driver
    uint64_t             hash = 0; // cache/dedup key (feeds gfx::PipelineManager)
    // Diagnostics filled on failure (unhandled ISA opcode, structurizer gap, ...).
    const char*          error = nullptr;
};

// Translate one shader. For InputForm::Dxil this is a near-passthrough (validate
// + re-tag); for Rdna2Iso it runs the full lift.
TranslateResult Translate(const TranslateRequest& req);

// --- RDNA2 ISA lift (the hard path), broken into stages for testability ---

// 1. Disassemble RDNA2 machine code to an instruction stream (public AMD ISA).
// 2. Lift to structured HLSL that "keeps every register" (XSEmu's observation),
//    OR directly to DXIL/SPIR-V to skip the DXC round-trip (harder; later).
// 3. Compile HLSL -> DXIL with DXC (dxcompiler.dll / dxil.dll).
//
// Two console-GPU specifics that must be modeled here:
//  - WAVE64 on NVIDIA's Wave32: each host lane carries two console lanes (i and
//    i+32); wave-wide ops combine both halves. (doc 06 §A)
//  - NGG geometry -> real MESH shaders (SM 6.6), with a two-pass compute fallback
//    for what the native mesh form can't express.
//
// These are declared so the pipeline can be built and unit-tested stage by stage
// against shaders WE author and compile ourselves (no game data needed).
bool DisassembleRdna2(const uint8_t* data, size_t size, /*out*/ Rdna2Program* program);
bool LiftToHlsl(const Rdna2Program* program, Stage stage, /*out*/ std::string* hlsl);
TranslateResult CompileHlslToDxil(const std::string& hlsl, Stage stage);

} // namespace shaders

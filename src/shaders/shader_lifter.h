// shaders/shader_lifter.h — lift a decoded RDNA2 program (Rdna2Program) to HLSL.
// This is the hard middle of the pipeline: RDNA2 ISA -> [lift] -> HLSL -> DXC.
//
// FIRST SLICE: only a handful of opcodes are modeled. Every other instruction
// becomes a `// UNHANDLED` comment in the output and increments `unhandled` —
// the lift's own stub-tracking, so the opcode-coverage to-do list writes itself
// (mirrors the loader's unimplemented-import tracking). The generated HLSL is a
// compute-shaped translation (register ops map most directly to a CS kernel for
// a first pass; real stage semantics / control flow / memory come later).
#pragma once

#include "shaders/rdna2_program.h"
#include "shaders/shader_translator.h"  // shaders::Stage (the canonical stage enum)

#include <string>
#include <vector>

namespace shaders {

struct LiftResult {
    bool                     ok = false;
    std::string              hlsl;
    int                      handled = 0;
    int                      unhandled = 0;
    std::vector<std::string> unhandled_mnemonics;
    std::string              error;
};

// Codegen options for the (shared) scalar/native-wave lift. The default is the
// original single-invocation scalar lift. `wave_native` instead emits a real
// SM6 wave: `numthreads(lanes,1,1)` so each HLSL thread IS one SIMD lane (vs. the
// correctness-sim in LiftProgramToHlslWave, which loops over lanes in one thread),
// seeds v0 with the lane id (the gfx compute wave convention), and lowers cross-
// lane ops (v_readfirstlane/v_readlane) to SM6 wave intrinsics. Each lane writes
// its own `_xbsx_out[lane]`.
struct LiftOptions {
    bool wave_native = false;
    int  lanes = 1;  // numthreads width when wave_native (e.g. 32 = Wave32 on RDNA2)
    // Which pipeline stage to lift as (shaders::Stage, from shader_translator.h).
    // Compute (default) is the original path: numthreads / SV_DispatchThreadID in,
    // highest-VGPR -> RWStructuredBuffer out. Vertex and Pixel emit a graphics entry
    // instead: a vertex shader takes SV_VertexID and returns { SV_Position +
    // interpolants }; a pixel shader takes the matching input and returns SV_Target
    // color(s). The RDNA2 `exp` (export) family drives those outputs — exp pos0 ->
    // SV_Position, exp paramN -> interpolant N, exp mrtN -> SV_Target[N], exp mrtz ->
    // SV_Depth — the way the ISA emits a stage's results (compute uses UAVs, never exp).
    // Only Compute/Vertex/Pixel are lowered here; other stages are future work.
    Stage stage = Stage::Compute;
    // Resource binding model for external-input resources (currently the constant
    // buffer). Default (false): declare them as fixed-register SRVs (`register(t0)`),
    // the descriptor-table / Model-1 shape that binds on every D3D12 tier. When true:
    // emit SM6.6 dynamic resources — `ResourceDescriptorHeap[idx]` — the bindless path
    // that mirrors RDNA2's in-memory descriptor model (needs SM6.6 + Binding Tier 3).
    // The host picks this per device via a capability query; see gfx::QueryBindingModel.
    bool bindless = false;
    // Base index added to every bindless CBV/SRV heap slot this stage computes (CB /
    // vertex / texture SRVs), so stages sharing ONE descriptor heap don't collide. A
    // graphics pipeline binds a single CBV/SRV/UAV heap for all stages: the vertex
    // shader's vertex SRV sits at slot 0 (base 0) while the pixel shader's texture SRV
    // sits above it (base = the count of slots the VS already occupies). Default 0
    // keeps the single-stage (compute) and vertex layouts unchanged. Samplers live in a
    // separate heap and are not shifted; fixed-register (tables) bindings are per-stage
    // in the root signature and don't share a space, so this applies to bindless only.
    int heap_slot_base = 0;
};

LiftResult LiftProgramToHlsl(const Rdna2Program& prog, const LiftOptions& opts = {});

// Convenience: the real lane-is-a-thread SM6 lowering at `wave_size` lanes.
// First slice: straight-line ALU + control flow + per-lane memory + readfirstlane/
// readlane. (Wave32 matches RDNA2's native mode on the host RTX 3090.)
LiftResult LiftProgramToHlslWaveNative(const Rdna2Program& prog, int wave_size = 32);

// Wave-aware lift (v1): models a wave of `wave_size` lanes explicitly — VGPRs
// become per-lane arrays, SGPRs stay scalar (uniform), EXEC/VCC are per-lane
// masks, VALU ops run in an EXEC-gated lane loop, and wave-wide ops (e.g.
// v_readfirstlane) become explicit cross-lane reductions. Correctness-first:
// emits vanilla HLSL (no SM6 wave intrinsics yet), so it is deterministic and
// verifiable; lowering to real wave intrinsics is a later optimization. Designed
// from public RDNA2 wave semantics. `wave_size` is 32 or 64 (gfx1030 supports
// both; Wave64 is the case the single-invocation lift cannot express).
LiftResult LiftProgramToHlslWave(const Rdna2Program& prog, int wave_size = 64);

} // namespace shaders

// shaders/shader_translator.cpp — see shader_translator.h.
// Wires the public Translate() entry to the real first-slice pipeline:
//   RDNA2 ISA -> DisassembleToProgram -> LiftProgramToHlsl -> DXC -> DXIL.
// Unhandled opcodes are routed to obs::MarkUnimplemented so they show up in the
// end-of-session to-do report alongside unimplemented imports.
#include "shaders/shader_translator.h"

#include "shaders/rdna2_decoder.h"
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "observability/trace.h"

#include <cstdint>
#include <vector>

namespace shaders {
namespace {

uint64_t Fnv1a(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ULL;
    for (uint8_t x : b) {
        h ^= x;
        h *= 1099511628211ULL;
    }
    return h;
}

const char* ProfileFor(Stage s) {
    switch (s) {
        case Stage::Vertex:        return "vs_6_6";
        case Stage::Pixel:         return "ps_6_6";
        case Stage::Compute:       return "cs_6_6";
        case Stage::Geometry:      return "gs_6_6";
        case Stage::Mesh:          return "ms_6_6";
        case Stage::Amplification: return "as_6_6";
        case Stage::Hull:          return "hs_6_6";
        case Stage::Domain:        return "ds_6_6";
    }
    return "cs_6_6";
}

} // namespace

TranslateResult Translate(const TranslateRequest& req) {
    TranslateResult r;

    if (req.input == InputForm::Dxil) {
        // Package already carries DXIL — pass through (validation is TODO).
        if (req.data && req.size) {
            r.blob.assign(req.data, req.data + req.size);
            r.hash = Fnv1a(r.blob);
            r.ok = true;
            OBS_INFO("shaders", "Translate: DXIL passthrough (%zu bytes)", req.size);
        } else {
            r.error = "empty DXIL input";
        }
        return r;
    }

    // InputForm::Rdna2Isa — the real (first-slice) lift path.
    if (!req.data || req.size == 0) {
        r.error = "empty RDNA2 input";
        return r;
    }
    const std::vector<uint8_t> bytes(req.data, req.data + req.size);

    Rdna2Program prog;
    std::string err;
    // WithCfg resolves numeric branch targets to labels so the structurizer lifts
    // control flow; it degrades to a plain disassemble when widths can't be recovered.
    if (!DisassembleToProgramWithCfg(bytes, &prog, &err)) {
        OBS_WARN("shaders", "Translate: disassembly failed: %s", err.c_str());
        r.error = "rdna2 disassembly failed";
        return r;
    }

    const LiftResult lift = LiftProgramToHlsl(prog);
    for (const auto& mn : lift.unhandled_mnemonics) {
        obs::MarkUnimplemented(mn, "shader_lifter");
    }
    OBS_INFO("shaders", "Translate: %zu insts lifted (handled=%d unhandled=%d)",
             prog.insts.size(), lift.handled, lift.unhandled);

    if (req.output != OutputForm::Dxil) {
        OBS_WARN("shaders", "Translate: only DXIL output is wired (SPIR-V TODO)");
        r.error = "only DXIL output implemented";
        return r;
    }

    // NOTE: the first-slice lift emits a COMPUTE kernel regardless of req.stage,
    // so compile as cs_6_6 for now; stage-accurate lifting is future work.
    std::vector<uint8_t> dxil;
    if (!CompileHlslToDxilViaDxc(lift.hlsl, "main", "cs_6_6", &dxil, &err)) {
        OBS_WARN("shaders", "Translate: DXC compile of lifted HLSL failed: %s", err.c_str());
        r.error = "dxc compile of lifted HLSL failed";
        return r;
    }
    r.blob = std::move(dxil);
    r.hash = Fnv1a(r.blob);
    r.ok = true;
    return r;
}

// --- Lower-level stage helpers: now delegate to the real implementations ---

bool DisassembleRdna2(const uint8_t* data, size_t size, Rdna2Program* program) {
    if (!data || !program || size == 0) {
        return false;
    }
    const std::vector<uint8_t> bytes(data, data + size);
    std::string err;
    return DisassembleToProgramWithCfg(bytes, program, &err);
}

bool LiftToHlsl(const Rdna2Program* program, Stage /*stage*/, std::string* hlsl) {
    if (!program || !hlsl) {
        return false;
    }
    const LiftResult lift = LiftProgramToHlsl(*program);
    *hlsl = lift.hlsl;
    return lift.ok;
}

TranslateResult CompileHlslToDxil(const std::string& hlsl, Stage stage) {
    TranslateResult r;
    std::vector<uint8_t> dxil;
    std::string err;
    if (CompileHlslToDxilViaDxc(hlsl, "main", ProfileFor(stage), &dxil, &err)) {
        r.blob = std::move(dxil);
        r.hash = Fnv1a(r.blob);
        r.ok = true;
    } else {
        r.error = "dxc compile failed";
    }
    return r;
}

} // namespace shaders

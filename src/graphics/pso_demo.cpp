// graphics/pso_demo.cpp — the whole shader chain, end to end, onto the real GPU.
//
//   RDNA2 bytes ─►(rdna2_decoder: llvm-mc)─► Rdna2Program ─►(lifter)─► HLSL
//               ─►(dxc)─► DXIL ─►(d3d12: CreateComputePipelineState)─► live PSO
//
// If `CreateComputePipelineState` accepts our lifted DXIL, the DXIL is valid and
// bindable on a live D3D12 device — proof the translation output is real, not
// just well-formed bytes. SKIPs (exit 0) if llvm-mc or dxc is unavailable.
#include "graphics/d3d12_device.h"
#include "shaders/rdna2_decoder.h"
#include "shaders/dxc_compiler.h"
#include "shaders/shader_translator.h"
#include "observability/trace.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

int main() {
    if (!shaders::LlvmMcAvailable() || !shaders::DxcAvailable()) {
        std::printf("SKIP: llvm-mc and/or dxc not found (toolchain absent)\n");
        return 0;
    }

    obs::Init("pso-logs");

    // A tiny gfx1030 compute kernel the lifter already models end to end.
    const char* lines[] = {
        "v_mov_b32_e32 v0, v1",
        "v_add_nc_u32 v2, v0, v1",
        "s_endpgm",
    };

    std::vector<uint8_t> program;
    for (const char* line : lines) {
        std::vector<uint8_t> bytes;
        std::string err;
        if (!shaders::EncodeGfx1030(line, &bytes, &err)) {
            std::printf("FAIL: encode \"%s\": %s\n", line, err.c_str());
            obs::Shutdown();
            return 1;
        }
        program.insert(program.end(), bytes.begin(), bytes.end());
    }
    std::printf("assembled %zu RDNA2 bytes from %zu instructions\n",
                program.size(), sizeof(lines) / sizeof(lines[0]));

    shaders::TranslateRequest req{};
    req.stage  = shaders::Stage::Compute;
    req.input  = shaders::InputForm::Rdna2Isa;
    req.data   = program.data();
    req.size   = program.size();
    req.output = shaders::OutputForm::Dxil;

    const shaders::TranslateResult res = shaders::Translate(req);
    if (!res.ok) {
        std::printf("FAIL: translate: %s\n", res.error ? res.error : "(no detail)");
        obs::Shutdown();
        return 1;
    }
    std::printf("RDNA2 (%zu B) -> DXIL (%zu B), hash=0x%016llx\n",
                program.size(), res.blob.size(),
                static_cast<unsigned long long>(res.hash));

    std::string err;
    if (!gfx::TryCreateComputePipeline(res.blob.data(), res.blob.size(), &err)) {
        std::printf("FAIL: live PSO: %s\n", err.c_str());
        obs::Shutdown();
        return 1;
    }

    std::printf("PASS: RDNA2 ISA -> DXIL -> live D3D12 compute pipeline state\n");
    obs::Shutdown();
    return 0;
}

// shaders/translate_demo.cpp — drive the PUBLIC shaders::Translate() end-to-end
// on real gfx1030 bytes: assemble a short program with llvm-mc, feed the bytes
// to Translate(Rdna2Isa -> Dxil), and check a DXIL container comes out.
// SKIPs (exit 0) if the toolchain isn't present.
#include "shaders/shader_translator.h"
#include "shaders/rdna2_decoder.h"
#include "shaders/dxc_compiler.h"
#include "observability/trace.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

int main() {
    if (!shaders::LlvmMcAvailable() || !shaders::DxcAvailable()) {
        std::printf("SKIP: llvm-mc or dxc not available.\n");
        return 0;
    }
    obs::Init("translate-logs");

    // Assemble a small program to real bytes (each line encoded independently).
    const char* lines[] = {"v_mov_b32_e32 v0, v1", "v_add_f32_e32 v2, v0, v1", "s_endpgm"};
    std::vector<uint8_t> program;
    for (const char* line : lines) {
        std::vector<uint8_t> b;
        std::string e;
        if (!shaders::EncodeGfx1030(line, &b, &e)) {
            std::printf("FAIL (encode '%s'): %s\n", line, e.c_str());
            obs::Shutdown();
            return 1;
        }
        program.insert(program.end(), b.begin(), b.end());
    }
    std::printf("assembled %zu-byte RDNA2 program (%zu instructions)\n",
                program.size(), sizeof(lines) / sizeof(lines[0]));

    shaders::TranslateRequest req{};
    req.stage = shaders::Stage::Compute;
    req.input = shaders::InputForm::Rdna2Isa;
    req.data = program.data();
    req.size = program.size();
    req.output = shaders::OutputForm::Dxil;

    const shaders::TranslateResult res = shaders::Translate(req);
    if (!res.ok) {
        std::printf("FAIL: Translate() -> %s\n", res.error ? res.error : "(unknown)");
        obs::Shutdown();
        return 1;
    }
    const bool dxbc = res.blob.size() >= 4 && res.blob[0] == 'D' && res.blob[1] == 'X' &&
                      res.blob[2] == 'B' && res.blob[3] == 'C';
    std::printf("Translate() -> %zu bytes, hash=%016llx, DXBC=%s\n",
                res.blob.size(), (unsigned long long)res.hash, dxbc ? "yes" : "no");
    std::printf("%s public Translate() RDNA2->DXIL\n", (res.ok && dxbc) ? "PASS" : "FAIL");

    obs::Shutdown();
    return (res.ok && dxbc) ? 0 : 1;
}

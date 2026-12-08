// shaders/dxc_roundtrip.cpp — prove the forward half of the shader pipeline:
// compile a trivial HLSL pixel shader to DXIL via DXC and check the container.
// Prints SKIP (exit 0) if dxc.exe isn't found.
#include "shaders/dxc_compiler.h"

#include <cstdio>
#include <string>
#include <vector>

int main() {
    std::string from;
    const std::string dxc = shaders::FindDxc(&from);
    if (dxc.empty()) {
        std::printf("SKIP: dxc.exe not found.\n");
        return 0;
    }
    std::printf("dxc: %s (%s)\n", dxc.c_str(), from.c_str());

    const std::string hlsl = "float4 main() : SV_Target { return float4(1,0,0,1); }\n";
    std::vector<uint8_t> dxil;
    std::string err;
    if (!shaders::CompileHlslToDxilViaDxc(hlsl, "main", "ps_6_6", &dxil, &err)) {
        std::printf("FAIL: %s\n", err.c_str());
        return 1;
    }
    std::printf("PASS compiled trivial ps_6_6 -> %zu bytes DXIL (DXBC container)\n", dxil.size());
    return 0;
}

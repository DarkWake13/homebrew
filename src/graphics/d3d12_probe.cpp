// graphics/d3d12_probe.cpp — create a real D3D12 device and report its feature
// surface. Proves Route A (D3D12-native) is viable on this machine.
#include "graphics/d3d12_device.h"
#include "observability/trace.h"

#include <cstdio>

int main() {
    obs::Init("d3d12-logs");
    const gfx::DeviceInfo info = gfx::CreateBestDevice(/*debug*/ false, /*warp*/ false);
    if (!info.created) {
        std::printf("FAIL: %s\n", info.error.c_str());
        obs::Shutdown();
        return 1;
    }
    std::printf("adapter: %s%s\n", info.adapter.c_str(), info.warp ? " (WARP software)" : "");
    std::printf("  feature level : 0x%04x (%s-ish)\n", info.feature_level,
                info.feature_level >= 0xc000 ? "12" : "11");
    std::printf("  shader model  : %d.%d\n", info.shader_model_major, info.shader_model_minor);
    std::printf("  VRAM          : %.1f GB\n", info.vram_bytes / 1073741824.0);
    std::printf("  binding tier  : %d\n", info.resource_binding_tier);
    std::printf("  heap tier     : %d\n", info.resource_heap_tier);
    std::printf("  mesh shaders  : %s  (NGG geometry target)\n", info.mesh_shaders ? "yes" : "no");
    std::printf("  wave ops      : %s  (Wave64-on-Wave32 path)\n", info.wave_ops ? "yes" : "no");
    std::printf("  gpu upload    : %s  (ReBAR GPU_UPLOAD heap)\n", info.gpu_upload_heaps ? "yes" : "no");
    std::printf("%s D3D12 device created\n", info.created ? "PASS" : "FAIL");
    obs::Shutdown();
    return 0;
}

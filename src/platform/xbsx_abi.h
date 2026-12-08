// platform/xbsx_abi.h — Clean-room emulator C ABI shared between HLE runtime
// shims (platform/) and clean-room guest binaries (e.g. bench/).
// Zero third-party / SDK / GDK headers: pure standard fixed-width integer C ABI.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Shader stage IDs matching shaders::Stage values cleanly.
enum XbsxShaderStage : uint32_t {
    XBSX_STAGE_COMPUTE = 0,
    XBSX_STAGE_VERTEX  = 1,
    XBSX_STAGE_PIXEL   = 2,
};

// Dispatch flags for D3D12XsDispatchCompute.
enum XbsxDispatchFlags : uint32_t {
    XBSX_DISPATCH_NONE        = 0u,
    XBSX_DISPATCH_READBACK    = 1u << 0,
    XBSX_DISPATCH_WAVE_NATIVE = 1u << 1,
};

// Shader compile flags for D3D12XsCompileRdna2Shader.
enum XbsxCompileFlags : uint32_t {
    XBSX_COMPILE_DEFAULT     = 0u,
    XBSX_COMPILE_WAVE_NATIVE = 1u << 0,
    XBSX_COMPILE_WAVE64      = 1u << 1,
};

// Flags for D3D12XsRenderSceneAndPresent.
enum XbsxPresentFlags : uint32_t {
    XBSX_PRESENT_TEARING = 0u,
    XBSX_PRESENT_VSYNC   = 1u << 0,
    XBSX_PRESENT_NO_HUD  = 1u << 1,
};

// Clean-room Xbox controller button bitmask (matches XInput standard bits).
enum XbsxGamepadButtons : uint16_t {
    XBSX_BTN_DPAD_UP    = 0x0001,
    XBSX_BTN_DPAD_DOWN  = 0x0002,
    XBSX_BTN_DPAD_LEFT  = 0x0004,
    XBSX_BTN_DPAD_RIGHT = 0x0008,
    XBSX_BTN_MENU       = 0x0010,  // Start / Menu
    XBSX_BTN_VIEW       = 0x0020,  // Back / View
    XBSX_BTN_LS         = 0x0040,
    XBSX_BTN_RS         = 0x0080,
    XBSX_BTN_LB         = 0x0100,
    XBSX_BTN_RB         = 0x0200,
    XBSX_BTN_A          = 0x1000,
    XBSX_BTN_B          = 0x2000,
    XBSX_BTN_X          = 0x4000,
    XBSX_BTN_Y          = 0x8000,
};

struct XbsxGamepadState {
    uint32_t packet_number;
    uint16_t buttons;
    uint8_t  left_trigger;
    uint8_t  right_trigger;
    int16_t  thumb_lx;
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
    uint8_t  connected;
    uint8_t  source_flags;  // bit 0 = physical XInput, bit 1 = KB+M virtual pad
    uint16_t reserved;
};

struct XbsxGpuStats {
    uint64_t dirty_flushes;
    uint64_t bytes_uploaded;
    uint64_t bytes_skipped_clean;
    uint64_t pso_cache_hits;
    uint64_t pso_cache_misses;
    uint64_t dispatches;
    uint64_t draws;
    uint64_t gpu_readbacks;
    uint32_t gpu_upload_rebar;
    uint32_t reserved;
    char     gpu_name[128];
};

struct XbsxMemoryStats {
    uint64_t alloc_count;
    uint64_t system_bytes;
    uint64_t vram_bytes;
    uint64_t gpu_va_next;
};

struct XbsxMonitorStats {
    uint64_t vram_used_bytes;
    uint64_t vram_budget_bytes;
    uint64_t host_rss_bytes;
    uint64_t present_count;
    uint64_t triangles_rendered;
    uint64_t compute_threads;
    double   cpu_usage_pct;
    double   gpu_pass_ms;
    double   frame_ms;
    uint32_t swap_width;
    uint32_t swap_height;
    uint32_t dxr_tier;        // 0 = disabled/unsupported, 10 = Tier 1.0, 11 = Tier 1.1
    uint32_t reserved;
};

struct XbsxRuntimeSettings {
    uint32_t width;
    uint32_t height;
    uint32_t fps_cap;
    uint32_t vsync;
    uint32_t fullscreen;
    uint32_t stats_hud;
    uint32_t vram_budget_mb;
    uint32_t streaming_budget_mb;
    uint32_t quality_level;   // 0=low, 1=med, 2=high, 3=ultra
    uint32_t rt_enabled;
    uint32_t rt_bounces;
    uint32_t dxr_tier_supported;
    float    render_scale;
    float    mouse_sensitivity;
    char     upscaler[32];
    char     control_scheme[32];
};

#ifdef __cplusplus
}
#endif

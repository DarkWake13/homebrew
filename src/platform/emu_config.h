// platform/emu_config.h — Runtime emulator configuration: resolution, frame pacing,
// memory budgets, quality/upscaling, ray tracing, HUD, and control scheme settings.
// Supports INI persistence (`xbsx_config.ini`), `XBSX_*` env vars, and CLI overrides
// so frontends such as Americas Launcher can expose every knob cleanly.
#pragma once

#include "platform/xbsx_abi.h"

#include <cstdint>
#include <string>

namespace platform {

enum class QualityLevel : uint32_t { Low = 0, Medium = 1, High = 2, Ultra = 3 };

struct EmuConfig {
    // Display & frame rate
    uint32_t width = 2560;
    uint32_t height = 1440;
    float    render_scale = 1.0f;
    bool     fullscreen = false;
    bool     vsync = false;
    uint32_t fps_cap = 0;         // 0 = uncapped
    bool     stats_hud = true;

    // Memory & streaming budgets
    uint32_t vram_budget_mb = 20480;
    uint32_t system_ram_budget_mb = 16384;
    uint32_t streaming_budget_mb = 1536;
    bool     prefer_rebar_upload = true;
    bool     write_watch = true;

    // Quality & upscaling
    QualityLevel quality = QualityLevel::High;
    uint32_t     texture_quality = 3;
    uint32_t     shadow_quality = 3;
    uint32_t     anisotropy = 16;
    std::string  upscaler = "none";  // none | fsr2 | dlss
    uint32_t     dlss_fg_mult = 1;
    bool         preload_shaders = true;

    // Ray tracing (DXR 1.1 on RTX 3090)
    bool     rt_enabled = true;
    bool     rt_reflections = true;
    bool     rt_gi = false;
    bool     rt_shadows = true;
    uint32_t rt_bounces = 2;
    uint32_t rt_rays_per_pixel = 1;

    // Controls & pre-launch input setup
    std::string control_scheme = "auto";  // auto | kbm | gamepad
    std::string controls_file = "controls.ini";
    bool        auto_configure_controls = true;
    bool        setup_controls_before_launch = false;
    bool        mouse_capture = false;
    float       mouse_sensitivity = 1.0f;
    bool        invert_y = false;
    float       stick_deadzone = 0.15f;
};

bool LoadConfigIni(const std::string& path, EmuConfig* cfg);
bool SaveConfigIni(const std::string& path, const EmuConfig& cfg);
void ApplyEnvironmentConfig(EmuConfig* cfg);

// Parse one `--key=value` or `--flag` CLI argument. Returns true if recognized.
bool ApplyConfigCliArg(const std::string& arg, EmuConfig* cfg);

std::string FormatConfigSummary(const EmuConfig& cfg);

void SetActiveConfig(const EmuConfig& cfg);
EmuConfig GetActiveConfig();
void SetActiveConfigIniPath(const std::string& path);
std::string GetActiveConfigIniPath();
XbsxRuntimeSettings ToRuntimeSettingsAbi(const EmuConfig& cfg, uint32_t dxr_tier);

} // namespace platform

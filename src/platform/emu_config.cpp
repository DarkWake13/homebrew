// platform/emu_config.cpp — INI/env/CLI configuration manager.
#include "platform/emu_config.h"
#include "observability/trace.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

namespace platform {
namespace {

std::mutex  g_cfg_mu;
EmuConfig   g_active_cfg;
std::string g_active_ini_path = "xbsx_config.ini";

std::string Trim(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && (sv[a] == ' ' || sv[a] == '\t' || sv[a] == '\r' || sv[a] == '\n')) ++a;
    size_t b = sv.size();
    while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t' || sv[b - 1] == '\r' || sv[b - 1] == '\n')) --b;
    return std::string(sv.substr(a, b - a));
}

std::string Lower(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool ParseBool(std::string_view sv) {
    const std::string v = Lower(Trim(sv));
    return v == "1" || v == "true" || v == "on" || v == "yes";
}

uint32_t ParseU32(std::string_view sv, uint32_t def) {
    const std::string s = Trim(sv);
    if (s.empty()) return def;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s.c_str(), &end, 10);
    return (end != s.c_str()) ? static_cast<uint32_t>(v) : def;
}

float ParseFloat(std::string_view sv, float def) {
    const std::string s = Trim(sv);
    if (s.empty()) return def;
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    return (end != s.c_str()) ? v : def;
}

QualityLevel ParseQuality(std::string_view sv) {
    const std::string v = Lower(Trim(sv));
    if (v == "low" || v == "0") return QualityLevel::Low;
    if (v == "medium" || v == "med" || v == "1") return QualityLevel::Medium;
    if (v == "ultra" || v == "max" || v == "3") return QualityLevel::Ultra;
    return QualityLevel::High;
}

const char* QualityName(QualityLevel q) {
    switch (q) {
        case QualityLevel::Low:    return "low";
        case QualityLevel::Medium: return "medium";
        case QualityLevel::High:   return "high";
        case QualityLevel::Ultra:  return "ultra";
    }
    return "high";
}

void ApplyQualityDefaults(QualityLevel q, EmuConfig* cfg) {
    cfg->quality = q;
    switch (q) {
        case QualityLevel::Low:
            cfg->texture_quality = 0; cfg->shadow_quality = 0; cfg->anisotropy = 2; break;
        case QualityLevel::Medium:
            cfg->texture_quality = 1; cfg->shadow_quality = 1; cfg->anisotropy = 4; break;
        case QualityLevel::High:
            cfg->texture_quality = 2; cfg->shadow_quality = 2; cfg->anisotropy = 8; break;
        case QualityLevel::Ultra:
            cfg->texture_quality = 3; cfg->shadow_quality = 3; cfg->anisotropy = 16; break;
    }
}

void ApplyKeyVal(const std::string& key, const std::string& val, EmuConfig* cfg) {
    const std::string k = Lower(key);
    if (k == "width") cfg->width = std::max(320u, ParseU32(val, cfg->width));
    else if (k == "height") cfg->height = std::max(240u, ParseU32(val, cfg->height));
    else if (k == "render_scale") cfg->render_scale = std::clamp(ParseFloat(val, cfg->render_scale), 0.25f, 2.0f);
    else if (k == "fullscreen") cfg->fullscreen = ParseBool(val);
    else if (k == "vsync") cfg->vsync = ParseBool(val);
    else if (k == "fps_cap") cfg->fps_cap = ParseU32(val, cfg->fps_cap);
    else if (k == "stats_hud") cfg->stats_hud = ParseBool(val);
    else if (k == "vram_budget_mb") cfg->vram_budget_mb = std::max(512u, ParseU32(val, cfg->vram_budget_mb));
    else if (k == "system_ram_budget_mb") cfg->system_ram_budget_mb = std::max(1024u, ParseU32(val, cfg->system_ram_budget_mb));
    else if (k == "streaming_budget_mb") cfg->streaming_budget_mb = std::max(128u, ParseU32(val, cfg->streaming_budget_mb));
    else if (k == "prefer_rebar_upload") cfg->prefer_rebar_upload = ParseBool(val);
    else if (k == "write_watch") cfg->write_watch = ParseBool(val);
    else if (k == "quality") ApplyQualityDefaults(ParseQuality(val), cfg);
    else if (k == "texture_quality") cfg->texture_quality = std::min(3u, ParseU32(val, cfg->texture_quality));
    else if (k == "shadow_quality") cfg->shadow_quality = std::min(3u, ParseU32(val, cfg->shadow_quality));
    else if (k == "anisotropy") cfg->anisotropy = std::clamp(ParseU32(val, cfg->anisotropy), 1u, 16u);
    else if (k == "upscaler") cfg->upscaler = Lower(Trim(val));
    else if (k == "dlss_fg_mult") cfg->dlss_fg_mult = std::clamp(ParseU32(val, cfg->dlss_fg_mult), 1u, 6u);
    else if (k == "preload_shaders") cfg->preload_shaders = ParseBool(val);
    else if (k == "rt_enabled") cfg->rt_enabled = ParseBool(val);
    else if (k == "rt_reflections") cfg->rt_reflections = ParseBool(val);
    else if (k == "rt_gi") cfg->rt_gi = ParseBool(val);
    else if (k == "rt_shadows") cfg->rt_shadows = ParseBool(val);
    else if (k == "rt_bounces") cfg->rt_bounces = std::clamp(ParseU32(val, cfg->rt_bounces), 1u, 8u);
    else if (k == "rt_rays_per_pixel") cfg->rt_rays_per_pixel = std::clamp(ParseU32(val, cfg->rt_rays_per_pixel), 1u, 16u);
    else if (k == "control_scheme") cfg->control_scheme = Lower(Trim(val));
    else if (k == "controls_file") cfg->controls_file = Trim(val);
    else if (k == "auto_configure_controls") cfg->auto_configure_controls = ParseBool(val);
    else if (k == "mouse_capture") cfg->mouse_capture = ParseBool(val);
    else if (k == "mouse_sensitivity") cfg->mouse_sensitivity = std::clamp(ParseFloat(val, cfg->mouse_sensitivity), 0.05f, 10.0f);
    else if (k == "invert_y") cfg->invert_y = ParseBool(val);
    else if (k == "stick_deadzone") cfg->stick_deadzone = std::clamp(ParseFloat(val, cfg->stick_deadzone), 0.0f, 0.5f);
}

} // namespace

bool LoadConfigIni(const std::string& path, EmuConfig* cfg) {
    if (!cfg) return false;
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        const size_t c = line.find_first_of(";#");
        if (c != std::string::npos) line.erase(c);
        const std::string t = Trim(line);
        if (t.empty() || t.front() == '[') continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        ApplyKeyVal(Trim(std::string_view(t).substr(0, eq)),
                    Trim(std::string_view(t).substr(eq + 1)), cfg);
    }
    OBS_INFO("config", "loaded %s (%s)", path.c_str(), FormatConfigSummary(*cfg).c_str());
    return true;
}

bool SaveConfigIni(const std::string& path, const EmuConfig& cfg) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f << "# Clean-room XBSX Emulator Configuration (Americas Launcher compatible)\n\n"
      << "[Display]\n"
      << "width=" << cfg.width << "\n"
      << "height=" << cfg.height << "\n"
      << "render_scale=" << cfg.render_scale << "\n"
      << "fullscreen=" << (cfg.fullscreen ? 1 : 0) << "\n"
      << "vsync=" << (cfg.vsync ? 1 : 0) << "\n"
      << "fps_cap=" << cfg.fps_cap << "\n"
      << "stats_hud=" << (cfg.stats_hud ? 1 : 0) << "\n\n"
      << "[Memory]\n"
      << "vram_budget_mb=" << cfg.vram_budget_mb << "\n"
      << "system_ram_budget_mb=" << cfg.system_ram_budget_mb << "\n"
      << "streaming_budget_mb=" << cfg.streaming_budget_mb << "\n"
      << "prefer_rebar_upload=" << (cfg.prefer_rebar_upload ? 1 : 0) << "\n"
      << "write_watch=" << (cfg.write_watch ? 1 : 0) << "\n\n"
      << "[Quality]\n"
      << "quality=" << QualityName(cfg.quality) << "\n"
      << "texture_quality=" << cfg.texture_quality << "\n"
      << "shadow_quality=" << cfg.shadow_quality << "\n"
      << "anisotropy=" << cfg.anisotropy << "\n"
      << "upscaler=" << cfg.upscaler << "\n"
      << "dlss_fg_mult=" << cfg.dlss_fg_mult << "\n"
      << "preload_shaders=" << (cfg.preload_shaders ? 1 : 0) << "\n\n"
      << "[RayTracing]\n"
      << "rt_enabled=" << (cfg.rt_enabled ? 1 : 0) << "\n"
      << "rt_reflections=" << (cfg.rt_reflections ? 1 : 0) << "\n"
      << "rt_gi=" << (cfg.rt_gi ? 1 : 0) << "\n"
      << "rt_shadows=" << (cfg.rt_shadows ? 1 : 0) << "\n"
      << "rt_bounces=" << cfg.rt_bounces << "\n"
      << "rt_rays_per_pixel=" << cfg.rt_rays_per_pixel << "\n\n"
      << "[Controls]\n"
      << "control_scheme=" << cfg.control_scheme << "\n"
      << "controls_file=" << cfg.controls_file << "\n"
      << "auto_configure_controls=" << (cfg.auto_configure_controls ? 1 : 0) << "\n"
      << "mouse_capture=" << (cfg.mouse_capture ? 1 : 0) << "\n"
      << "mouse_sensitivity=" << cfg.mouse_sensitivity << "\n"
      << "invert_y=" << (cfg.invert_y ? 1 : 0) << "\n"
      << "stick_deadzone=" << cfg.stick_deadzone << "\n";
    return static_cast<bool>(f);
}

void ApplyEnvironmentConfig(EmuConfig* cfg) {
    if (!cfg) return;
    struct EnvMap { const char* env; const char* key; };
    static constexpr EnvMap kVars[] = {
        {"XBSX_WIDTH", "width"},
        {"XBSX_HEIGHT", "height"},
        {"XBSX_RENDER_SCALE", "render_scale"},
        {"XBSX_FULLSCREEN", "fullscreen"},
        {"XBSX_VSYNC", "vsync"},
        {"XBSX_FPS_CAP", "fps_cap"},
        {"XBSX_STATS_HUD", "stats_hud"},
        {"XBSX_VRAM_MB", "vram_budget_mb"},
        {"XBSX_RAM_MB", "system_ram_budget_mb"},
        {"XBSX_STREAMING_MB", "streaming_budget_mb"},
        {"XBSX_QUALITY", "quality"},
        {"XBSX_TEXTURE_QUALITY", "texture_quality"},
        {"XBSX_SHADOW_QUALITY", "shadow_quality"},
        {"XBSX_ANISOTROPY", "anisotropy"},
        {"XBSX_UPSCALER", "upscaler"},
        {"XBSX_DLSS_FG", "dlss_fg_mult"},
        {"XBSX_PRELOAD_SHADERS", "preload_shaders"},
        {"XBSX_RT", "rt_enabled"},
        {"XBSX_RT_REFLECTIONS", "rt_reflections"},
        {"XBSX_RT_GI", "rt_gi"},
        {"XBSX_RT_SHADOWS", "rt_shadows"},
        {"XBSX_RT_BOUNCES", "rt_bounces"},
        {"XBSX_RT_RPP", "rt_rays_per_pixel"},
        {"XBSX_CONTROL_SCHEME", "control_scheme"},
        {"XBSX_CONTROLS_FILE", "controls_file"},
        {"XBSX_MOUSE_CAPTURE", "mouse_capture"},
        {"XBSX_MOUSE_SENS", "mouse_sensitivity"},
        {"XBSX_INVERT_Y", "invert_y"},
        {"XBSX_DEADZONE", "stick_deadzone"},
    };
    for (const auto& kv : kVars) {
#ifdef _WIN32
        char buf[512]{};
        const DWORD n = ::GetEnvironmentVariableA(kv.env, buf, sizeof(buf));
        if (n > 0 && n < sizeof(buf)) {
            ApplyKeyVal(kv.key, buf, cfg);
        }
#else
        if (const char* v = std::getenv(kv.env)) {
            ApplyKeyVal(kv.key, v, cfg);
        }
#endif
    }
}

bool ApplyConfigCliArg(const std::string& arg, EmuConfig* cfg) {
    if (!cfg || arg.rfind("--", 0) != 0) return false;
    const std::string body = arg.substr(2);
    const size_t eq = body.find('=');
    const std::string k = Lower(eq == std::string::npos ? body : body.substr(0, eq));
    const std::string v = (eq == std::string::npos) ? "1" : body.substr(eq + 1);

    if (k == "width") { ApplyKeyVal("width", v, cfg); return true; }
    if (k == "height") { ApplyKeyVal("height", v, cfg); return true; }
    if (k == "res") {
        const size_t x = v.find_first_of("xX");
        if (x != std::string::npos) {
            ApplyKeyVal("width", v.substr(0, x), cfg);
            ApplyKeyVal("height", v.substr(x + 1), cfg);
            return true;
        }
    }
    if (k == "render-scale") { ApplyKeyVal("render_scale", v, cfg); return true; }
    if (k == "fullscreen") { ApplyKeyVal("fullscreen", v, cfg); return true; }
    if (k == "vsync") { ApplyKeyVal("vsync", v, cfg); return true; }
    if (k == "fps-cap") { ApplyKeyVal("fps_cap", v, cfg); return true; }
    if (k == "stats-hud") { ApplyKeyVal("stats_hud", v, cfg); return true; }
    if (k == "no-hud") { cfg->stats_hud = false; return true; }
    if (k == "vram-mb") { ApplyKeyVal("vram_budget_mb", v, cfg); return true; }
    if (k == "ram-mb") { ApplyKeyVal("system_ram_budget_mb", v, cfg); return true; }
    if (k == "streaming-mb") { ApplyKeyVal("streaming_budget_mb", v, cfg); return true; }
    if (k == "quality") { ApplyKeyVal("quality", v, cfg); return true; }
    if (k == "texture-quality") { ApplyKeyVal("texture_quality", v, cfg); return true; }
    if (k == "shadow-quality") { ApplyKeyVal("shadow_quality", v, cfg); return true; }
    if (k == "anisotropy") { ApplyKeyVal("anisotropy", v, cfg); return true; }
    if (k == "upscaler") { ApplyKeyVal("upscaler", v, cfg); return true; }
    if (k == "dlss-fg") { ApplyKeyVal("dlss_fg_mult", v, cfg); return true; }
    if (k == "preload-shaders") { ApplyKeyVal("preload_shaders", v, cfg); return true; }
    if (k == "rt") { ApplyKeyVal("rt_enabled", v, cfg); return true; }
    if (k == "rt-reflections") { ApplyKeyVal("rt_reflections", v, cfg); return true; }
    if (k == "rt-gi") { ApplyKeyVal("rt_gi", v, cfg); return true; }
    if (k == "rt-shadows") { ApplyKeyVal("rt_shadows", v, cfg); return true; }
    if (k == "rt-bounces") { ApplyKeyVal("rt_bounces", v, cfg); return true; }
    if (k == "rt-rpp") { ApplyKeyVal("rt_rays_per_pixel", v, cfg); return true; }
    if (k == "control-scheme") { ApplyKeyVal("control_scheme", v, cfg); return true; }
    if (k == "controls") { ApplyKeyVal("controls_file", v, cfg); return true; }
    if (k == "mouse-capture") { ApplyKeyVal("mouse_capture", v, cfg); return true; }
    if (k == "mouse-sens") { ApplyKeyVal("mouse_sensitivity", v, cfg); return true; }
    if (k == "invert-y") { ApplyKeyVal("invert_y", v, cfg); return true; }
    if (k == "deadzone") { ApplyKeyVal("stick_deadzone", v, cfg); return true; }
    if (k == "setup-controls") { cfg->setup_controls_before_launch = ParseBool(v); return true; }
    if (k == "no-auto-controls") { cfg->auto_configure_controls = false; return true; }
    return false;
}

std::string FormatConfigSummary(const EmuConfig& cfg) {
    char buf[384]{};
    std::snprintf(
        buf, sizeof(buf),
        "%ux%u (scale=%.2f %s) fps_cap=%u | mem=%uMB vram=%uMB | qual=%s up=%s fg=%ux | RT=%s(b=%u) | ctrl=%s",
        cfg.width, cfg.height, cfg.render_scale,
        cfg.fullscreen ? "fullscreen" : "windowed",
        cfg.fps_cap,
        cfg.streaming_budget_mb, cfg.vram_budget_mb,
        QualityName(cfg.quality), cfg.upscaler.c_str(), cfg.dlss_fg_mult,
        cfg.rt_enabled ? "on" : "off", cfg.rt_bounces,
        cfg.control_scheme.c_str());
    return buf;
}

void SetActiveConfig(const EmuConfig& cfg) {
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    g_active_cfg = cfg;
}

EmuConfig GetActiveConfig() {
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    return g_active_cfg;
}

void SetActiveConfigIniPath(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    g_active_ini_path = path.empty() ? "xbsx_config.ini" : path;
}

std::string GetActiveConfigIniPath() {
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    return g_active_ini_path;
}

XbsxRuntimeSettings ToRuntimeSettingsAbi(const EmuConfig& cfg, uint32_t dxr_tier) {
    XbsxRuntimeSettings s{};
    s.width = cfg.width;
    s.height = cfg.height;
    s.fps_cap = cfg.fps_cap;
    s.vsync = cfg.vsync ? 1u : 0u;
    s.fullscreen = cfg.fullscreen ? 1u : 0u;
    s.stats_hud = cfg.stats_hud ? 1u : 0u;
    s.vram_budget_mb = cfg.vram_budget_mb;
    s.streaming_budget_mb = cfg.streaming_budget_mb;
    s.quality_level = static_cast<uint32_t>(cfg.quality);
    s.rt_enabled = cfg.rt_enabled ? 1u : 0u;
    s.rt_bounces = cfg.rt_bounces;
    s.dxr_tier_supported = dxr_tier;
    s.render_scale = cfg.render_scale;
    s.mouse_sensitivity = cfg.mouse_sensitivity;
    std::snprintf(s.upscaler, sizeof(s.upscaler), "%s", cfg.upscaler.c_str());
    std::snprintf(s.control_scheme, sizeof(s.control_scheme), "%s", cfg.control_scheme.c_str());
    return s;
}

} // namespace platform

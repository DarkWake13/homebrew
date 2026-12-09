// runner/xbsx_run.cpp — Clean-room CLI runner & Americas Launcher compatible entrypoint.
// Supports `xbsx_run run "<gameExe>" --execute [flags...]` as well as direct invocation.
#include "loader/loader.h"
#include "platform/emu_config.h"
#include "platform/hle_input.h"
#include "vfs/vfs.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

void PrintUsage(const char* argv0) {
    std::printf(
        "Usage: %s [run] <exe_or_game_dir> [options]\n\n"
        "Launcher & VFS:\n"
        "  --execute                   Americas Launcher no-op launch verb\n"
        "  --game-dir=<dir>            Mount G:\\ at unpacked game folder\n"
        "  --mount-g=<dir>             Mount G:\\ title root at host <dir>\n"
        "  --mount-d=<dir>             Mount D:\\ DLC/shaders root at host <dir>\n"
        "  --mount-s=<dir>             Mount S:\\ save root at host <dir>\n"
        "  --log-dir=<dir>             Observability output dir (default: xbsx-logs)\n"
        "  --pso-cache=<dir>           Disk DXIL shader cache dir (default: pso-cache)\n"
        "  --config=<ini>              Load settings INI (default: xbsx_config.ini if present)\n"
        "  --save-config=<ini>         Write resolved settings to INI before running\n"
        "  --show-config               Print resolved settings & exit without launching\n\n"
        "Display, Quality, Memory & Ray Tracing:\n"
        "  --width=<px> --height=<px>  Render resolution (or --res=WxH, default 2560x1440)\n"
        "  --render-scale=<f>          Internal render scale multiplier (0.25..2.0)\n"
        "  --fullscreen[=0|1]          Borderless fullscreen toggle\n"
        "  --vsync[=0|1]               VSync toggle\n"
        "  --fps-cap=<N>               Frame rate limit (0 = uncapped)\n"
        "  --stats-hud[=0|1] | --no-hud Toggle on-GPU telemetry HUD\n"
        "  --vram-mb=<N>               Target VRAM budget (MiB)\n"
        "  --streaming-mb=<N>          Unified residency / streaming arena budget (MiB)\n"
        "  --quality=<low|med|high|ultra> | --upscaler=<none|fsr2|dlss> | --dlss-fg=<1..6>\n"
        "  --rt=<0|1> | --rt-bounces=<1..8> | --rt-rpp=<1..16> | --rt-gi=<0|1>\n\n"
        "Controls & Auto-Config:\n"
        "  --setup-controls            Run pre-launch interactive control remapper\n"
        "  --control-scheme=<auto|kbm|gamepad>\n"
        "  --controls=<controls.ini>   Path to controls.ini mapping file\n"
        "  --mouse-capture[=0|1] | --mouse-sens=<f> | --invert-y[=0|1] | --deadzone=<f>\n",
        argv0 ? argv0 : "xbsx_run");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage(argc > 0 ? argv[0] : "xbsx_run");
        return 1;
    }

    loader::LoadOptions opts{};
    opts.log_dir = "xbsx-logs";
    opts.pso_cache_dir = "pso-cache";

    platform::EmuConfig cfg;
    std::string explicit_config_path;
    std::string first_non_flag_path;
    std::string save_config_path;
    bool show_only = false;

    // First pass: find explicit --config= and target EXE/folder for config auto-discovery
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--config=", 0) == 0) {
            explicit_config_path = arg.substr(9);
        } else if (arg == "run" && first_non_flag_path.empty()) {
            continue;
        } else if (arg.rfind("--", 0) != 0 && first_non_flag_path.empty()) {
            first_non_flag_path = arg;
        }
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    if (!explicit_config_path.empty()) {
        platform::LoadConfigIni(explicit_config_path, &cfg);
    } else {
        if (!first_non_flag_path.empty()) {
            const fs::path target_dir = fs::is_directory(first_non_flag_path, ec)
                                            ? fs::path(first_non_flag_path)
                                            : fs::path(first_non_flag_path).parent_path();
            const fs::path game_ini = target_dir / "xbsx_config.ini";
            if (!target_dir.empty() && fs::exists(game_ini, ec)) {
                platform::LoadConfigIni(game_ini.string(), &cfg);
            }
        }
        if (fs::exists("xbsx_config.ini", ec)) {
            platform::LoadConfigIni("xbsx_config.ini", &cfg);
        }
    }
    platform::ApplyEnvironmentConfig(&cfg);

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "run" && opts.game_dir.empty()) {
            continue;  // Americas Launcher runner verb
        } else if (arg == "--execute") {
            continue;  // Americas Launcher execution verb
        } else if (arg.rfind("--console=", 0) == 0 || (arg == "--console" && i + 1 < argc)) {
            const std::string val = (arg == "--console") ? argv[++i] : arg.substr(10);
            if (val == "series-s" || val == "s") {
                if (cfg.streaming_budget_mb > 1024) cfg.streaming_budget_mb = 1024;
                if (cfg.width == 2560 && cfg.height == 1440) {
                    cfg.width = 1920;
                    cfg.height = 1080;
                }
            }
        } else if (arg == "-h" || arg == "--help") {
            PrintUsage(argv[0]);
            return 0;
        } else if (arg == "--show-config") {
            show_only = true;
        } else if (arg.rfind("--config=", 0) == 0) {
            continue;
        } else if (arg.rfind("--save-config=", 0) == 0) {
            save_config_path = arg.substr(14);
        } else if (arg.rfind("--log-dir=", 0) == 0) {
            opts.log_dir = arg.substr(10);
        } else if (arg.rfind("--pso-cache=", 0) == 0) {
            opts.pso_cache_dir = arg.substr(12);
        } else if (arg.rfind("--game-dir=", 0) == 0 || arg.rfind("--mount-g=", 0) == 0) {
            const std::string d = arg.substr(arg.find('=') + 1);
            vfs::AddMount({"G:\\", d, vfs::Mount::ReadOnlyBase});
        } else if (arg.rfind("--mount-d=", 0) == 0) {
            vfs::AddMount({"D:\\", arg.substr(10), vfs::Mount::ReadOnlyBase});
        } else if (arg.rfind("--mount-s=", 0) == 0) {
            vfs::AddMount({"S:\\", arg.substr(10), vfs::Mount::WritableOverlay});
        } else if (platform::ApplyConfigCliArg(arg, &cfg)) {
            continue;
        } else if (arg.rfind("--", 0) != 0 && opts.game_dir.empty()) {
            opts.game_dir = arg;
            opts.cmdline = "\"" + arg + "\"";
        } else {
            if (opts.cmdline.empty()) opts.cmdline = "\"guest.exe\"";
            opts.cmdline += ' ';
            opts.cmdline += arg;
        }
    }

    if (cfg.setup_controls_before_launch) {
        const std::string cpath = cfg.controls_file.empty() ? "controls.ini" : cfg.controls_file;
        platform::RunInteractiveControlSetup(cpath, &cfg);
    }

    platform::SetActiveConfig(cfg);
    platform::SetActiveConfigIniPath(!explicit_config_path.empty() ? explicit_config_path : "xbsx_config.ini");
    if (!save_config_path.empty()) {
        platform::SetActiveConfigIniPath(save_config_path);
        platform::SaveConfigIni(save_config_path, cfg);
    }

    std::printf("[xbsx_run] config: %s\n", platform::FormatConfigSummary(cfg).c_str());
    std::fflush(stdout);
    if (show_only) {
        std::fflush(stdout);
        return 0;
    }

    if (opts.game_dir.empty()) {
        PrintUsage(argv[0]);
        return 1;
    }

    if (opts.cmdline.empty()) opts.cmdline = opts.game_dir;
    const int rc = loader::LoadAndRun(opts);
    std::printf("[xbsx_run] exited with code %d (logs: %s/session.jsonl)\n",
                rc, opts.log_dir.c_str());
    std::fflush(stdout);
    std::fflush(stderr);
    if (rc != 0) {
        std::_Exit(rc);
    }
    return rc;
}

// platform/hle_input.h — Clean-room Xbox controller + Keyboard/Mouse remapper,
// controls.ini persistence, pre-launch auto-detection & interactive configurator,
// and GameInput / XInput HLE exports.
#pragma once

#include "platform/emu_config.h"
#include "platform/xbsx_abi.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace platform {

struct ControlProfile {
    std::string scheme = "auto";  // auto | kbm | gamepad
    float       mouse_sensitivity = 1.0f;
    bool        invert_y = false;
    float       deadzone = 0.15f;
    // Action name (e.g. "BTN_A", "MOVE_UP") -> Win32 virtual-key code
    std::unordered_map<std::string, uint32_t> bindings;
};

ControlProfile DefaultControlProfile();
bool LoadControlsIni(const std::string& path, ControlProfile* out);
bool SaveControlsIni(const std::string& path, const ControlProfile& prof);

// Inspect physical controllers, game_dir configs, and game PE imports to choose
// and persist an initial controls profile before the game enters main.
ControlProfile AutoConfigureControls(const std::string& game_dir,
                                     const std::vector<std::string>& import_modules,
                                     const std::string& controls_path,
                                     EmuConfig* cfg);

// Pre-launch console interactive key/scheme configurator (--setup-controls).
bool RunInteractiveControlSetup(const std::string& controls_path, EmuConfig* cfg);

void SetActiveControlProfile(const ControlProfile& prof);
ControlProfile GetActiveControlProfile();

// Window/raw-input hooks feed relative mouse movement & focus into virtual right stick.
void FeedInputMouseDelta(int32_t dx, int32_t dy);
void SetSyntheticKeyState(uint32_t vk, bool down);
void ClearSyntheticKeyStates();

// Poll merged physical XInput + KB+M mapped virtual Xbox controller state.
bool PollMergedGamepadState(uint32_t port, XbsxGamepadState* out);

void RegisterInputShims();
void ShutdownInputShims();

} // namespace platform

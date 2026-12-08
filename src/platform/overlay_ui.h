// platform/overlay_ui.h — In-game F9 Monitor Panel + F10 Emulator Settings UI.
// Works across both d3d12_xs SwapChain windows and native DXGI/D3D12 game windows.
#pragma once

#include <cstdint>

namespace platform {
namespace overlay {

void Init();
void Shutdown();

// Associate the active game/swapchain window and tell the overlay whether d3d12_xs
// already renders an on-GPU HLSL HUD into its own backbuffers.
void SetTargetGameWindow(void* hwnd, bool d3d12xs_gpu_hud_active);

bool IsMonitorVisible();
void SetMonitorVisible(bool vis);
void ToggleMonitor();

bool IsSettingsVisible();
void SetSettingsVisible(bool vis);
void ToggleSettings();

} // namespace overlay
} // namespace platform

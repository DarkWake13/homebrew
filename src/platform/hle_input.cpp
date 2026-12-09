// platform/hle_input.cpp — GameInput + XInput + Keyboard/Mouse remapping layer.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#include <GameInput.h>

#include "platform/hle_input.h"
#include "platform/hle_registry.h"
#include "observability/trace.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace platform {
namespace {

std::mutex                    g_in_mu;
ControlProfile                g_profile = DefaultControlProfile();
std::atomic<uint32_t>         g_packet{1};
std::atomic<int32_t>          g_mouse_dx{0};
std::atomic<int32_t>          g_mouse_dy{0};
std::unordered_map<uint32_t, bool> g_synth_keys;

// Dynamically resolved host XInput (no static link dependency)
using PfnXInputGetState = DWORD (WINAPI*)(DWORD, XINPUT_STATE*);
using PfnXInputSetState = DWORD (WINAPI*)(DWORD, XINPUT_VIBRATION*);
using PfnXInputGetCaps  = DWORD (WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
using PfnXInputGetBat   = DWORD (WINAPI*)(DWORD, BYTE, XINPUT_BATTERY_INFORMATION*);

HMODULE           g_host_xi = nullptr;
PfnXInputGetState g_xi_get_state = nullptr;
PfnXInputSetState g_xi_set_state = nullptr;
PfnXInputGetCaps  g_xi_get_caps = nullptr;
PfnXInputGetBat   g_xi_get_bat = nullptr;

void EnsureHostXInput() {
    if (g_xi_get_state || g_host_xi) return;
    for (const char* dll : {"xinput1_4.dll", "xinput9_1_0.dll", "xinput1_3.dll"}) {
        g_host_xi = ::LoadLibraryA(dll);
        if (g_host_xi) break;
    }
    if (!g_host_xi) return;
    g_xi_get_state = reinterpret_cast<PfnXInputGetState>(::GetProcAddress(g_host_xi, "XInputGetState"));
    g_xi_set_state = reinterpret_cast<PfnXInputSetState>(::GetProcAddress(g_host_xi, "XInputSetState"));
    g_xi_get_caps  = reinterpret_cast<PfnXInputGetCaps>(::GetProcAddress(g_host_xi, "XInputGetCapabilities"));
    g_xi_get_bat   = reinterpret_cast<PfnXInputGetBat>(::GetProcAddress(g_host_xi, "XInputGetBatteryInformation"));
}

std::string Upper(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::string Lower(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string Trim(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && (sv[a] == ' ' || sv[a] == '\t' || sv[a] == '\r' || sv[a] == '\n')) ++a;
    size_t b = sv.size();
    while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t' || sv[b - 1] == '\r' || sv[b - 1] == '\n')) --b;
    return std::string(sv.substr(a, b - a));
}

struct VkEntry { const char* name; uint32_t vk; };
constexpr VkEntry kVkTable[] = {
    {"LMB", VK_LBUTTON}, {"RMB", VK_RBUTTON}, {"MMB", VK_MBUTTON},
    {"BACK", VK_BACK}, {"TAB", VK_TAB}, {"ENTER", VK_RETURN}, {"RETURN", VK_RETURN},
    {"LSHIFT", VK_LSHIFT}, {"RSHIFT", VK_RSHIFT}, {"SHIFT", VK_SHIFT},
    {"LCTRL", VK_LCONTROL}, {"RCTRL", VK_RCONTROL}, {"CTRL", VK_CONTROL},
    {"LALT", VK_LMENU}, {"ALT", VK_MENU}, {"ESC", VK_ESCAPE},
    {"SPACE", VK_SPACE}, {"LEFT", VK_LEFT}, {"UP", VK_UP},
    {"RIGHT", VK_RIGHT}, {"DOWN", VK_DOWN},
    {"0", '0'}, {"1", '1'}, {"2", '2'}, {"3", '3'}, {"4", '4'},
    {"5", '5'}, {"6", '6'}, {"7", '7'}, {"8", '8'}, {"9", '9'},
    {"A", 'A'}, {"B", 'B'}, {"C", 'C'}, {"D", 'D'}, {"E", 'E'}, {"F", 'F'},
    {"G", 'G'}, {"H", 'H'}, {"I", 'I'}, {"J", 'J'}, {"K", 'K'}, {"L", 'L'},
    {"M", 'M'}, {"N", 'N'}, {"O", 'O'}, {"P", 'P'}, {"Q", 'Q'}, {"R", 'R'},
    {"S", 'S'}, {"T", 'T'}, {"U", 'U'}, {"V", 'V'}, {"W", 'W'}, {"X", 'X'},
    {"Y", 'Y'}, {"Z", 'Z'}, {"CAPS", VK_CAPITAL},
    {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4},
    {"F5", VK_F5}, {"F6", VK_F6}, {"F7", VK_F7}, {"F8", VK_F8},
    {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
};

uint32_t ParseVkName(const std::string& tok) {
    const std::string u = Upper(Trim(tok));
    for (const auto& e : kVkTable) {
        if (u == e.name) return e.vk;
    }
    if (u.rfind("0X", 0) == 0) {
        return static_cast<uint32_t>(std::strtoul(u.c_str(), nullptr, 16));
    }
    return 0;
}

std::string VkToName(uint32_t vk) {
    for (const auto& e : kVkTable) {
        if (e.vk == vk) return e.name;
    }
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "0x%X", vk);
    return buf;
}

bool IsKeyPressed(uint32_t vk) {
    if (vk == 0) return false;
    {
        std::lock_guard<std::mutex> lk(g_in_mu);
        auto it = g_synth_keys.find(vk);
        if (it != g_synth_keys.end()) return it->second;
    }
    return (::GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
}

int16_t FloatToAxis(float v) {
    v = std::clamp(v, -1.0f, 1.0f);
    return static_cast<int16_t>(v * 32767.0f);
}

int16_t ApplyDeadzone(int16_t raw, float dz) {
    const float n = static_cast<float>(raw) / 32767.0f;
    if (std::fabsf(n) < dz) return 0;
    const float s = (std::fabsf(n) - dz) / (1.0f - dz);
    return FloatToAxis(n < 0.0f ? -s : s);
}

// ============================================================================
// Clean-room IGameInput / IGameInputReading COM implementation
// ============================================================================

class HleGameInputReading final : public IGameInputReading {
public:
    HleGameInputReading(XbsxGamepadState pad, uint64_t ts_us, uint64_t seq)
        : pad_(pad), ts_us_(ts_us), seq_(seq) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInputReading)) {
            *ppvObj = this;
            AddRef();
            return S_OK;
        }
        *ppvObj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    GameInputKind STDMETHODCALLTYPE GetInputKind() override {
        return GameInputKindGamepad | GameInputKindKeyboard | GameInputKindMouse;
    }
    uint64_t STDMETHODCALLTYPE GetSequenceNumber(GameInputKind) override { return seq_; }
    uint64_t STDMETHODCALLTYPE GetTimestamp() override { return ts_us_; }
    void STDMETHODCALLTYPE GetDevice(IGameInputDevice** device) override {
        if (device) *device = nullptr;
    }
    bool STDMETHODCALLTYPE GetRawReport(IGameInputRawDeviceReport** report) override {
        if (report) *report = nullptr;
        return false;
    }
    uint32_t STDMETHODCALLTYPE GetControllerAxisCount() override { return 6; }
    uint32_t STDMETHODCALLTYPE GetControllerAxisState(uint32_t n, float* a) override {
        if (!a || n == 0) return 0;
        const float vals[6] = {
            pad_.thumb_lx / 32767.0f, pad_.thumb_ly / 32767.0f,
            pad_.thumb_rx / 32767.0f, pad_.thumb_ry / 32767.0f,
            pad_.left_trigger / 255.0f, pad_.right_trigger / 255.0f
        };
        const uint32_t c = (n < 6u) ? n : 6u;
        std::memcpy(a, vals, c * sizeof(float));
        return c;
    }
    uint32_t STDMETHODCALLTYPE GetControllerButtonCount() override { return 14; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonState(uint32_t, bool*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchState(uint32_t, GameInputSwitchPosition*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetKeyCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetKeyState(uint32_t, GameInputKeyState*) override { return 0; }
    bool STDMETHODCALLTYPE GetMouseState(GameInputMouseState* state) override {
        if (!state) return false;
        std::memset(state, 0, sizeof(*state));
        return true;
    }
    uint32_t STDMETHODCALLTYPE GetTouchCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetTouchState(uint32_t, GameInputTouchState*) override { return 0; }
    bool STDMETHODCALLTYPE GetMotionState(GameInputMotionState*) override { return false; }
    bool STDMETHODCALLTYPE GetArcadeStickState(GameInputArcadeStickState*) override { return false; }
    bool STDMETHODCALLTYPE GetFlightStickState(GameInputFlightStickState*) override { return false; }
    bool STDMETHODCALLTYPE GetGamepadState(GameInputGamepadState* st) override {
        if (!st) return false;
        std::memset(st, 0, sizeof(*st));
        uint32_t btns = GameInputGamepadNone;
        if (pad_.buttons & XBSX_BTN_MENU)       btns |= GameInputGamepadMenu;
        if (pad_.buttons & XBSX_BTN_VIEW)       btns |= GameInputGamepadView;
        if (pad_.buttons & XBSX_BTN_A)          btns |= GameInputGamepadA;
        if (pad_.buttons & XBSX_BTN_B)          btns |= GameInputGamepadB;
        if (pad_.buttons & XBSX_BTN_X)          btns |= GameInputGamepadX;
        if (pad_.buttons & XBSX_BTN_Y)          btns |= GameInputGamepadY;
        if (pad_.buttons & XBSX_BTN_DPAD_UP)    btns |= GameInputGamepadDPadUp;
        if (pad_.buttons & XBSX_BTN_DPAD_DOWN)  btns |= GameInputGamepadDPadDown;
        if (pad_.buttons & XBSX_BTN_DPAD_LEFT)  btns |= GameInputGamepadDPadLeft;
        if (pad_.buttons & XBSX_BTN_DPAD_RIGHT) btns |= GameInputGamepadDPadRight;
        if (pad_.buttons & XBSX_BTN_LB)         btns |= GameInputGamepadLeftShoulder;
        if (pad_.buttons & XBSX_BTN_RB)         btns |= GameInputGamepadRightShoulder;
        if (pad_.buttons & XBSX_BTN_LS)         btns |= GameInputGamepadLeftThumbstick;
        if (pad_.buttons & XBSX_BTN_RS)         btns |= GameInputGamepadRightThumbstick;
        st->buttons = static_cast<GameInputGamepadButtons>(btns);
        st->leftTrigger = static_cast<float>(pad_.left_trigger) / 255.0f;
        st->rightTrigger = static_cast<float>(pad_.right_trigger) / 255.0f;
        st->leftThumbstickX = static_cast<float>(pad_.thumb_lx) / 32767.0f;
        st->leftThumbstickY = static_cast<float>(pad_.thumb_ly) / 32767.0f;
        st->rightThumbstickX = static_cast<float>(pad_.thumb_rx) / 32767.0f;
        st->rightThumbstickY = static_cast<float>(pad_.thumb_ry) / 32767.0f;
        return true;
    }
    bool STDMETHODCALLTYPE GetRacingWheelState(GameInputRacingWheelState*) override { return false; }
    bool STDMETHODCALLTYPE GetUiNavigationState(GameInputUiNavigationState*) override { return false; }

private:
    std::atomic<ULONG> ref_{1};
    XbsxGamepadState   pad_{};
    uint64_t           ts_us_ = 0;
    uint64_t           seq_ = 0;
};

class HleGameInput final : public IGameInput {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInput)) {
            *ppvObj = this;
            AddRef();
            return S_OK;
        }
        OBS_WARN("input",
                 "IGameInput::QueryInterface unknown {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
                 static_cast<unsigned long>(riid.Data1), riid.Data2, riid.Data3,
                 riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3],
                 riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7]);
        *ppvObj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    uint64_t STDMETHODCALLTYPE GetCurrentTimestamp() override {
        LARGE_INTEGER pc{}, fq{};
        ::QueryPerformanceCounter(&pc);
        ::QueryPerformanceFrequency(&fq);
        return fq.QuadPart ? static_cast<uint64_t>(pc.QuadPart * 1000000ULL / fq.QuadPart) : 0ULL;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentReading(GameInputKind kind, IGameInputDevice*,
                                                IGameInputReading** reading) override {
        (void)kind;
        if (!reading) return E_POINTER;
        XbsxGamepadState st{};
        PollMergedGamepadState(0, &st);
        *reading = new HleGameInputReading(st, GetCurrentTimestamp(), st.packet_number);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNextReading(IGameInputReading*, GameInputKind, IGameInputDevice*,
                                             IGameInputReading** r) override {
        if (r) *r = nullptr;
        return GAMEINPUT_E_READING_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE GetPreviousReading(IGameInputReading*, GameInputKind, IGameInputDevice*,
                                                 IGameInputReading** r) override {
        if (r) *r = nullptr;
        return GAMEINPUT_E_READING_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE GetTemporalReading(uint64_t, IGameInputDevice*, IGameInputReading** r) override {
        if (r) *r = nullptr;
        return GAMEINPUT_E_READING_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE RegisterReadingCallback(IGameInputDevice*, GameInputKind kind, float, void*,
                                                      GameInputReadingCallback,
                                                      GameInputCallbackToken* tok) override {
        OBS_INFO("input", "IGameInput::RegisterReadingCallback(kind=0x%x)", static_cast<unsigned>(kind));
        if (tok) *tok = ++next_tok_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterDeviceCallback(IGameInputDevice*, GameInputKind kind, GameInputDeviceStatus status,
                                                     GameInputEnumerationKind enum_kind, void* ctx,
                                                     GameInputDeviceCallback cb,
                                                     GameInputCallbackToken* tok) override {
        (void)ctx; (void)cb;
        OBS_INFO("input", "IGameInput::RegisterDeviceCallback(kind=0x%x, status=0x%x, enum=%d, cb=%p)",
                 static_cast<unsigned>(kind), static_cast<unsigned>(status),
                 static_cast<int>(enum_kind), reinterpret_cast<void*>(cb));
        if (tok) *tok = ++next_tok_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterSystemButtonCallback(IGameInputDevice*, GameInputSystemButtons, void*,
                                                           GameInputSystemButtonCallback,
                                                           GameInputCallbackToken* tok) override {
        OBS_INFO("input", "IGameInput::RegisterSystemButtonCallback");
        if (tok) *tok = ++next_tok_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterKeyboardLayoutCallback(IGameInputDevice*, void*,
                                                             GameInputKeyboardLayoutCallback,
                                                             GameInputCallbackToken* tok) override {
        OBS_INFO("input", "IGameInput::RegisterKeyboardLayoutCallback");
        if (tok) *tok = ++next_tok_;
        return S_OK;
    }
    void STDMETHODCALLTYPE StopCallback(GameInputCallbackToken) override {}
    bool STDMETHODCALLTYPE UnregisterCallback(GameInputCallbackToken, uint64_t) override { return true; }
    HRESULT STDMETHODCALLTYPE CreateDispatcher(IGameInputDispatcher** d) override {
        OBS_WARN("input", "IGameInput::CreateDispatcher called (returning E_NOTIMPL)");
        if (d) *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateAggregateDevice(GameInputKind, IGameInputDevice** d) override {
        if (d) *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromId(APP_LOCAL_DEVICE_ID const*, IGameInputDevice** d) override {
        if (d) *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromObject(IUnknown*, IGameInputDevice** d) override {
        if (d) *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformHandle(HANDLE, IGameInputDevice** d) override {
        if (d) *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformString(LPCWSTR, IGameInputDevice** d) override {
        if (d) *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EnableOemDeviceSupport(uint16_t, uint16_t, uint8_t, uint8_t) override {
        return S_OK;
    }
    void STDMETHODCALLTYPE SetFocusPolicy(GameInputFocusPolicy) override {}

private:
    std::atomic<ULONG>    ref_{1};
    std::atomic<uint64_t> next_tok_{1};
};

// ============================================================================
// Exported HLE C functions for gameinput.dll, xinput1_4.dll, xinput9_1_0.dll
// ============================================================================

HRESULT WINAPI Hle_GameInputCreate(IGameInput** gameInput) {
    if (!gameInput) return E_POINTER;
    *gameInput = new HleGameInput();
    OBS_INFO("input", "HLE GameInputCreate -> clean-room IGameInput ready");
    return S_OK;
}

DWORD WINAPI Hle_XInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState) {
    if (!pState) return ERROR_BAD_ARGUMENTS;
    XbsxGamepadState g{};
    if (!PollMergedGamepadState(dwUserIndex, &g) || !g.connected) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    pState->dwPacketNumber = g.packet_number;
    pState->Gamepad.wButtons = g.buttons;
    pState->Gamepad.bLeftTrigger = g.left_trigger;
    pState->Gamepad.bRightTrigger = g.right_trigger;
    pState->Gamepad.sThumbLX = g.thumb_lx;
    pState->Gamepad.sThumbLY = g.thumb_ly;
    pState->Gamepad.sThumbRX = g.thumb_rx;
    pState->Gamepad.sThumbRY = g.thumb_ry;
    return ERROR_SUCCESS;
}

DWORD WINAPI Hle_XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION* pVib) {
    EnsureHostXInput();
    if (g_xi_set_state && dwUserIndex < 4 && pVib) {
        return g_xi_set_state(dwUserIndex, pVib);
    }
    return (dwUserIndex == 0) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI Hle_XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags, XINPUT_CAPABILITIES* pCaps) {
    if (!pCaps) return ERROR_BAD_ARGUMENTS;
    EnsureHostXInput();
    if (g_xi_get_caps && g_xi_get_caps(dwUserIndex, dwFlags, pCaps) == ERROR_SUCCESS) {
        return ERROR_SUCCESS;
    }
    if (dwUserIndex != 0) return ERROR_DEVICE_NOT_CONNECTED;
    std::memset(pCaps, 0, sizeof(*pCaps));
    pCaps->Type = XINPUT_DEVTYPE_GAMEPAD;
    pCaps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    pCaps->Gamepad.wButtons = 0xF3FF;
    pCaps->Gamepad.bLeftTrigger = 0xFF;
    pCaps->Gamepad.bRightTrigger = 0xFF;
    return ERROR_SUCCESS;
}

DWORD WINAPI Hle_XInputGetBatteryInformation(DWORD dwUserIndex, BYTE devType, XINPUT_BATTERY_INFORMATION* pBat) {
    if (!pBat) return ERROR_BAD_ARGUMENTS;
    EnsureHostXInput();
    if (g_xi_get_bat && g_xi_get_bat(dwUserIndex, devType, pBat) == ERROR_SUCCESS) {
        return ERROR_SUCCESS;
    }
    if (dwUserIndex != 0) return ERROR_DEVICE_NOT_CONNECTED;
    pBat->BatteryType = BATTERY_TYPE_WIRED;
    pBat->BatteryLevel = BATTERY_LEVEL_FULL;
    return ERROR_SUCCESS;
}

void WINAPI Hle_XInputEnable(BOOL enable) {
    (void)enable;
}

BOOL WINAPI Hle_XbsxGetGamepadState(uint32_t port, XbsxGamepadState* out) {
    return PollMergedGamepadState(port, out) ? TRUE : FALSE;
}

} // namespace

ControlProfile DefaultControlProfile() {
    ControlProfile p;
    // Public GTA VI Default Xbox Series X|S <-> GTA V Default PC KB+M layout
    p.bindings = {
        {"MOVE_UP", 'W'},      {"MOVE_DOWN", 'S'},   {"MOVE_LEFT", 'A'},  {"MOVE_RIGHT", 'D'},
        {"LOOK_UP", VK_UP},    {"LOOK_DOWN", VK_DOWN}, {"LOOK_LEFT", VK_LEFT}, {"LOOK_RIGHT", VK_RIGHT},
        {"BTN_A", VK_SPACE},     // Jump / Handbrake
        {"BTN_B", VK_LCONTROL},  // Crouch / Stealth (GTA VI Default B)
        {"BTN_X", 'R'},          // Reload / Melee
        {"BTN_Y", 'F'},          // Enter / Exit Vehicle
        {"BTN_LB", VK_TAB},      // Weapon Wheel
        {"BTN_RB", 'Q'},         // Take Cover
        {"BTN_LT", VK_RBUTTON},  // Aim / Brake-Reverse
        {"BTN_RT", VK_LBUTTON},  // Fire / Accelerate
        {"BTN_LS", VK_LSHIFT},   // Sprint (GTA VI Default LS) / Horn
        {"BTN_RS", 'C'},         // Look Behind
        {"BTN_MENU", 'P'},       // Pause / Map
        {"BTN_VIEW", 'V'},       // Cycle Camera View
        {"DPAD_UP", 'T'},        // Phone / Up
        {"DPAD_DOWN", 'Z'},      // Expand Radar / Down
        {"DPAD_LEFT", 'G'},      // Radio / Grenade / Left
        {"DPAD_RIGHT", 'E'},     // Context Interact / Right
    };
    return p;
}

bool LoadControlsIni(const std::string& path, ControlProfile* out) {
    if (!out) return false;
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
        const std::string k = Upper(Trim(std::string_view(t).substr(0, eq)));
        const std::string v = Trim(std::string_view(t).substr(eq + 1));
        if (k == "SCHEME") out->scheme = Lower(v);
        else if (k == "MOUSE_SENSITIVITY") out->mouse_sensitivity = std::clamp(std::strtof(v.c_str(), nullptr), 0.05f, 10.0f);
        else if (k == "INVERT_Y") out->invert_y = (v == "1" || Lower(v) == "true" || Lower(v) == "on");
        else if (k == "DEADZONE") out->deadzone = std::clamp(std::strtof(v.c_str(), nullptr), 0.0f, 0.5f);
        else if (uint32_t vk = ParseVkName(v)) out->bindings[k] = vk;
    }
    return true;
}

bool SaveControlsIni(const std::string& path, const ControlProfile& prof) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f << "# Clean-room GTA VI Xbox Default <-> GTA V PC KB+M Mapping (Americas Launcher controls.ini compatible)\n\n"
      << "[Profile]\n"
      << "scheme=" << prof.scheme << "\n"
      << "mouse_sensitivity=" << prof.mouse_sensitivity << "\n"
      << "invert_y=" << (prof.invert_y ? 1 : 0) << "\n"
      << "deadzone=" << prof.deadzone << "\n\n"
      << "[Bindings]\n";
    static const char* const kOrder[] = {
        "MOVE_UP", "MOVE_DOWN", "MOVE_LEFT", "MOVE_RIGHT",
        "LOOK_UP", "LOOK_DOWN", "LOOK_LEFT", "LOOK_RIGHT",
        "BTN_A", "BTN_B", "BTN_X", "BTN_Y",
        "BTN_LB", "BTN_RB", "BTN_LT", "BTN_RT",
        "BTN_LS", "BTN_RS", "BTN_MENU", "BTN_VIEW",
        "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT",
    };
    for (const char* act : kOrder) {
        auto it = prof.bindings.find(act);
        if (it != prof.bindings.end()) {
            f << act << "=" << VkToName(it->second) << "\n";
        }
    }
    return static_cast<bool>(f);
}

ControlProfile AutoConfigureControls(const std::string& game_dir,
                                     const std::vector<std::string>& import_modules,
                                     const std::string& controls_path,
                                     EmuConfig* cfg) {
    ControlProfile prof = DefaultControlProfile();
    namespace fs = std::filesystem;
    std::error_code ec;

    // 1) Check existing controls.ini (explicit path first, then inside game_dir)
    bool loaded_existing = LoadControlsIni(controls_path, &prof);
    if (!loaded_existing && !game_dir.empty()) {
        const fs::path gd_ctrl = fs::path(game_dir) / "controls.ini";
        loaded_existing = LoadControlsIni(gd_ctrl.string(), &prof);
    }

    // 2) Probe physical Xbox controllers on XInput ports 0..3
    EnsureHostXInput();
    int connected_pads = 0;
    if (g_xi_get_state) {
        for (DWORD p = 0; p < 4; ++p) {
            XINPUT_STATE xs{};
            if (g_xi_get_state(p, &xs) == ERROR_SUCCESS) ++connected_pads;
        }
    }

    // 3) Inspect PE input imports cleanly (no game-specific signatures)
    bool uses_gameinput = false, uses_xinput = false, uses_user32 = false;
    for (const auto& mod : import_modules) {
        const std::string m = Lower(mod);
        if (m.find("gameinput") != std::string::npos) uses_gameinput = true;
        if (m.find("xinput") != std::string::npos) uses_xinput = true;
        if (m.find("user32") != std::string::npos) uses_user32 = true;
    }

    if (cfg) {
        if (!cfg->control_scheme.empty() && cfg->control_scheme != "auto") {
            prof.scheme = cfg->control_scheme;
        } else if (!loaded_existing) {
            prof.scheme = (connected_pads > 0) ? "gamepad" : "auto";
        }
        prof.mouse_sensitivity = cfg->mouse_sensitivity;
        prof.invert_y = cfg->invert_y;
        prof.deadzone = cfg->stick_deadzone;
        cfg->control_scheme = prof.scheme;
    }

    if (!loaded_existing && !controls_path.empty() && (!cfg || cfg->auto_configure_controls)) {
        SaveControlsIni(controls_path, prof);
    }

    SetActiveControlProfile(prof);
    OBS_INFO("input",
             "controls configured (%s): physical_pads=%d imports(gi=%d xi=%d u32=%d) ini=%s",
             prof.scheme.c_str(), connected_pads, uses_gameinput ? 1 : 0,
             uses_xinput ? 1 : 0, uses_user32 ? 1 : 0, controls_path.c_str());
    return prof;
}

bool RunInteractiveControlSetup(const std::string& controls_path, EmuConfig* cfg) {
    ControlProfile prof = DefaultControlProfile();
    LoadControlsIni(controls_path, &prof);
    if (cfg) {
        if (cfg->control_scheme != "auto") prof.scheme = cfg->control_scheme;
        prof.mouse_sensitivity = cfg->mouse_sensitivity;
        prof.invert_y = cfg->invert_y;
        prof.deadzone = cfg->stick_deadzone;
    }

    std::printf("\n=== XBSX Pre-Launch Control Setup (%s) ===\n", controls_path.c_str());
    std::printf("  Active scheme : %s (1=auto [KB+M+Pad], 2=kbm, 3=gamepad)\n", prof.scheme.c_str());
    std::printf("  Mouse sens    : %.2f | Invert Y: %s | Deadzone: %.2f\n",
                prof.mouse_sensitivity, prof.invert_y ? "yes" : "no", prof.deadzone);
    std::printf("  Default keys  : Move=WASD Look=Arrows/Mouse A=%s B=%s X=%s Y=%s LT=%s RT=%s\n",
                VkToName(prof.bindings["BTN_A"]).c_str(),
                VkToName(prof.bindings["BTN_B"]).c_str(),
                VkToName(prof.bindings["BTN_X"]).c_str(),
                VkToName(prof.bindings["BTN_Y"]).c_str(),
                VkToName(prof.bindings["BTN_LT"]).c_str(),
                VkToName(prof.bindings["BTN_RT"]).c_str());
    std::printf("Select scheme [1-3, or Enter to keep '%s']: ", prof.scheme.c_str());
    std::string line;
    if (std::getline(std::cin, line)) {
        const std::string t = Trim(line);
        if (t == "1") prof.scheme = "auto";
        else if (t == "2") prof.scheme = "kbm";
        else if (t == "3") prof.scheme = "gamepad";
    }
    std::printf("Rebind action? Format 'BTN_A=SPACE' (blank line to continue): ");
    while (std::getline(std::cin, line)) {
        const std::string t = Trim(line);
        if (t.empty()) break;
        const size_t eq = t.find('=');
        if (eq != std::string::npos) {
            const std::string act = Upper(Trim(std::string_view(t).substr(0, eq)));
            const uint32_t vk = ParseVkName(t.substr(eq + 1));
            if (vk != 0) {
                prof.bindings[act] = vk;
                std::printf("  -> bound %s = %s\n", act.c_str(), VkToName(vk).c_str());
            } else {
                std::printf("  -> unknown key token; examples: SPACE, LSHIFT, LCTRL, E, LMB, RMB\n");
            }
        }
        std::printf("Another binding (or Enter to launch): ");
    }

    if (cfg) cfg->control_scheme = prof.scheme;
    SetActiveControlProfile(prof);
    return SaveControlsIni(controls_path, prof);
}

void SetActiveControlProfile(const ControlProfile& prof) {
    std::lock_guard<std::mutex> lk(g_in_mu);
    g_profile = prof;
}

ControlProfile GetActiveControlProfile() {
    std::lock_guard<std::mutex> lk(g_in_mu);
    return g_profile;
}

void FeedInputMouseDelta(int32_t dx, int32_t dy) {
    g_mouse_dx.fetch_add(dx, std::memory_order_relaxed);
    g_mouse_dy.fetch_add(dy, std::memory_order_relaxed);
}

void SetSyntheticKeyState(uint32_t vk, bool down) {
    std::lock_guard<std::mutex> lk(g_in_mu);
    g_synth_keys[vk] = down;
}

void ClearSyntheticKeyStates() {
    std::lock_guard<std::mutex> lk(g_in_mu);
    g_synth_keys.clear();
}

bool PollMergedGamepadState(uint32_t port, XbsxGamepadState* out) {
    if (!out || port >= 4) return false;
    std::memset(out, 0, sizeof(*out));

    ControlProfile prof;
    {
        std::lock_guard<std::mutex> lk(g_in_mu);
        prof = g_profile;
    }

    // 1) Physical XInput controller
    EnsureHostXInput();
    if (g_xi_get_state && prof.scheme != "kbm") {
        XINPUT_STATE xs{};
        if (g_xi_get_state(port, &xs) == ERROR_SUCCESS) {
            out->connected = 1;
            out->source_flags |= 1u;
            out->buttons |= xs.Gamepad.wButtons;
            out->left_trigger = xs.Gamepad.bLeftTrigger;
            out->right_trigger = xs.Gamepad.bRightTrigger;
            out->thumb_lx = ApplyDeadzone(xs.Gamepad.sThumbLX, prof.deadzone);
            out->thumb_ly = ApplyDeadzone(xs.Gamepad.sThumbLY, prof.deadzone);
            out->thumb_rx = ApplyDeadzone(xs.Gamepad.sThumbRX, prof.deadzone);
            out->thumb_ry = ApplyDeadzone(xs.Gamepad.sThumbRY, prof.deadzone);
        }
    }

    // 2) Remapped Keyboard + Mouse virtual Xbox controller on port 0
    if (port == 0 && prof.scheme != "gamepad") {
        out->connected = 1;
        out->source_flags |= 2u;

        auto btn = [&](const char* act) -> bool {
            auto it = prof.bindings.find(act);
            return (it != prof.bindings.end()) && IsKeyPressed(it->second);
        };
        if (btn("BTN_A"))       out->buttons |= XBSX_BTN_A;
        if (btn("BTN_B"))       out->buttons |= XBSX_BTN_B;
        if (btn("BTN_X"))       out->buttons |= XBSX_BTN_X;
        if (btn("BTN_Y"))       out->buttons |= XBSX_BTN_Y;
        if (btn("BTN_LB"))      out->buttons |= XBSX_BTN_LB;
        if (btn("BTN_RB"))      out->buttons |= XBSX_BTN_RB;
        if (btn("BTN_LS"))      out->buttons |= XBSX_BTN_LS;
        if (btn("BTN_RS"))      out->buttons |= XBSX_BTN_RS;
        if (btn("BTN_MENU"))    out->buttons |= XBSX_BTN_MENU;
        if (btn("BTN_VIEW"))    out->buttons |= XBSX_BTN_VIEW;
        if (btn("DPAD_UP"))     out->buttons |= XBSX_BTN_DPAD_UP;
        if (btn("DPAD_DOWN"))   out->buttons |= XBSX_BTN_DPAD_DOWN;
        if (btn("DPAD_LEFT"))   out->buttons |= XBSX_BTN_DPAD_LEFT;
        if (btn("DPAD_RIGHT"))  out->buttons |= XBSX_BTN_DPAD_RIGHT;
        if (btn("BTN_LT"))      out->left_trigger = 255;
        if (btn("BTN_RT"))      out->right_trigger = 255;

        const float lx = (btn("MOVE_RIGHT") ? 1.0f : 0.0f) - (btn("MOVE_LEFT") ? 1.0f : 0.0f);
        const float ly = (btn("MOVE_UP") ? 1.0f : 0.0f) - (btn("MOVE_DOWN") ? 1.0f : 0.0f);
        if (lx != 0.0f) out->thumb_lx = FloatToAxis(lx);
        if (ly != 0.0f) out->thumb_ly = FloatToAxis(ly);

        float rx = (btn("LOOK_RIGHT") ? 1.0f : 0.0f) - (btn("LOOK_LEFT") ? 1.0f : 0.0f);
        float ry = (btn("LOOK_UP") ? 1.0f : 0.0f) - (btn("LOOK_DOWN") ? 1.0f : 0.0f);
        const int32_t mdx = g_mouse_dx.exchange(0, std::memory_order_relaxed);
        const int32_t mdy = g_mouse_dy.exchange(0, std::memory_order_relaxed);
        if (mdx != 0) rx += static_cast<float>(mdx) * 0.035f * prof.mouse_sensitivity;
        if (mdy != 0) ry += static_cast<float>(prof.invert_y ? mdy : -mdy) * 0.035f * prof.mouse_sensitivity;
        if (rx != 0.0f) out->thumb_rx = FloatToAxis(rx);
        if (ry != 0.0f) out->thumb_ry = FloatToAxis(ry);
    }

    out->packet_number = g_packet.fetch_add(1, std::memory_order_relaxed);
    return out->connected != 0;
}

void RegisterInputShims() {
    RegisterHleExport("gameinput.dll", "GameInputCreate", reinterpret_cast<void*>(&Hle_GameInputCreate));
    RegisterHleOrdinal("gameinput.dll", 1, reinterpret_cast<void*>(&Hle_GameInputCreate));
    RegisterHleExport("gameinput.dll", "XbsxGetGamepadState", reinterpret_cast<void*>(&Hle_XbsxGetGamepadState));
    RegisterHleExport("kernelx.dll", "XbsxGetGamepadState", reinterpret_cast<void*>(&Hle_XbsxGetGamepadState));

    for (const char* xi : {"xinput1_4.dll", "xinput9_1_0.dll", "xinput1_3.dll"}) {
        RegisterHleExport(xi, "XInputGetState", reinterpret_cast<void*>(&Hle_XInputGetState));
        RegisterHleExport(xi, "XInputSetState", reinterpret_cast<void*>(&Hle_XInputSetState));
        RegisterHleExport(xi, "XInputGetCapabilities", reinterpret_cast<void*>(&Hle_XInputGetCapabilities));
        RegisterHleExport(xi, "XInputGetBatteryInformation", reinterpret_cast<void*>(&Hle_XInputGetBatteryInformation));
        RegisterHleExport(xi, "XInputEnable", reinterpret_cast<void*>(&Hle_XInputEnable));
    }
}

void ShutdownInputShims() {
    ClearSyntheticKeyStates();
    if (g_host_xi) {
        ::FreeLibrary(g_host_xi);
        g_host_xi = nullptr;
        g_xi_get_state = nullptr;
        g_xi_set_state = nullptr;
        g_xi_get_caps = nullptr;
        g_xi_get_bat = nullptr;
    }
}

} // namespace platform

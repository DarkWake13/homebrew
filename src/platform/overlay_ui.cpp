// platform/overlay_ui.cpp — Native Win32 F9 Monitor Overlay + F10 Settings Window.
#include "platform/overlay_ui.h"
#include "platform/emu_config.h"
#include "platform/perf_monitor.h"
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
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace platform {
namespace overlay {

#ifdef _WIN32
namespace {

constexpr UINT kMsgSyncState = WM_APP + 101;
constexpr UINT kMsgQuitUi    = WM_APP + 102;
constexpr UINT_PTR kTimerId  = 1;

enum CtrlId : int {
    ID_CB_RES = 1001,
    ID_CB_SCALE,
    ID_CB_FPS,
    ID_CHK_VSYNC,
    ID_CHK_FULLSCREEN,
    ID_CHK_HUD,
    ID_CB_QUALITY,
    ID_CB_UPSCALER,
    ID_CB_FG,
    ID_ED_VRAM,
    ID_ED_STREAM,
    ID_CHK_RT,
    ID_CB_RT_BOUNCES,
    ID_CB_CTRL,
    ID_ED_SENS,
    ID_CHK_INVERT_Y,
    ID_BTN_APPLY,
    ID_BTN_SAVE,
    ID_BTN_CLOSE,
    ID_LBL_STATUS,
};

struct UiState {
    std::mutex mu;
    std::atomic<bool> inited{false};
    std::atomic<bool> monitor_vis{true};
    std::atomic<bool> settings_vis{false};
    std::atomic<bool> gpu_hud_active{false};
    HWND target_hwnd = nullptr;

    std::thread ui_thread;
    DWORD       ui_tid = 0;
    HWND        mon_hwnd = nullptr;
    HWND        set_hwnd = nullptr;
    HFONT       font_ui = nullptr;
    HFONT       font_bold = nullptr;
    HFONT       font_mono = nullptr;
    HBRUSH      bg_brush = nullptr;
    HBRUSH      edit_brush = nullptr;

    std::string status_text = "Changes apply live; Save INI persists for next launch.";
};

UiState& U() {
    static UiState s;
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::string GetCtrlText(HWND parent, int id) {
    HWND h = ::GetDlgItem(parent, id);
    if (!h) return {};
    wchar_t buf[128]{};
    ::GetWindowTextW(h, buf, 127);
    const int need = ::WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string out(static_cast<size_t>(need - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, buf, -1, out.data(), need, nullptr, nullptr);
    return out;
}

void SelectComboByPrefix(HWND cb, const std::wstring& val) {
    const int cnt = static_cast<int>(::SendMessageW(cb, CB_GETCOUNT, 0, 0));
    for (int i = 0; i < cnt; ++i) {
        wchar_t item[64]{};
        ::SendMessageW(cb, CB_GETLBTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(item));
        if (val == item || std::wstring(item).rfind(val, 0) == 0) {
            ::SendMessageW(cb, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
            return;
        }
    }
    ::SetWindowTextW(cb, val.c_str());
}

void PopulateSettingsControls(HWND hwnd) {
    const EmuConfig cfg = GetActiveConfig();
    wchar_t buf[64]{};
    std::swprintf(buf, 64, L"%ux%u", cfg.width, cfg.height);
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_RES), buf);

    std::swprintf(buf, 64, L"%.2f", cfg.render_scale);
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_SCALE), buf);

    std::swprintf(buf, 64, L"%u", cfg.fps_cap);
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_FPS), buf);

    ::SendMessageW(::GetDlgItem(hwnd, ID_CHK_VSYNC), BM_SETCHECK, cfg.vsync ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(::GetDlgItem(hwnd, ID_CHK_FULLSCREEN), BM_SETCHECK, cfg.fullscreen ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(::GetDlgItem(hwnd, ID_CHK_HUD), BM_SETCHECK,
                   U().monitor_vis.load(std::memory_order_acquire) ? BST_CHECKED : BST_UNCHECKED, 0);

    const wchar_t* qname = L"high";
    if (cfg.quality == QualityLevel::Low) qname = L"low";
    else if (cfg.quality == QualityLevel::Medium) qname = L"medium";
    else if (cfg.quality == QualityLevel::Ultra) qname = L"ultra";
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_QUALITY), qname);
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_UPSCALER), Utf8ToWide(cfg.upscaler));

    std::swprintf(buf, 64, L"%u", cfg.dlss_fg_mult);
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_FG), buf);

    std::swprintf(buf, 64, L"%u", cfg.vram_budget_mb);
    ::SetWindowTextW(::GetDlgItem(hwnd, ID_ED_VRAM), buf);
    std::swprintf(buf, 64, L"%u", cfg.streaming_budget_mb);
    ::SetWindowTextW(::GetDlgItem(hwnd, ID_ED_STREAM), buf);

    ::SendMessageW(::GetDlgItem(hwnd, ID_CHK_RT), BM_SETCHECK, cfg.rt_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    std::swprintf(buf, 64, L"%u", cfg.rt_bounces);
    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_RT_BOUNCES), buf);

    SelectComboByPrefix(::GetDlgItem(hwnd, ID_CB_CTRL), Utf8ToWide(cfg.control_scheme));
    std::swprintf(buf, 64, L"%.2f", cfg.mouse_sensitivity);
    ::SetWindowTextW(::GetDlgItem(hwnd, ID_ED_SENS), buf);
    ::SendMessageW(::GetDlgItem(hwnd, ID_CHK_INVERT_Y), BM_SETCHECK, cfg.invert_y ? BST_CHECKED : BST_UNCHECKED, 0);
}

void ApplySettingsFromUi(HWND hwnd, bool save_ini) {
    EmuConfig cfg = GetActiveConfig();

    const std::string res = GetCtrlText(hwnd, ID_CB_RES);
    const size_t xpos = res.find('x');
    if (xpos != std::string::npos) {
        const unsigned rw = static_cast<unsigned>(std::strtoul(res.substr(0, xpos).c_str(), nullptr, 10));
        const unsigned rh = static_cast<unsigned>(std::strtoul(res.substr(xpos + 1).c_str(), nullptr, 10));
        if (rw >= 320 && rh >= 240) {
            cfg.width = rw;
            cfg.height = rh;
        }
    }
    const std::string sc = GetCtrlText(hwnd, ID_CB_SCALE);
    if (!sc.empty()) {
        cfg.render_scale = std::clamp(std::strtof(sc.c_str(), nullptr), 0.25f, 2.0f);
    }
    const std::string fps = GetCtrlText(hwnd, ID_CB_FPS);
    if (!fps.empty()) {
        cfg.fps_cap = static_cast<uint32_t>(std::strtoul(fps.c_str(), nullptr, 10));
    }

    cfg.vsync = (::SendMessageW(::GetDlgItem(hwnd, ID_CHK_VSYNC), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.fullscreen = (::SendMessageW(::GetDlgItem(hwnd, ID_CHK_FULLSCREEN), BM_GETCHECK, 0, 0) == BST_CHECKED);
    const bool hud_on = (::SendMessageW(::GetDlgItem(hwnd, ID_CHK_HUD), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.stats_hud = hud_on;
    U().monitor_vis.store(hud_on, std::memory_order_release);

    const std::string q = GetCtrlText(hwnd, ID_CB_QUALITY);
    if (q == "low") cfg.quality = QualityLevel::Low;
    else if (q == "medium") cfg.quality = QualityLevel::Medium;
    else if (q == "ultra") cfg.quality = QualityLevel::Ultra;
    else cfg.quality = QualityLevel::High;

    const std::string up = GetCtrlText(hwnd, ID_CB_UPSCALER);
    if (!up.empty()) cfg.upscaler = up;
    const std::string fg = GetCtrlText(hwnd, ID_CB_FG);
    if (!fg.empty()) cfg.dlss_fg_mult = std::clamp<uint32_t>(static_cast<uint32_t>(std::strtoul(fg.c_str(), nullptr, 10)), 1u, 6u);

    const std::string vram = GetCtrlText(hwnd, ID_ED_VRAM);
    if (!vram.empty()) cfg.vram_budget_mb = std::max<uint32_t>(512u, static_cast<uint32_t>(std::strtoul(vram.c_str(), nullptr, 10)));
    const std::string strm = GetCtrlText(hwnd, ID_ED_STREAM);
    if (!strm.empty()) cfg.streaming_budget_mb = std::max<uint32_t>(128u, static_cast<uint32_t>(std::strtoul(strm.c_str(), nullptr, 10)));

    cfg.rt_enabled = (::SendMessageW(::GetDlgItem(hwnd, ID_CHK_RT), BM_GETCHECK, 0, 0) == BST_CHECKED);
    const std::string rtb = GetCtrlText(hwnd, ID_CB_RT_BOUNCES);
    if (!rtb.empty()) cfg.rt_bounces = std::clamp<uint32_t>(static_cast<uint32_t>(std::strtoul(rtb.c_str(), nullptr, 10)), 1u, 8u);

    const std::string cs = GetCtrlText(hwnd, ID_CB_CTRL);
    if (!cs.empty()) cfg.control_scheme = cs;
    const std::string sens = GetCtrlText(hwnd, ID_ED_SENS);
    if (!sens.empty()) cfg.mouse_sensitivity = std::clamp(std::strtof(sens.c_str(), nullptr), 0.1f, 10.0f);
    cfg.invert_y = (::SendMessageW(::GetDlgItem(hwnd, ID_CHK_INVERT_Y), BM_GETCHECK, 0, 0) == BST_CHECKED);

    SetActiveConfig(cfg);
    OBS_INFO("overlay", "F10 settings applied: %s", FormatConfigSummary(cfg).c_str());

    if (save_ini) {
        const std::string ini_path = GetActiveConfigIniPath();
        const bool ok = SaveConfigIni(ini_path, cfg);
        const std::wstring msg = ok ? (L"Saved to " + Utf8ToWide(ini_path)) : L"Failed to save INI";
        ::SetWindowTextW(::GetDlgItem(hwnd, ID_LBL_STATUS), msg.c_str());
    } else {
        ::SetWindowTextW(::GetDlgItem(hwnd, ID_LBL_STATUS), L"Applied live (not saved to INI).");
    }
}

void PaintMonitorOverlay(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = ::BeginPaint(hwnd, &ps);
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    HDC mem = ::CreateCompatibleDC(hdc);
    HBITMAP bmp = ::CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ old_bmp = ::SelectObject(mem, bmp);

    HBRUSH bg = ::CreateSolidBrush(RGB(10, 15, 24));
    ::FillRect(mem, &rc, bg);
    ::DeleteObject(bg);

    HPEN border = ::CreatePen(PS_SOLID, 2, RGB(46, 184, 245));
    HGDIOBJ old_pen = ::SelectObject(mem, border);
    HGDIOBJ old_br = ::SelectObject(mem, ::GetStockObject(NULL_BRUSH));
    ::Rectangle(mem, 1, 1, w - 1, h - 1);
    ::SelectObject(mem, old_br);
    ::SelectObject(mem, old_pen);
    ::DeleteObject(border);

    ::SetBkMode(mem, TRANSPARENT);
    HGDIOBJ old_font = ::SelectObject(mem, U().font_mono ? U().font_mono : ::GetStockObject(DEFAULT_GUI_FONT));

    const LivePerfSnapshot snap = perf::GetLiveSnapshot();
    const EmuConfig cfg = GetActiveConfig();

    char line0[128]{}, line1[128]{}, line2[128]{}, line3[128]{}, line4[128]{};
    std::snprintf(line0, sizeof(line0), "HOMEBREW MONITOR [F9]  |  %ux%u  FPS_CAP=%u",
                  cfg.width, cfg.height, cfg.fps_cap);
    std::snprintf(line1, sizeof(line1), "FPS: %5.1f  (1%% low %5.1f)  |  Frame: %5.2f ms",
                  snap.fps, snap.low_1pct_fps, snap.frame_ms);
    std::snprintf(line2, sizeof(line2), "CPU:%5.2f  GPU:%5.2f  Wait:%5.2f  PCIe:%5.2f  PSO:%5.2f",
                  snap.cpu_ms, snap.gpu_ms, snap.wait_ms, snap.pcie_ms, snap.pso_ms);
    std::snprintf(line3, sizeof(line3), "VRAM:%5.2f GB | HostCPU:%4.1f%% | RSS:%llu MB | Stubs:%llu",
                  snap.vram_used_gb, snap.cpu_pct,
                  static_cast<unsigned long long>(snap.rss_mb),
                  static_cast<unsigned long long>(snap.stub_hits));
    std::snprintf(line4, sizeof(line4), "Bottleneck: %-18s   [F9] HUD  [F10] Settings",
                  snap.active ? snap.bottleneck : "Waiting for Present...");

    auto draw_row = [&](int y, const char* txt, COLORREF c) {
        ::SetTextColor(mem, c);
        const std::wstring wtxt = Utf8ToWide(txt);
        ::TextOutW(mem, 12, y, wtxt.c_str(), static_cast<int>(wtxt.size()));
    };
    draw_row(10, line0, RGB(82, 230, 255));
    draw_row(30, line1, RGB(115, 255, 158));
    draw_row(50, line2, RGB(230, 238, 248));
    draw_row(70, line3, RGB(215, 226, 240));
    draw_row(90, line4, RGB(255, 204, 102));

    // Sparkline chart at bottom
    const RECT chart{12, 114, w - 12, h - 12};
    HBRUSH cbg = ::CreateSolidBrush(RGB(6, 9, 16));
    ::FillRect(mem, &chart, cbg);
    ::DeleteObject(cbg);

    if (snap.hist_count > 0) {
        float max_ms = 16.7f;
        for (uint32_t i = 0; i < snap.hist_count; ++i) {
            if (snap.hist_ms[i] > max_ms) max_ms = snap.hist_ms[i];
        }
        const int cw = chart.right - chart.left;
        const int ch = chart.bottom - chart.top;
        const int bars = static_cast<int>(snap.hist_count);
        for (int i = 0; i < bars; ++i) {
            const float ms = snap.hist_ms[i];
            const float norm = std::clamp(ms / max_ms, 0.03f, 1.0f);
            const int x0 = static_cast<int>(chart.left) + (i * cw) / 60;
            const int x1 = std::max<int>(x0 + 2, static_cast<int>(chart.left) + ((i + 1) * cw) / 60 - 1);
            const int y0 = chart.bottom - static_cast<int>(norm * static_cast<float>(ch - 4));
            const COLORREF bc = (ms > 33.3f) ? RGB(255, 88, 70)
                              : (ms > 16.7f) ? RGB(255, 200, 75)
                                             : RGB(48, 232, 145);
            HBRUSH bb = ::CreateSolidBrush(bc);
            const RECT bar{x0, y0, x1, chart.bottom - 1};
            ::FillRect(mem, &bar, bb);
            ::DeleteObject(bb);
        }
    }

    ::SelectObject(mem, old_font);
    ::BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    ::SelectObject(mem, old_bmp);
    ::DeleteObject(bmp);
    ::DeleteDC(mem);
    ::EndPaint(hwnd, &ps);
}

void SyncWindowVisibilityAndPos() {
    auto& u = U();
    const bool mon_want = u.monitor_vis.load(std::memory_order_acquire);
    const bool set_want = u.settings_vis.load(std::memory_order_acquire);
    const bool gpu_hud = u.gpu_hud_active.load(std::memory_order_acquire);

    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lk(u.mu);
        target = u.target_hwnd;
    }

    // Monitor overlay window only shows when monitor is enabled AND d3d12_xs isn't
    // already drawing its on-GPU swapchain HUD, and a game window is attached (or settings open).
    const bool show_mon_win = mon_want && !gpu_hud && (target != nullptr || set_want);
    if (u.mon_hwnd) {
        if (show_mon_win) {
            int ox = 24, oy = 24;
            if (target && ::IsWindow(target) && !::IsIconic(target)) {
                RECT wr{};
                if (::GetWindowRect(target, &wr)) {
                    ox = wr.left + 18;
                    oy = wr.top + 38;
                }
            }
            ::SetWindowPos(u.mon_hwnd, HWND_TOPMOST, ox, oy, 560, 174,
                           SWP_NOACTIVATE | SWP_SHOWWINDOW);
            ::InvalidateRect(u.mon_hwnd, nullptr, FALSE);
        } else {
            ::ShowWindow(u.mon_hwnd, SW_HIDE);
        }
    }

    if (u.set_hwnd) {
        if (set_want) {
            if (!::IsWindowVisible(u.set_hwnd)) {
                PopulateSettingsControls(u.set_hwnd);
                ::ShowWindow(u.set_hwnd, SW_SHOW);
                ::SetForegroundWindow(u.set_hwnd);
            }
        } else if (::IsWindowVisible(u.set_hwnd)) {
            ::ShowWindow(u.set_hwnd, SW_HIDE);
            if (target && ::IsWindow(target)) ::SetForegroundWindow(target);
        }
    }
}

LRESULT CALLBACK MonitorWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PaintMonitorOverlay(hwnd);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            ::FillRect(hdc, &rc, U().bg_brush);
            return 1;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            ::SetTextColor(hdc, RGB(230, 236, 245));
            ::SetBkColor(hdc, RGB(18, 24, 36));
            return reinterpret_cast<LRESULT>(U().bg_brush);
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            ::SetTextColor(hdc, RGB(240, 245, 250));
            ::SetBkColor(hdc, RGB(28, 36, 54));
            return reinterpret_cast<LRESULT>(U().edit_brush);
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == ID_BTN_APPLY) {
                ApplySettingsFromUi(hwnd, false);
                SyncWindowVisibilityAndPos();
                return 0;
            }
            if (id == ID_BTN_SAVE) {
                ApplySettingsFromUi(hwnd, true);
                SyncWindowVisibilityAndPos();
                return 0;
            }
            if (id == ID_BTN_CLOSE) {
                U().settings_vis.store(false, std::memory_order_release);
                SyncWindowVisibilityAndPos();
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            U().settings_vis.store(false, std::memory_order_release);
            SyncWindowVisibilityAndPos();
            return 0;
        case WM_TIMER:
            if (wp == kTimerId) {
                HWND fg = ::GetForegroundWindow();
                DWORD fg_pid = 0;
                if (fg) ::GetWindowThreadProcessId(fg, &fg_pid);
                if (fg_pid == ::GetCurrentProcessId()) {
                    static bool s_prev_f9 = false;
                    static bool s_prev_f10 = false;
                    const bool f9 = (::GetAsyncKeyState(VK_F9) & 0x8000) != 0;
                    const bool f10 = (::GetAsyncKeyState(VK_F10) & 0x8000) != 0;
                    if (f9 && !s_prev_f9) ToggleMonitor();
                    if (f10 && !s_prev_f10) ToggleSettings();
                    s_prev_f9 = f9;
                    s_prev_f10 = f10;
                }
                SyncWindowVisibilityAndPos();
                return 0;
            }
            break;
        case kMsgSyncState:
            SyncWindowVisibilityAndPos();
            return 0;
        case kMsgQuitUi:
            ::DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            ::KillTimer(hwnd, kTimerId);
            ::PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void CreateSettingsControls(HWND hwnd) {
    HFONT f = U().font_ui;
    HFONT fb = U().font_bold;
    auto make_lbl = [&](int x, int y, int w, int h, const wchar_t* text, bool bold = false) {
        HWND c = ::CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                                   x, y, w, h, hwnd, nullptr, nullptr, nullptr);
        ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? fb : f), TRUE);
        return c;
    };
    auto make_combo = [&](int id, int x, int y, int w, int h, bool editable,
                          std::initializer_list<const wchar_t*> items) {
        DWORD st = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                   (editable ? CBS_DROPDOWN : CBS_DROPDOWNLIST);
        HWND c = ::CreateWindowExW(0, L"COMBOBOX", L"", st,
                                   x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   nullptr, nullptr);
        ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
        for (const wchar_t* it : items) {
            ::SendMessageW(c, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it));
        }
        return c;
    };
    auto make_edit = [&](int id, int x, int y, int w, int h) {
        HWND c = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                   x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   nullptr, nullptr);
        ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
        return c;
    };
    auto make_chk = [&](int id, int x, int y, int w, int h, const wchar_t* text) {
        HWND c = ::CreateWindowExW(0, L"BUTTON", text,
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                   x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   nullptr, nullptr);
        ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
        return c;
    };
    auto make_btn = [&](int id, int x, int y, int w, int h, const wchar_t* text) {
        HWND c = ::CreateWindowExW(0, L"BUTTON", text,
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                   x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   nullptr, nullptr);
        ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(fb), TRUE);
        return c;
    };

    make_lbl(16, 12, 420, 22, L"HOMEBREW EMULATOR SETTINGS  (F9 = Monitor | F10 = Settings)", true);

    make_lbl(16, 44, 150, 20, L"Resolution:");
    make_combo(ID_CB_RES, 180, 40, 250, 140, false, {L"1280x720", L"1920x1080", L"2560x1440", L"3840x2160"});

    make_lbl(16, 74, 150, 20, L"Render Scale:");
    make_combo(ID_CB_SCALE, 180, 70, 110, 140, true, {L"0.50", L"0.75", L"1.00", L"1.25", L"1.50"});

    make_lbl(302, 74, 62, 20, L"FPS Cap:");
    make_combo(ID_CB_FPS, 366, 70, 64, 160, true, {L"0", L"30", L"60", L"90", L"120", L"144", L"240"});

    make_chk(ID_CHK_VSYNC, 16, 104, 110, 22, L"VSync");
    make_chk(ID_CHK_FULLSCREEN, 134, 104, 120, 22, L"Fullscreen");
    make_chk(ID_CHK_HUD, 260, 104, 180, 22, L"Monitor Panel (F9)");

    make_lbl(16, 138, 150, 20, L"Quality Preset:");
    make_combo(ID_CB_QUALITY, 180, 134, 250, 140, false, {L"low", L"medium", L"high", L"ultra"});

    make_lbl(16, 168, 150, 20, L"Upscaler / FG:");
    make_combo(ID_CB_UPSCALER, 180, 164, 160, 120, false, {L"none", L"fsr2", L"dlss"});
    make_combo(ID_CB_FG, 350, 164, 80, 120, false, {L"1", L"2", L"3", L"4"});

    make_lbl(16, 200, 150, 20, L"VRAM Budget (MB):");
    make_edit(ID_ED_VRAM, 180, 198, 250, 22);

    make_lbl(16, 230, 150, 20, L"Streaming Arena (MB):");
    make_edit(ID_ED_STREAM, 180, 228, 250, 22);

    make_chk(ID_CHK_RT, 16, 262, 160, 22, L"Hardware Ray Tracing");
    make_lbl(196, 264, 90, 20, L"RT Bounces:");
    make_combo(ID_CB_RT_BOUNCES, 294, 260, 136, 120, false, {L"1", L"2", L"4", L"8"});

    make_lbl(16, 298, 150, 20, L"Control Scheme:");
    make_combo(ID_CB_CTRL, 180, 294, 250, 120, false, {L"auto", L"kbm", L"gamepad"});

    make_lbl(16, 328, 150, 20, L"Mouse Sensitivity:");
    make_edit(ID_ED_SENS, 180, 326, 110, 22);
    make_chk(ID_CHK_INVERT_Y, 310, 326, 120, 22, L"Invert Y");

    make_btn(ID_BTN_APPLY, 16, 368, 118, 30, L"Apply Live");
    make_btn(ID_BTN_SAVE, 144, 368, 156, 30, L"Apply && Save INI");
    make_btn(ID_BTN_CLOSE, 310, 368, 120, 30, L"Hide (F10)");

    HWND st = make_lbl(16, 408, 420, 24, L"Ready. Press F9 for Monitor, F10 to toggle Settings.");
    ::SetWindowLongPtrW(st, GWLP_ID, ID_LBL_STATUS);
}

void UiThreadMain() {
    auto& u = U();
    u.ui_tid = ::GetCurrentThreadId();
    HINSTANCE hi = ::GetModuleHandleW(nullptr);

    u.bg_brush = ::CreateSolidBrush(RGB(18, 24, 36));
    u.edit_brush = ::CreateSolidBrush(RGB(28, 36, 54));
    u.font_ui = ::CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    u.font_bold = ::CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    u.font_mono = ::CreateFontW(-15, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");

    WNDCLASSEXW wc_mon{};
    wc_mon.cbSize = sizeof(wc_mon);
    wc_mon.lpfnWndProc = &MonitorWndProc;
    wc_mon.hInstance = hi;
    wc_mon.lpszClassName = L"XbsxMonitorOverlayClass";
    ::RegisterClassExW(&wc_mon);

    WNDCLASSEXW wc_set{};
    wc_set.cbSize = sizeof(wc_set);
    wc_set.lpfnWndProc = &SettingsWndProc;
    wc_set.hInstance = hi;
    wc_set.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc_set.lpszClassName = L"XbsxSettingsDialogClass";
    ::RegisterClassExW(&wc_set);

    u.mon_hwnd = ::CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc_mon.lpszClassName, L"Homebrew Monitor", WS_POPUP,
        24, 24, 560, 174, nullptr, nullptr, hi, nullptr);
    if (u.mon_hwnd) {
        ::SetLayeredWindowAttributes(u.mon_hwnd, 0, 228, LWA_ALPHA);
    }

    RECT wr{0, 0, 452, 444};
    const DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    ::AdjustWindowRectEx(&wr, st, FALSE, WS_EX_TOPMOST);
    u.set_hwnd = ::CreateWindowExW(
        WS_EX_TOPMOST, wc_set.lpszClassName, L"Homebrew — Emulator Settings [F10]",
        st, 120, 100, wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, hi, nullptr);
    if (u.set_hwnd) {
        CreateSettingsControls(u.set_hwnd);
        PopulateSettingsControls(u.set_hwnd);
        ::SetTimer(u.set_hwnd, kTimerId, 33, nullptr);
    }

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!u.set_hwnd || !::IsDialogMessageW(u.set_hwnd, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }

    if (u.mon_hwnd) {
        ::DestroyWindow(u.mon_hwnd);
        u.mon_hwnd = nullptr;
    }
    u.set_hwnd = nullptr;
    if (u.bg_brush) { ::DeleteObject(u.bg_brush); u.bg_brush = nullptr; }
    if (u.edit_brush) { ::DeleteObject(u.edit_brush); u.edit_brush = nullptr; }
    if (u.font_ui) { ::DeleteObject(u.font_ui); u.font_ui = nullptr; }
    if (u.font_bold) { ::DeleteObject(u.font_bold); u.font_bold = nullptr; }
    if (u.font_mono) { ::DeleteObject(u.font_mono); u.font_mono = nullptr; }
}

} // namespace

void Init() {
    auto& u = U();
    if (u.inited.exchange(true, std::memory_order_acq_rel)) return;
    u.monitor_vis.store(GetActiveConfig().stats_hud, std::memory_order_release);
    u.settings_vis.store(false, std::memory_order_release);
    u.gpu_hud_active.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(u.mu);
        u.target_hwnd = nullptr;
    }
    u.ui_thread = std::thread(&UiThreadMain);
    OBS_INFO("overlay", "overlay UI ready (F9 = monitor panel, F10 = emulator settings)");
}

void Shutdown() {
    auto& u = U();
    if (!u.inited.exchange(false, std::memory_order_acq_rel)) return;
    if (u.set_hwnd) {
        ::PostMessageW(u.set_hwnd, kMsgQuitUi, 0, 0);
    } else if (u.ui_tid != 0) {
        ::PostThreadMessageW(u.ui_tid, WM_QUIT, 0, 0);
    }
    if (u.ui_thread.joinable()) {
        u.ui_thread.join();
    }
}

void SetTargetGameWindow(void* hwnd, bool d3d12xs_gpu_hud_active) {
    auto& u = U();
    u.gpu_hud_active.store(d3d12xs_gpu_hud_active, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(u.mu);
        u.target_hwnd = reinterpret_cast<HWND>(hwnd);
    }
    if (u.set_hwnd) ::PostMessageW(u.set_hwnd, kMsgSyncState, 0, 0);
}

bool IsMonitorVisible() {
    return U().monitor_vis.load(std::memory_order_acquire);
}

void SetMonitorVisible(bool vis) {
    U().monitor_vis.store(vis, std::memory_order_release);
    EmuConfig cfg = GetActiveConfig();
    if (cfg.stats_hud != vis) {
        cfg.stats_hud = vis;
        SetActiveConfig(cfg);
    }
    if (U().set_hwnd) ::PostMessageW(U().set_hwnd, kMsgSyncState, 0, 0);
}

void ToggleMonitor() {
    const bool next = !IsMonitorVisible();
    SetMonitorVisible(next);
    OBS_INFO("overlay", "F9 monitor panel -> %s", next ? "ON" : "OFF");
}

bool IsSettingsVisible() {
    return U().settings_vis.load(std::memory_order_acquire);
}

void SetSettingsVisible(bool vis) {
    U().settings_vis.store(vis, std::memory_order_release);
    if (U().set_hwnd) ::PostMessageW(U().set_hwnd, kMsgSyncState, 0, 0);
}

void ToggleSettings() {
    const bool next = !IsSettingsVisible();
    SetSettingsVisible(next);
    OBS_INFO("overlay", "F10 emulator settings -> %s", next ? "OPEN" : "CLOSED");
}

#else
void Init() {}
void Shutdown() {}
void SetTargetGameWindow(void*, bool) {}
bool IsMonitorVisible() { return false; }
void SetMonitorVisible(bool) {}
void ToggleMonitor() {}
bool IsSettingsVisible() { return false; }
void SetSettingsVisible(bool) {}
void ToggleSettings() {}
#endif

} // namespace overlay
} // namespace platform

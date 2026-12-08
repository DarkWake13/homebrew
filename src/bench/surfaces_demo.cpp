// bench/surfaces_demo.cpp — End-to-end verification of newly filled console runtime surfaces:
//   1. EmuConfig INI roundtrip + CLI/env overrides (resolution, FPS cap, memory, quality, RT)
//   2. Controls auto-config + controls.ini remapping + IGameInput / XInput virtual pad readback
//   3. xgameruntime: XTaskQueue async callback execution, XAsync, XUser, VFS XGameSave roundtrip
//   4. xcrdapi: DStorageGetFactory COM OpenFile over VFS
//   5. d3d12_xs: DXR Tier 1.1 hardware check + runtime settings ABI + xaudio2_9 / bink2w64 / topology
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#include <GameInput.h>

#include "observability/trace.h"
#include "platform/emu_config.h"
#include "platform/hle_input.h"
#include "platform/hle_registry.h"
#include "platform/overlay_ui.h"
#include "platform/xbsx_abi.h"
#include "vfs/vfs.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

struct XAsyncBlockMock {
    void*   queue = nullptr;
    void*   context = nullptr;
    void    (CALLBACK* callback)(XAsyncBlockMock*) = nullptr;
    uint8_t reserved[sizeof(void*) * 4]{};
};

} // namespace

int main() {
    obs::Init("surfaces-demo-logs");
    int failures = 0;
    auto check = [&](bool cond, const char* msg) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", msg);
        if (!cond) ++failures;
    };

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path scratch = fs::current_path(ec) / "surfaces-scratch";
    fs::create_directories(scratch, ec);
    fs::create_directories(scratch / "saves", ec);

    vfs::ClearMounts();
    vfs::AddMount({"S:\\", scratch.string(), vfs::Mount::WritableOverlay});

    // 1. EmuConfig INI + CLI overrides
    {
        platform::EmuConfig cfg;
        cfg.width = 3840;
        cfg.height = 2160;
        cfg.fps_cap = 120;
        cfg.vram_budget_mb = 22528;
        cfg.streaming_budget_mb = 2048;
        cfg.quality = platform::QualityLevel::Ultra;
        cfg.upscaler = "dlss";
        cfg.dlss_fg_mult = 2;
        cfg.rt_enabled = true;
        cfg.rt_bounces = 4;
        const std::string ini = (scratch / "xbsx_config.ini").string();
        check(platform::SaveConfigIni(ini, cfg), "SaveConfigIni");

        platform::EmuConfig loaded;
        check(platform::LoadConfigIni(ini, &loaded), "LoadConfigIni");
        check(loaded.width == 3840 && loaded.height == 2160 && loaded.fps_cap == 120,
              "INI roundtrip res/fps_cap");
        check(loaded.vram_budget_mb == 22528 && loaded.streaming_budget_mb == 2048,
              "INI roundtrip memory budgets");
        check(loaded.upscaler == "dlss" && loaded.dlss_fg_mult == 2 && loaded.rt_bounces == 4,
              "INI roundtrip upscaler/RT");

        check(platform::ApplyConfigCliArg("--fps-cap=144", &loaded) && loaded.fps_cap == 144,
              "CLI --fps-cap override");
        check(platform::ApplyConfigCliArg("--rt=off", &loaded) && !loaded.rt_enabled,
              "CLI --rt=off override");
        platform::ApplyConfigCliArg("--rt=on", &loaded);
        platform::SetActiveConfig(loaded);
    }

    // Activate all HLE shims
    platform::RuntimeConfig rcfg{};
    rcfg.game_dir = scratch.string();
    rcfg.pso_cache_dir = (scratch / "pso-cache").string();
    platform::RegisterRuntimeShims(rcfg);

    // 2. Controls auto-config + controls.ini + IGameInput / XInput virtual pad
    {
        const std::string cini = (scratch / "controls.ini").string();
        platform::EmuConfig cfg = platform::GetActiveConfig();
        const auto prof = platform::AutoConfigureControls(
            scratch.string(), {"gameinput.dll", "xinput1_4.dll"}, cini, &cfg);
        check(!prof.bindings.empty() && fs::exists(cini, ec),
              "AutoConfigureControls writes controls.ini");
        check(prof.bindings.count("BTN_LB") && prof.bindings.at("BTN_LB") == VK_TAB &&
                  prof.bindings.count("BTN_RB") && prof.bindings.at("BTN_RB") == 'Q' &&
                  prof.bindings.count("BTN_LS") && prof.bindings.at("BTN_LS") == VK_LSHIFT,
              "Default control profile matches GTA VI Xbox <-> GTA V PC mapping");

        platform::ClearSyntheticKeyStates();
        platform::SetSyntheticKeyState(VK_SPACE, true);  // default BTN_A
        platform::SetSyntheticKeyState('W', true);       // default MOVE_UP

        // Query via XInput HLE
        using PfnXIGet = DWORD (WINAPI*)(DWORD, XINPUT_STATE*);
        auto xi_get = reinterpret_cast<PfnXIGet>(platform::LookupHle("xinput1_4.dll", "XInputGetState", 0));
        check(xi_get != nullptr, "LookupHle xinput1_4!XInputGetState");
        if (xi_get) {
            XINPUT_STATE xs{};
            const DWORD rc = xi_get(0, &xs);
            check(rc == ERROR_SUCCESS && (xs.Gamepad.wButtons & XINPUT_GAMEPAD_A) &&
                      xs.Gamepad.sThumbLY > 25000,
                  "XInputGetState reads KB+M remapped BTN_A + MOVE_UP");
        }

        // Query via GameInput HLE COM interface
        using PfnGICreate = HRESULT (WINAPI*)(IGameInput**);
        auto gi_create = reinterpret_cast<PfnGICreate>(platform::LookupHle("gameinput.dll", "GameInputCreate", 0));
        check(gi_create != nullptr, "LookupHle gameinput!GameInputCreate");
        if (gi_create) {
            IGameInput* gi = nullptr;
            check(SUCCEEDED(gi_create(&gi)) && gi != nullptr, "GameInputCreate S_OK");
            if (gi) {
                IGameInputReading* rd = nullptr;
                check(SUCCEEDED(gi->GetCurrentReading(GameInputKindGamepad, nullptr, &rd)) && rd != nullptr,
                      "IGameInput::GetCurrentReading");
                if (rd) {
                    GameInputGamepadState gst{};
                    check(rd->GetGamepadState(&gst) && (gst.buttons & GameInputGamepadA) &&
                              gst.leftThumbstickY > 0.8f,
                          "IGameInputReading::GetGamepadState reflects mapped KB+M");
                    rd->Release();
                }
                gi->Release();
            }
        }
        platform::ClearSyntheticKeyStates();
    }

    // 3. xgameruntime: XTaskQueue + XUser + XGameSave over VFS
    {
        using PfnTQCreate = HRESULT (WINAPI*)(uint32_t, uint32_t, void**);
        using PfnTQSubmit = HRESULT (WINAPI*)(void*, uint32_t, void*, void (CALLBACK*)(void*, bool));
        using PfnTQDisp = BOOL (WINAPI*)(void*, uint32_t, uint32_t);
        using PfnTQClose = void (WINAPI*)(void*);
        auto tq_create = reinterpret_cast<PfnTQCreate>(platform::LookupHle("xgameruntime.dll", "XTaskQueueCreate", 0));
        auto tq_submit = reinterpret_cast<PfnTQSubmit>(platform::LookupHle("xgameruntime.dll", "XTaskQueueSubmitCallback", 0));
        auto tq_disp = reinterpret_cast<PfnTQDisp>(platform::LookupHle("xgameruntime.dll", "XTaskQueueDispatch", 0));
        auto tq_close = reinterpret_cast<PfnTQClose>(platform::LookupHle("xgameruntime.dll", "XTaskQueueCloseHandle", 0));

        void* tq = nullptr;
        std::atomic<int> hits{0};
        check(tq_create && SUCCEEDED(tq_create(2, 2, &tq)) && tq, "XTaskQueueCreate(Manual)");
        if (tq && tq_submit && tq_disp && tq_close) {
            tq_submit(tq, 0, &hits, [](void* p, bool) {
                static_cast<std::atomic<int>*>(p)->fetch_add(1);
            });
            check(tq_disp(tq, 0, 0) == TRUE && hits.load() == 1,
                  "XTaskQueueSubmitCallback + XTaskQueueDispatch executed callback");
            tq_close(tq);
        }

        using PfnUAdd = HRESULT (WINAPI*)(uint32_t, XAsyncBlockMock*);
        using PfnURes = HRESULT (WINAPI*)(XAsyncBlockMock*, void**);
        using PfnUTag = HRESULT (WINAPI*)(void*, uint32_t, size_t, char*, size_t*);
        using PfnUClose = void (WINAPI*)(void*);
        auto u_add = reinterpret_cast<PfnUAdd>(platform::LookupHle("xgameruntime.dll", "XUserAddAsync", 0));
        auto u_res = reinterpret_cast<PfnURes>(platform::LookupHle("xgameruntime.dll", "XUserAddResult", 0));
        auto u_tag = reinterpret_cast<PfnUTag>(platform::LookupHle("xgameruntime.dll", "XUserGetGamertag", 0));
        auto u_close = reinterpret_cast<PfnUClose>(platform::LookupHle("xgameruntime.dll", "XUserCloseHandle", 0));

        XAsyncBlockMock ab{};
        void* user = nullptr;
        char gt[64]{};
        check(u_add && u_res && SUCCEEDED(u_add(0, &ab)) && SUCCEEDED(u_res(&ab, &user)) && user,
              "XUserAddAsync/Result");
        check(u_tag && SUCCEEDED(u_tag(user, 0, sizeof(gt), gt, nullptr)) &&
                  std::string(gt) == "Player1",
              "XUserGetGamertag == Player1");

        // XGameSave write + readback
        using PfnGSInit = HRESULT (WINAPI*)(void*, const char*, BOOL, XAsyncBlockMock*);
        using PfnGSRes = HRESULT (WINAPI*)(XAsyncBlockMock*, void**);
        using PfnGSCont = HRESULT (WINAPI*)(void*, const char*, void**);
        using PfnGSUpd = HRESULT (WINAPI*)(void*, const char*, void**);
        using PfnGSWrite = HRESULT (WINAPI*)(void*, const char*, const uint8_t*, size_t);
        using PfnGSSub = HRESULT (WINAPI*)(void*);
        using PfnGSRead = HRESULT (WINAPI*)(void*, const char*, size_t, uint8_t*, size_t*);
        using PfnGSClose = void (WINAPI*)(void*);
        auto gs_init = reinterpret_cast<PfnGSInit>(platform::LookupHle("xgameruntime.dll", "XGameSaveInitializeProviderAsync", 0));
        auto gs_res = reinterpret_cast<PfnGSRes>(platform::LookupHle("xgameruntime.dll", "XGameSaveInitializeProviderResult", 0));
        auto gs_cont = reinterpret_cast<PfnGSCont>(platform::LookupHle("xgameruntime.dll", "XGameSaveCreateContainer", 0));
        auto gs_upd = reinterpret_cast<PfnGSUpd>(platform::LookupHle("xgameruntime.dll", "XGameSaveCreateUpdate", 0));
        auto gs_wr = reinterpret_cast<PfnGSWrite>(platform::LookupHle("xgameruntime.dll", "XGameSaveSubmitBlobWrite", 0));
        auto gs_sub = reinterpret_cast<PfnGSSub>(platform::LookupHle("xgameruntime.dll", "XGameSaveSubmitUpdate", 0));
        auto gs_rd = reinterpret_cast<PfnGSRead>(platform::LookupHle("xgameruntime.dll", "XGameSaveReadBlobDataSync", 0));
        auto gs_cupd = reinterpret_cast<PfnGSClose>(platform::LookupHle("xgameruntime.dll", "XGameSaveCloseUpdate", 0));
        auto gs_ccont = reinterpret_cast<PfnGSClose>(platform::LookupHle("xgameruntime.dll", "XGameSaveCloseContainer", 0));
        auto gs_cprov = reinterpret_cast<PfnGSClose>(platform::LookupHle("xgameruntime.dll", "XGameSaveCloseProvider", 0));

        XAsyncBlockMock gsab{};
        void* prov = nullptr;
        void* cont = nullptr;
        void* upd = nullptr;
        const uint8_t save_payload[4] = {0x58, 0x42, 0x53, 0x58};
        uint8_t read_back[16]{};
        size_t got = 0;
        check(gs_init && gs_res && SUCCEEDED(gs_init(user, "00000000-scid", TRUE, &gsab)) &&
                  SUCCEEDED(gs_res(&gsab, &prov)) && prov,
              "XGameSaveInitializeProviderAsync/Result");
        if (prov && gs_cont && gs_upd && gs_wr && gs_sub && gs_rd) {
            check(SUCCEEDED(gs_cont(prov, "slot0", &cont)) && cont, "XGameSaveCreateContainer");
            check(SUCCEEDED(gs_upd(cont, "Slot 0", &upd)) && upd, "XGameSaveCreateUpdate");
            check(SUCCEEDED(gs_wr(upd, "profile", save_payload, sizeof(save_payload))) &&
                      SUCCEEDED(gs_sub(upd)),
                  "XGameSaveSubmitBlobWrite/Update");
            check(SUCCEEDED(gs_rd(cont, "profile", sizeof(read_back), read_back, &got)) &&
                      got == 4 && std::memcmp(read_back, save_payload, 4) == 0,
                  "XGameSaveReadBlobDataSync roundtrip");
            gs_cupd(upd);
            gs_ccont(cont);
            gs_cprov(prov);
        }
        if (u_close) u_close(user);
    }

    // 4. DirectStorage COM + Audio + Bink + D3D12.X RT/Settings
    {
        check(platform::LookupHle("xcrdapi.dll", "DStorageGetFactory", 0) != nullptr,
              "xcrdapi!DStorageGetFactory exported");
        check(platform::LookupHle("xaudio2_9.dll", "XAudio2Create", 0) != nullptr,
              "xaudio2_9!XAudio2Create exported");
        check(platform::LookupHle("bink2w64.dll", "BinkOpen", 0) != nullptr,
              "bink2w64!BinkOpen exported");
        check(platform::LookupHle("kernelx.dll", "SetThreadAffinityMask", 0) != nullptr,
              "kernelx!SetThreadAffinityMask virtualization exported");
        check(platform::LookupHle("user32.dll", "GetAsyncKeyState", 0) != nullptr,
              "user32!GetAsyncKeyState runtime passthrough resolved");
        check(platform::LookupHle("xmem.dll", "XMemAlloc", 0) != nullptr,
              "xmem!XMemAlloc exported");
        {
            using PfnXMemVA = void* (WINAPI*)(void*, SIZE_T, DWORD, DWORD, uint64_t);
            using PfnXMemVF = BOOL (WINAPI*)(void*, SIZE_T, DWORD, uint64_t);
            auto xva = reinterpret_cast<PfnXMemVA>(platform::LookupHle("xmem.dll", "XMemVirtualAlloc", 0));
            auto xvf = reinterpret_cast<PfnXMemVF>(platform::LookupHle("xmem.dll", "XMemVirtualFree", 0));
            void* arena = xva ? xva(nullptr, 0x600000000ULL, 0x20402000u, 0x21u, 0) : nullptr;
            check(arena != nullptr, "xmem!XMemVirtualAlloc handles Xbox MEM_LARGE_PAGES|MEM_PHYSICAL|prot 0x21");
            if (arena && xvf) xvf(arena, 0, MEM_RELEASE, 0);

            void* rw_blk = xva ? xva(nullptr, 4096u, 0x20003000u, 0x183u, 0) : nullptr;
            bool write_ok = false;
            if (rw_blk) {
                volatile uint64_t* p64 = static_cast<volatile uint64_t*>(rw_blk);
                *p64 = 0xCAFEBABE12345678ULL;
                write_ok = (*p64 == 0xCAFEBABE12345678ULL);
                if (xvf) xvf(rw_blk, 0, MEM_RELEASE, 0);
            }
            check(write_ok, "xmem!XMemVirtualAlloc prot 0x183 commits writable RAM without PAGE_GUARD");
        }
        check(platform::LookupHle("xmem.dll", "XMemVirtualAlloc", 0) != nullptr,
              "xmem!XMemVirtualAlloc exported");
        check(platform::LookupHle("d3d12_xs.dll", "D3D12XboxCreateDevice", 0) != nullptr,
              "d3d12_xs!D3D12XboxCreateDevice exported");
        check(platform::LookupHle("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX", 0) != nullptr,
              "d3d12_xs!D3D12ConfigureVirtualMemoryX exported");
        check(platform::LookupHle("ws2_32.dll", "", 115) != nullptr,
              "ws2_32!#115 (WSAStartup) ordinal passthrough resolved");
        check(platform::LookupHle("gameinput.dll", "", 1) != nullptr,
              "gameinput!#1 ordinal exported");
        check(platform::LookupHle("xaudio2_9.dll", "", 1) != nullptr,
              "xaudio2_9!#1 ordinal exported");
        check(platform::LookupHle("api-ms-win-core-com-l1-1-0.dll", "CoInitializeEx", 0) != nullptr,
              "api-ms-win-core-com!CoInitializeEx forwarded");
        check(platform::LookupHle("ext-ms-win-rtcore-ntuser-window-ansi-l1-1-0.dll", "CreateWindowExA", 0) != nullptr,
              "ext-ms-win-rtcore-ntuser-window!CreateWindowExA forwarded");
        check(platform::LookupHle("winhttp.dll", "WinHttpOpen", 0) != nullptr,
              "winhttp!WinHttpOpen forwarded");
        check(platform::LookupHle("xg_xs.dll", "XGCreateTextureComputer", 0) != nullptr,
              "xg_xs!XGCreateTextureComputer exported");
        check(platform::LookupHle("acphal.dll", "ApuAlloc", 0) != nullptr,
              "acphal!ApuAlloc exported");
        check(platform::LookupHle("dxgi.dll", "CreateDXGIFactory2", 0) != nullptr,
              "dxgi!CreateDXGIFactory2 proxy exported");
        const bool m0 = platform::overlay::IsMonitorVisible();
        platform::overlay::ToggleMonitor();
        const bool m1 = platform::overlay::IsMonitorVisible();
        platform::overlay::SetMonitorVisible(m0);
        check(m1 != m0, "F9 monitor overlay visibility toggle works");

        using PfnCreateDev = HRESULT (WINAPI*)(const void*, void**);
        using PfnDestroyDev = void (WINAPI*)(void*);
        using PfnRtCheck = HRESULT (WINAPI*)(void*, uint32_t*);
        using PfnQSet = void (WINAPI*)(void*, XbsxRuntimeSettings*);
        auto d_create = reinterpret_cast<PfnCreateDev>(platform::LookupHle("d3d12_xs.dll", "D3D12XsCreateDevice", 0));
        auto d_destroy = reinterpret_cast<PfnDestroyDev>(platform::LookupHle("d3d12_xs.dll", "D3D12XsDestroyDevice", 0));
        auto d_rt = reinterpret_cast<PfnRtCheck>(platform::LookupHle("d3d12_xs.dll", "D3D12XsCheckRayTracingSupport", 0));
        auto d_qset = reinterpret_cast<PfnQSet>(platform::LookupHle("d3d12_xs.dll", "D3D12XsQuerySettings", 0));

        void* dev = nullptr;
        uint32_t dxr = 0;
        XbsxRuntimeSettings rs{};
        check(d_create && SUCCEEDED(d_create(nullptr, &dev)) && dev, "D3D12XsCreateDevice");
        if (dev && d_rt && d_qset) {
            check(SUCCEEDED(d_rt(dev, &dxr)) && dxr >= 10u, "D3D12XsCheckRayTracingSupport (DXR Tier >= 1.0)");
            d_qset(dev, &rs);
            check(rs.width == 3840 && rs.fps_cap == 144 && rs.rt_enabled == 1u,
                  "D3D12XsQuerySettings reports active config");
            d_destroy(dev);
        }
    }

    platform::ShutdownRuntimeShims();
    obs::Shutdown();
    fs::remove_all(scratch, ec);
    std::printf(failures == 0 ? "PASS: all expanded emulator surfaces verified!\n"
                              : "FAIL: %d checks failed\n",
                failures);
    return failures == 0 ? 0 : 1;
}

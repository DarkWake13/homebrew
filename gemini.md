# Gemini Bring-Up & Change Report (`clean-room`)

**Repository**: `c:\Users\david\Documents\Projects\GTA VI\clean-room` (`https://github.com/DarkWake13/homebrew.git`, branch `main`)  
**Why the uncommitted changes might be overlooked**: All recent out-of-core emulator fixes (`3,226` insertions across `13` C++ source/header files) are currently **uncommitted in the working tree** on top of `HEAD` (`bea30d2`). No `README.md` file was edited (`git diff --stat` shows 0 docs touched).

---

## 1. Git State (`HEAD` = `bea30d2`)

Recent commits already on `main`:
- `bea30d2` — `Fix XMemVirtualAlloc Xbox prot 0x183 mapping (PAGE_READWRITE instead of PAGE_GUARD)`
- `c944ba3` — `Normalize Xbox protection masks (0x21) in XMemVirtualAlloc/VirtualProtect`
- `04edbfe` — `Sanitize Xbox MEM_*/PAGE_* flags in XMemVirtualAlloc/VirtualAlloc + add SEH register/stack diagnostics`
- `853ec92` — `Add F9 monitor panel, F10 emulator settings UI, DXGI Present proxy & GTA VI/V default control mapping`
- `b3c61be` — `Fill xmem, D3D12XboxCreateDevice, WinHTTP/COM/NTUser, WS2_32/ordinal, audio shims & clean crash exit`

Uncommitted working tree changes (`git diff --stat`: **13 files changed, 3,226 insertions(+), 117 deletions(-)**):
- `src/platform/hle_kernelx.cpp` (+1,285 lines net)
- `src/platform/hle_d3d12x.cpp` (+891 lines net)
- `src/loader/loader.cpp` (+710 lines net)
- `src/platform/hle_gdk_surfaces.cpp` (+150 lines net)
- `src/loader/import_binder.cpp` (+120 lines net)
- `src/platform/hle_registry.cpp` (+98 lines) & `src/platform/hle_registry.h` (+22 lines)
- `src/loader/pe_image.cpp` (+28 lines net) & `src/loader/pe_image.h` (+11 lines)
- `src/platform/hle_input.cpp` (+18 lines)
- `src/observability/trace.cpp` (+5 lines)
- `src/graphics/d3d12_device.cpp` (+4 lines)
- `src/runner/xbsx_run.cpp` (+1 line)

---

## 2. Detailed Summary of All Implemented Changes

### A. PE Loader, TLS Isolation & Import Tracing
- **`src/loader/pe_image.h` & `src/loader/pe_image.cpp`**:
  - Extracted full `IMAGE_TLS_DIRECTORY` metadata (`tls_raw_start_rva`, `tls_raw_end_rva`, `tls_index_rva`, `tls_zero_fill`) in `ParsePe`.
- **`src/loader/loader.cpp` & `src/platform/hle_registry.h/.cpp`**:
  - Implemented `RegisterModuleTlsSlot`, `InstallGuestTlsOnCurrentThread`, `GuestTlsSyncBridge`, and `GuestThreadInitBridge` (wired via `SetGuestThreadInitHook`, `SetGuestTlsSyncHook`, `InvokeGuestTlsSyncHook`).
  - Allocated guest TLS blocks at slot index `>= 256` (512-slot table allocated via `HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ...)` so `ntdll!LdrpCleanupThreadTlsData` does not corrupt the process heap on thread teardown).
  - Mirrored `.tls` slot-0 vs. guest EXE TLS blocks using `TlsAlloc()` (`GetGuestTlsStateSlot()` / `GetOrCreateGuestTlsState()`) to prevent host MSVC `/GA` `thread_local` globals from aliasing slot 0 or getting clobbered when host GPU drivers (`D3D12Core.dll`, `nvwgf2umx.dll`) grow `ntdll`'s `ThreadLocalStoragePointer`.
  - Fixed `FilterSeh` / `ChildCrashFilter` return sign (`rc`) and added `SafeReadU64` / `SafeReadU64Raw`, `OnVectoredDiag` (VET/SEH diagnostics), `SEH CxxObj`, `SEH guest_stack`, `SEH real_unwind` (`RtlLookupFunctionEntry` + `RtlVirtualUnwind`), and bounded (max 16) logged continuation past guest `__debugbreak()` (`0xCC` / `EXCEPTION_BREAKPOINT`).
- **`src/loader/import_binder.cpp`**:
  - Added `AllocateTraceWrapper`, `OnTraceImportHit`, and `ShouldSkipTrace` wrapping bound `hle`/`host` imports (plus `xboxbvhbuilder` tracing) into `TraceImportCall`.
- **`src/observability/trace.cpp` & `src/runner/xbsx_run.cpp`**:
  - Flushed `g_sink` on every emitted log entry and flushed `stdout` immediately after printing active config summary.

### B. `kernelx.dll` / `xmem.dll` / `xgameruntime.dll` / Win32 VFS & Threading (`src/platform/hle_kernelx.cpp`)
- **Child Thread Bring-Up**: Implemented `GuestChildThreadEntry` (`CreateThread`) and `Hle_BeginThread` / `GuestBeginThreadEntry` (`_beginthreadex`) + `RunChildWithSeh` so spawned worker/render threads receive guest TLS + SEH protection; added `Hle_SetUnhandledExceptionFilter` and `Hle_TerminateProcess`.
- **Virtual Memory & Scatter Mapping**:
  - Updated `SanitizeAndVirtualAlloc`, `GetVirtualAlloc2Fn`, `Hle_VirtualFree`, `Hle_XMemMapPhysicalPages`, and `Hle_XMemUnmapPhysicalPages` to support Windows 10/11 virtual memory placeholders (`MEM_RESERVE_PLACEHOLDER` `0x40000`, `MEM_PRESERVE_PLACEHOLDER` `0x2`, `MEM_REPLACE_PLACEHOLDER` `0x4000`).
  - Implemented `Hle_XMemMapPhysicalPagesScatter(void** va_array, SIZE_T num_pages, const ULONG_PTR* page_array)` grouping contiguous 64 KB spans and committing/replacing placeholders cleanly (previously aliased to `Hle_XMemMapPhysicalPages`, which failed on stack pointer arrays).
  - Added `Hle_GetSystemInfo`, `Hle_GetNativeSystemInfo`, `Hle_GlobalMemoryStatusEx`, `Hle_VirtualQuery`, `Hle_HeapCreate`, `Hle_LocalAlloc`, `Hle_TlsAlloc`, `Hle_FlsAlloc`.
- **File System Path Virtualization & Synthetic `HMODULE`s**:
  - Implemented `GetEffectiveGuestCwd`, `ResolveGuestPathUtf8`, and wrapped ANSI/Wide file APIs (`GetFileAttributes*`, `GetFileAttributesEx*`, `SetFileAttributes*`, `FindFirstFile*`, `CreateDirectory*`, `RemoveDirectory*`, `DeleteFile*`, `MoveFile*`, `GetFullPathName*`, `GetCurrentDirectory*`).
  - Added `LookupSynthHleHandle` / `ResolveSynthHleHandleName` in `Hle_LoadLibrary*` and `Hle_RtlPcToFileHeader`.
- **Debug/Bring-Up Diagnostics**:
  - Added `RecordAllocTrace`, `RecordHleCallTrace`, `DumpCrashDiagnostics`, `TraceImportCall`, `RawErrPrintf`, and a bounded diagnostic `PageHeap` wrapper (`PhAlloc` / `PhLookup` on `Hle_HeapAlloc` / `Hle_Malloc*`). *(Needs env-var gating before final commit.)*

### C. D3D12.X COM Proxy, Clang/MSVC ABI Translation & Hardware Bring-Up (`src/platform/hle_d3d12x.cpp`, `src/graphics/d3d12_device.cpp`)
- **Device Init & Pre-Warm**: Fixed `CreateBestDevice` logging and pre-warmed `GetState().InitLocked()` inside `RegisterD3D12XsShims()` (`NVIDIA GeForce RTX 3090`, FL `12_2`, SM `6.8`, bindTier `3`, heapTier `2`).
- **Universal COM Proxy + `sret` ABI Translation**:
  - Built 200-slot x64 vtable trampoline (`GetDeviceProxyVtbl`, `WrapComProxy`, `AsComProxy`) and `PrepareComSlotCall` handling Clang vs. MSVC x64 `sret` register conventions (`rcx <-> rdx` swap for `> 8B` struct returns like `GetCustomHeapProperties` and `GetResourceAllocationInfo`; `RAX` return wrappers for `<= 8B` struct returns like `GetAdapterLuid` and `GetCPUDescriptorHandleForHeapStart` / `GetGPUDescriptorHandleForHeapStart`).
  - **Desktop vs. Xbox Vtable Isolation**: Restricted `WrapComProxy` fallthrough `max_slots` to **`44`** for `"ID3D12Device"` and **`60`** for `"ID3D12GraphicsCommandList"` so unimplemented Xbox `d3d12_xs.h` slots (`>= 44` / `>= 60`) never mis-dispatch into mismatched Desktop `ID3D12Device1..14` / `ID3D12GraphicsCommandList1..10` slots.
- **Implemented Device / Descriptor / CommandList Shims**:
  - `Hle_Device_QueryInterface` (`Slot[0]`, returning `HleDxgiDevice` for `IID_IDXGIDevice`).
  - `Hle_Device_CreateDescriptorHeap` (`Slot[14]`): clamps shader-visible `CBV_SRV_UAV` `1,245,184` (`0x130000`) -> `1,000,000` Desktop Tier cap, detects Xbox placed descriptor heap bases, and translates handles via `TranslateGuestCpuHandle` across `Slot[17..24]` and `ID3D12GraphicsCommandList::Slot[28, 46..50]`.
  - `SanitizeXboxResourceDesc` + `Hle_Device_GetResourceAllocationInfo` (`Slot[25]`): strips Xbox-only resource flags (`0x300005` -> desktop bits) and computes 64 KB-aligned fallback if `SizeInBytes == UINT64_MAX`.
  - `SanitizeComResourceArg`: guards `Slot[18..21]` (`CreateSRV/UAV/RTV/DSV`) against stale non-COM/image `pResource` pointers by clamping invalid pointers to `nullptr` (`null` descriptors).
  - `Hle_Device_CreateCommandQueueX` (`Slot[48]`), `Hle_Device_CreatePipelineStateX` + `HleDummyPipelineState` (`Slot[62]`), `Hle_Device_CreateShaderResourceViewX` (`Slot[70]`), `Hle_Device_CreateCommandListX` (`Slot[73]`), `Hle_Device_SetFrameIntervalX` / `ScheduleFrameEventX` / `WaitFrameEventX` (`Slot[78..80]`).
  - `Hle_D3D12SerializeRootSignature` & `Hle_D3D12SerializeVersionedRootSignature`: strips unsupported Xbox root signature flags (e.g., `0x3000000`) and retries (`0x80070057` -> `S_OK`).

### D. DirectStorage (`xcrdapi.dll`) & `IGameInput` (`src/platform/hle_gdk_surfaces.cpp`, `src/platform/hle_input.cpp`)
- Added `XbsxDsFile`, `XbsxDsStatusArray`, `XbsxDsQueue`, and `XbsxDsFactory` (`OpenFile`, `CreateStatusArray`, `SetStagingBufferSize`, `SetDebugFlags`, and diagnostic `Slot07`/`09`/`10`/`11`) opening all `.rpf` archives via clean-room VFS (`IDStorageFactory::OpenFile` succeeded across `appdata0.rpf`, `common.rpf`, `movies.rpf`, `shaders.rpf`, `anim.rpf`, etc.).
- Added diagnostic logging to `IGameInput` methods in `src/platform/hle_input.cpp`.

---

## 3. Verified Runtime Milestones Achieved

In the latest Release build (`build\Release\xbsx_run.exe --pso-cache=outcore-pso-cache --execute "C:\Users\david\Documents\Projects\GAME\game\game\game_scarlett_master.exe"`):
1. All 7 guest DLLs + main EXE (`587` imports, `299,257` `RUNTIME_FUNCTION`s) load and bind with `trap=0`.
2. `D3D12XboxCreateDevice` succeeds on `NVIDIA GeForce RTX 3090` (`FL=12_2`).
3. Memory placeholder reservations (`0xb900000`, `VirtualFree` placeholder splits, `XMemAllocatePhysicalPages`, `XMemMapPhysicalPages`, `XMemMapPhysicalPagesScatter`) succeed.
4. Direct + 4 Async Compute queues (`CreateCommandQueueX`), command allocators, ~498 command lists (`CreateCommandListX`), 5 descriptor heaps, null SRV/UAV/CBV/RTV descriptors, and `GetResourceAllocationInfo` (`3840x2160`) succeed.
5. `XboxBvhBuilder.dll` compiles its embedded `DXBC` compute shaders to **`S_OK`** on the RTX 3090 (`CreatePipelineStateX`) after root-signature flag sanitization.
6. Execution advances past BVH builder initialization (`0x247xxxx`) into DirectStorage setup (`CreateStatusArray` x20, `Slot10` x21, `XMemMapPhysicalPagesScatter` `0x1a40` pages -> `0x1CD671F0000`).

---

## 4. Exact Current Stopping Point & Immediate Next Tasks

1. **Immediate crash**: `SEH exception code=0xc0000005` at `game_scarlett_master.exe+0x28c9a08` (`mov rcx, [rsi+18h]; mov rax, [rcx]; call [rax+18h]` with `rcx == 0`).
   - **Confirmed cause**: `IDStorageFactory::Slot10` (`XbsxDsFactory::Slot10` in `src/platform/hle_gdk_surfaces.cpp`) is called 21 times with `GUID={3c02cb0c-c050-4195-99a1-a1ce94ba33c5}` and `a2` pointing at `&obj[i].queue` (`rsi+0x18`), but `Slot10` currently returns `S_OK` without writing `*reinterpret_cast<void**>(a2) = new XbsxDsQueue{}`.
   - **Next action**: Populate `*reinterpret_cast<void**>(a2)` in `XbsxDsFactory::Slot10` (and verify `XbsxDsQueue` slots starting at `Slot[3]`/`+0x18`), rebuild `Release xbsx_run`, and continue the runtime error-driven bring-up loop.
2. **Pre-commit cleanup & verification (once bring-up finishes)**:
   - Gate bring-up diagnostics (`PageHeap`, `AllocateTraceWrapper` verbose logging, bounded `__debugbreak()` bypass) cleanly behind env flags (`XBSX_PAGEHEAP=1`, `XBSX_TRACE_IMPORTS=1`) while keeping all functional fixes active by default.
   - Verify full `Debug` & `Release` builds (`0` warnings) and run all clean-room test targets (`surfaces_demo.exe`, `emu_bench_demo.exe`, `smoke.exe`, `exec_prep_demo.exe`).
   - Clean temporary `outcore-*` files, commit working tree changes cleanly, and push to `origin/main`.

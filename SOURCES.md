# Provenance Log

Every external fact used in this workspace traces to an entry here. All public /
licensed material (see `TAINT-POLICY.md`). Accessed 2026-12-06 unless noted.

## Hardware (Xbox Series X|S)
- Xbox Wire — "A Closer Look at How Xbox Series X|S Integrates Full AMD RDNA 2 Architecture" — https://news.xbox.com/en-us/2020/10/28/a-closer-look-at-how-xbox-series-xs-integrates-full-amd-rdna-2-architecture/
- Xbox Wire — "Xbox Series X|S Technology Glossary" — https://news.xbox.com/news/xbox-series-x-glossary
- AnandTech — "The Xbox Series X Review" (memory bandwidth / split pool) — https://www.anandtech.com/show/16217/the-xbox-series-x-review-ushering-in-next-gen/2
- Wikipedia — "Xbox Series X and Series S" — https://en.wikipedia.org/wiki/Xbox_Series_X_and_Series_S

## Graphics translation (D3D12 → Vulkan)
- vkd3d-proton (HansKristian-Work) — https://github.com/HansKristian-Work/vkd3d-proton
- vkd3d-proton architecture overview (DeepWiki) — https://deepwiki.com/HansKristian-Work/vkd3d-proton
- Phoronix — "VKD3D-Proton 3.2 Released With DXIL-SPIRV Overhaul" (2026-12-04) — https://phoronix.com/news/VKD3D-Proton-3.2

## Shader translation (DXIL ↔ SPIR-V)
- dxil-spirv (HansKristian-Work) — https://github.com/hanskristian-work/dxil-spirv
- Themaister blog — "My personal hell of translating DXIL to SPIR-V – part 1" — https://themaister.net/blog/2021/09/05/my-personal-hell-of-translating-dxil-to-spir-v-part-1/
- Microsoft DirectX blog — "DirectX Adopting SPIR-V" (SM 7.0 direction) — https://devblogs.microsoft.com/directx/directx-adopting-spir-v/

## Platform (GDK / GameCore)
- Microsoft GDK (binary release repo) — https://github.com/microsoft/GDK
- Xbox-GDK-Samples (public samples) — https://github.com/microsoft/Xbox-GDK-Samples
- MS Learn — "What is the Microsoft Game Development Kit?" — https://learn.microsoft.com/en-us/gaming/gdk/docs/gdk-dev/intro/introduction
- MS Games blog — "GDC 2026: Get your PC game ready for Xbox in one day" (winget install, docs public) — https://developer.microsoft.com/games/articles/2026/03/gdc-2026-press-start-get-your-pc-game-ready-for-xbox-in-one-day/

## Prior art — compatibility layers / emulation
- XSEmu (open-source Series X|S compatibility layer, v0.4.0 2026-12-02) — https://xsemu.org/
- VideoCardz — "XSEmu brings multiple Xbox Series emulators into a single PC launcher" — https://videocardz.com/newz/xsemu-brings-multiple-xbox-series-emulators-into-a-single-pc-launcher
- Windows Central — "Xbox Series X|S games are starting to run on PC…" — https://www.windowscentral.com/gaming/xbox/xbox-series-x-s-games-are-starting-to-run-on-pc-and-a-microsoft-leak-could-accelerate-things
- xemu (original Xbox emulator — mature prior art, different target) — https://en.wikipedia.org/wiki/Xemu_(emulator)

## Prior art — static recompilation technique
- N64: Recompiled (Wiseguy) — https://github.com/N64Recomp/N64Recomp and wiki — https://github.com/N64Recomp/N64Recomp/wiki
- Hackaday — "Static Recompilation Brings New Life To N64 Games" — https://hackaday.com/2024/05/21/static-recompilation-brings-new-life-to-n64-games

## Reference-implementation reading (doc 06, accessed 2026-12-06)
- vkd3d-proton README + CHANGELOG + AGENTS.md — https://github.com/HansKristian-Work/vkd3d-proton  (DeepWiki page was HTTP 429, not read)
- themaister — "My personal hell of translating DXIL to SPIR-V" parts 1–2 — https://themaister.net/blog/2021/09/05/my-personal-hell-of-translating-dxil-to-spir-v-part-1/
- dxil-spirv README + DESCRIPTORS.md + dxil_spirv_c.h — https://github.com/HansKristian-Work/dxil-spirv
- XSEmu site: main, /how-it-works/, /docs/, /download/ — https://xsemu.org/  (self-reported; GPL-3 and not clean-room — architecture ideas only, no source ingestion)

## RDNA2 decoder tooling (verified 2026-12-06)
- **LLVM toolchain in use: AMD ROCm / HIP SDK 7.2** (ROCm LLVM fork, v21.0.0git) —
  installed at `C:\Program Files\AMD\ROCm\7.2\bin` (llvm-mc, llvm-objdump, clang).
  Source: AMD HIP SDK for Windows download page
  https://www.amd.com/en/developer/resources/rocm-hub/hip-sdk.html → installer
  `AMD-Software-PRO-Edition-26.Q3-Win11-For-HIP.exe` (direct:
  https://download.amd.com/developer/eula/rocm-hub/AMD-Software-PRO-Edition-26.Q3-Win11-For-HIP.exe ,
  ~1.63 GB, AMD-signed, EULA-gated). AMD-official; LLVM parts are
  Apache-2.0-with-LLVM-exception. We shell out to the binary — no source ingested.
  **VERIFIED:** its llvm-mc lists the `amdgcn` target and does a byte-exact gfx1030
  round trip (`v_mov_b32_e32 v0,v1 ↔ [0x01,0x03,0x00,0x7e]`).
- **CAUTION — stock LLVM.org Windows release has NO AMDGPU backend** (and ships no
  llvm-mc). Verified on LLVM 23.1.7 (`LLVM.LLVM` winget pkg): targets are only
  aarch64/arm/bpf/nvptx/riscv/thumb/wasm/x86. Do NOT use it for RDNA2.
- LLVM AMDGPU disassembler (gfx1030) — https://llvm.org/docs/AMDGPU/AMDGPUAsmGFX1030.html  (Apache-2.0 w/ LLVM exception)
- AMD machine-readable ISA + IsaDecoder API — https://gpuopen.com/machine-readable-isa/ ; https://gpuopen.com/learn/using-isadecoder-api/ ; repo https://github.com/gpuopen-tools/isa_spec_manager  (MIT)
- AMD RDNA2 ISA reference (PDF) — https://gpuopen.com/ (RDNA 2 shader ISA guide; verified 2026-12-08 for `s_mov_b64` 32-bit literal zero/sign-extension, `v_permlanex16_b32` nibble mapping, `v_ffbh_u32`/`s_flbit_i32_b32` MSB leading-zero count, `v_sin_f32`/`v_cos_f32` normalized `[0,1)` cycle units `radians = 2π·src`, `s_bfe_{u,i}32` `[width:offset]` bit packing, VOP3P `v_pk_*_f16` `op_sel_hi` inline half broadcast, and 10-bit `v_cmp_class_f{32,16}` IEEE mask layout)
- Radeon GPU Analyzer (RGA) — official/free; used as a validation oracle
- Mesa ACO/RADV + addrlib (MIT) — cross-reference decode + tiling
- Siblings, real but GPL/provenance-risky (ideas only, DO NOT ingest): https://github.com/nullbrik/RageForge (license unclear; first repo taken down 2026-11-23; RAGE/GTA-specific); https://github.com/pablogonz12/Scarlight (GPL-shaped, early)
- **AmericasLauncher** (`isaac-btw/AmericasLauncher`) — https://github.com/isaac-btw/AmericasLauncher (accessed 2026-12-08; public README/`runners.json` custom-runner schema & `controls.ini` settings conventions only — zero source ingested)
- **Microsoft GameInput API** (`GameInput.h`, Win11 SDK 10.0.26100.0 & MS Learn `IGameInput` / `GameInputGamepadButtons` docs) — https://learn.microsoft.com/en-us/gaming/gdk/docs/features/common/input/overviews/input-overview

## Context (legal / scene) — not technical inputs
- XDA — GTA VI Xbox executable leak + DMCA takedown of Leonida + ~3,009 repos — https://www.xda-developers.com/gta-6-xbox-executable-leaked-opening-door-for-pc-recompilation-projects-begin-testing/

_Note: context entries are logged for situational awareness only; no code or
design in this workspace derives from any leaked material._

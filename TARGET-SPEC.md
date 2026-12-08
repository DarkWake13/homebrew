# Target Host Spec

This build optimizes for **one specific machine**, not arbitrary PCs. That is a
deliberate scope decision (see the single-target principle in
`research/04-architecture-and-roadmap.md`). Detected 2026-12-06.

## The target

| Part | Detail | Relevance |
|---|---|---|
| **CPU** | AMD Ryzen 9 9950X — **Zen 5**, 16C/32T, 4.3 GHz base | Superset of console Zen 2 |
| **RAM** | ~94 GB DDR5 (2×48 GB; reported 4800 MT/s, 6400 kit — EXPO likely off, irrelevant) | ~7× console's game budget |
| **GPU (primary)** | **NVIDIA RTX 3090**, Ampere, **24 GB**, drives main display @ 2560×1440 | The real target; NVIDIA, not RDNA2 |
| GPU (secondary) | NVIDIA RTX 3060 Ti, 8 GB | Spare; could host instrumentation/offload |
| GPU (iGPU) | AMD Radeon (Zen 5 **RDNA2** integrated), ~2 GB | **Shader-validation oracle** (console GPU family) |
| virtual adapters | Meta Virtual Monitor, Parsec Virtual Display | Ignore — VR/streaming shims, not GPUs |
| **OS** | Windows 11 Home, build 26300 | Recent; full D3D12 Ultimate + DirectStorage |

## Per-component consequences

### CPU (Zen 5, 16C/32T)
- **Feature floor: known-cleared.** Zen 2 ⊂ Zen 5 (AVX2, BMI, … all present;
  AVX-512 present but unused by target). → the runtime feature-detect +
  trap-and-emulate path from `research/01-hardware.md` is **dropped**; assume the
  floor at compile time.
- **Topology: huge headroom.** Console 7 game cores → map onto 16 physical cores.
  Dedicate a core set to game threads, reserve others for the translation layer,
  BCPack decode, and logging. We can afford **verbose instrumentation** by default
  during bring-up without contending with the game.
- Compile our own layer with `-march=znver5` (or MSVC `/arch` equivalent). No
  multi-arch dispatch.

### Memory (~94 GB)
- Console ~13.5 GB unified → host has 24 GB VRAM + 94 GB RAM. **Unified-memory
  shadowing is effectively free**; residency pressure ≈ nil. Keep generous
  staging/upload rings and CPU-side shadow copies; don't micro-optimize residency
  early.
- The box also **qualifies for the VRAM-in-place-over-ReBAR** path a reference
  layer gates behind ≥32 GB RAM, Win11 24H2+, RTX 30+, and D3D12 GPU upload heaps:
  94 GB + Win11 26300 (newer than 24H2) + RTX 3090 all clear it. Keep it as an
  option, not a default (see `research/06-reference-implementations.md`).

### GPU (NVIDIA Ampere primary)
- **No free D3D12-native "AMD path."** RDNA2 shader intrinsics require real
  translation. Shaders compile **Wave32** (warp-32); **no Wave64 permutation** for
  the target.
- **Feature mapping, not fallbacks.** Ampere = DX12 Ultimate: mesh shaders, VRS
  tier 2, DXR 1.1, sampler feedback — map console features onto these directly.
- **BCPack compute decode** tuned for Ampere (warp-32, SM occupancy), not RDNA.
- **iGPU as validation oracle.** Bring the shader path up on the RDNA2 iGPU first
  (least translation, console-closest) to separate *shader-translation* bugs from
  *NVIDIA-driver* bugs; then retarget the 3090 for performance. Works for either
  the Vulkan (Route B) or D3D12-native route.

## Scope deleted by going single-target
- Runtime CPU feature detection + trap-emulate → compile-time assumption.
- Multi-vendor / multi-wave-width shader permutations → one (NVIDIA Wave32),
  plus iGPU validation builds.
- GPU fallback paths / portability matrix → gone.
- Residency pressure handling → deferred (abundant memory).

## Note
This is a strong dev box: 16C / 94 GB / 24 GB VRAM means the game, the full
translation layer, **and** heavy instrumentation can run simultaneously without
starving anything. The observability subsystem (`research/05-observability.md`)
can therefore default to verbose during bring-up.

_Last updated: 2026-12-06_

# Clean-room benchmark guests

Both benchmarks are **own-authored Xbox Series X guest PEs**: they link *only* against the
clean-room `.def` import stubs (`kernelx.dll`, `xgameruntime.dll`, `xcrdapi.dll`,
`d3d12_xs.dll`) plus the static `/MT` CRT, so they cannot run on native Windows — they
execute strictly inside this emulator, through the same loader + HLE surface a real
Scarlett title uses. They contain no game material; they are clean-room test content built
against the public GDK-shaped ABI in [`../platform/xbsx_abi.h`](../platform/xbsx_abi.h).

| Guest | Source | Purpose |
|-------|--------|---------|
| `xbsx_bench`  | [`xbsx_bench_guest.cpp`](xbsx_bench_guest.cpp)   | Correctness + modest stress. Deterministic RDNA2 compute verify, lifted 3D VS/PS scene, write-watch sanity. Passes at high FPS. |
| `xbsx_bench2` | [`xbsx_bench2_guest.cpp`](xbsx_bench2_guest.cpp) | **Unified-memory saturation.** Built to push a discrete PC GPU to its limits using Series X unified-memory idioms. |

## Why `xbsx_bench2` exists

`xbsx_bench` proves the pipeline works but barely loads a high-end PC (VRAM ~0.16 GB,
one pipeline, hundreds of FPS). `xbsx_bench2` targets the hardest thing about emulating
Scarlett on a PC: its **unified memory**.

Xbox Series X has one 16 GB GDDR6 pool shared by CPU and GPU. A title allocates a large
resident working set once, then the CPU writes fresh geometry/instance/stream data
straight into buffers the GPU reads the same frame — zero staging, zero copies. On a PC
with a discrete GPU the layer must instead keep that pool resident in VRAM and, every
frame, re-upload over PCIe **only the pages the CPU dirtied** (`MEM_WRITE_WATCH`).

`xbsx_bench2` reproduces exactly that pattern:

1. **Resident pool** — allocates a multi-GB set of `XMemAlloc` tiles and dispatches compute
   on each so every tile gets its persistent DEFAULT-heap VRAM mirror. Resident VRAM
   climbs 1:1 with pool size (measured: 1 GB → 1.02 GB, 4 GB → 4.02 GB on an RTX 3090).
2. **Per-frame dirty streaming** — the 7 console worker cores rewrite a configurable
   fraction of the pool each frame (the "new chunk streamed in" case), dirtying those
   pages. Write-watch re-uploads only them; the rest stay resident (measured 65–76%
   kept-resident at 12–25% stream, ~2.7–3.0 GB/s sustained PCIe upload).
3. **Compute + scene on top** — heavy Scarlett transcendental compute across a rotating
   set of resident tiles, plus the lifted RDNA2 3D scene (windowed mode).

The headline metrics in the final report are **resident VRAM**, **dirty-upload bandwidth**,
and **percent of the pool kept resident** — i.e. how well the unified-memory emulation
avoids redundant PCIe traffic.

## Running through the loader

The guest streams its two cooked Scarlett compute shaders from `G:\`, so mount the shader
corpus with `--mount-g`. Flags after the guest path are forwarded to the guest.

Headless (compute + memory path, no window):

```
xbsx_run.exe run xbsx_bench2.exe --execute \
  --mount-g="<repo>/research/testdata/xbox-shaders" \
  --headless --pool-gb=4 --seconds=10
```

Live / windowed (adds the 3D scene, HUD and frame-time sparkline):

```
xbsx_run.exe run xbsx_bench2.exe --execute \
  --mount-g="<repo>/research/testdata/xbox-shaders" \
  --pool-gb=12 --seconds=30
```

### Flags (defaults in parentheses)

| Flag | Meaning |
|------|---------|
| `--pool-gb=N` (12)        | Unified working set made VRAM-resident. Auto-capped to `vram_budget − 2 GB`. Push higher to find the eviction ceiling. |
| `--tile-mb=N` (256)       | Size of each tile = one VRAM mirror buffer. |
| `--stream-pct=N` (12)     | % of the pool the CPU re-streams (dirties) each frame → PCIe upload pressure. |
| `--compute-passes=N` (64) | Transcendental compute passes per compute tile per frame → GPU occupancy. |
| `--compute-tiles=N` (6)   | How many tiles get the heavy compute pass each frame. |
| `--grid=N` (384)          | Render-scene grid resolution (`(N+1)²` verts/layer). |
| `--layers=N` (4)          | Scene layers drawn per frame. |
| `--seconds=F` (20) / `--frames=N` | Run duration. |
| `--headless`              | Skip the swapchain/scene (compute + memory only). |
| `--vsync`                 | Present with vsync instead of tearing. |

Allocation is best-effort: if `XMemAlloc` or a VRAM mirror hits this machine's memory
ceiling, the guest keeps the tiles it got and reports that — the real hardware limit is
itself a valid result.

Tune the stress mix to taste: raise `--pool-gb` toward the VRAM budget to saturate
residency, `--stream-pct` to saturate PCIe upload, `--compute-passes`/`--compute-tiles`
to saturate the shader cores.

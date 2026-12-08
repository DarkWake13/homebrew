# src/ — Compatibility layer (code)

Clean-room, single-target (see [`../TARGET-SPEC.md`](../TARGET-SPEC.md)) userspace
compatibility layer for native x86-64 Xbox Series binaries. Design lives in
[`../research/`](../research); this tree is the implementation.

## Module layout (planned)

| Dir | Component | Status |
|---|---|---|
| `observability/` | #0 — tracing, metrics, validation, crash handling | **compiles + runs** |
| `loader/` | PE/package loader; four-outcome import resolution; execution host | **full PE64 map + GameDll/HLE/host/thunk IAT bind + per-section W^X + .pdata + .tls + SEH worker exec (`LoadAndRun`)** |
| `platform/` | GDK/GameCore OS shims (`kernelx`, `xgameruntime`, `xcrdapi`, `d3d12_xs`, safe `KERNEL32`) | **compiles + runs (real `XMemAlloc`, VFS DirectStorage, persistent RTX 3090 D3D12.X bridge)** |
| `graphics/` | D3D12.X → native D3D12 (Route A) + `PipelineManager` | **real device + multi-threaded disk-cached `PipelineManager` + live compute/graphics PSOs** |
| `shaders/` | RDNA2 ISA → HLSL → DXC → DXIL lifting (+ Wave64, NGG) | **11-shader Xbox Scarlett corpus (790 insts): 95.6% scalar / 98.7% wave-native / 99.2% wave32/64 (100.0% real shader-body insts); 5/5 live RTX 3090 dispatch verified (`realisa_dispatch_demo`) — see [`07`](../research/07-real-isa-coverage.md) / [`08`](../research/08-cfg-recovery.md) / [`09`](../research/09-wave-exec-model.md)** |
| `memory/` | unified→split residency (`MEM_WRITE_WATCH` dirty-page tracking) | **real `VirtualAlloc(..., MEM_WRITE_WATCH)` + `GetWriteWatch` coalesced `FlushDirtyRanges` (>99% PCIe traffic eliminated in bench)** |
| `vfs/` | title storage → user's unpacked host files (base + overlay) | **real Win32 `CreateFile`/`ReadAt`/`WriteSeq`/`Seek`/`Size` with base + overlay resolution** |
| `runner/` | `xbsx_run.exe` CLI emulator launcher | **compiles + runs (`xbsx_run <exe> [--mount-g=...] [--pso-cache=...]`)** |
| `bench/` | standalone `.def`-linked Xbox guest PE (`xbsx_bench.exe`) + `emu_bench_demo.exe` | **compiles + passes cold & warm 120-frame compute+graphics GPU runs inside `LoadAndRun`** |

Build order follows the component priority in
[`../research/04-architecture-and-roadmap.md`](../research/04-architecture-and-roadmap.md):
observability + the test-app fixture first, graphics/shaders next.

## Build status — COMPILES + SMOKE TEST PASSES (2026-12-06)

Seven libs — `observability`, `platform`, `loader`, `graphics`, `shaders`,
`memory`, `vfs` — compile and link (MSVC 19.51, Windows SDK 10.0.26100, CMake
4.2.3), and the `smoke` exe runs the full lower stack end to end: trace sink →
HLE registry → four-outcome resolver → `gfx::RunShaderWarmUp` +
`shaders::Translate` → VFS mount/resolve (overlay-beats-base, verified) →
residency alloc/free → end-of-session unimplemented-by-hits report — all in
`build/Debug/smoke-logs/session.jsonl`.

`graphics/`, `shaders/`, `memory/`, and `vfs/` are in the build as **compiling
interface stubs**: every signature type-checks and the smoke test exercises
them, but they do no real translation / allocation / file I/O yet. `testapp/`
remains interface/skeleton. GDK not installed yet (not needed until the platform
shims and the test-app fixture).

`shaders/rdna2_decoder.{h,cpp}` is the first piece of *real* work wired up: it
shells out to `llvm-mc` (LLVM AMDGPU backend) to disassemble/encode gfx1030 ISA.
`FindLlvmMc` locates the toolchain automatically — preferring **AMD ROCm's**
llvm-mc (`C:\Program Files\AMD\ROCm\<ver>\bin`), which is the build that actually
ships the AMDGPU target; the stock LLVM.org Windows release does NOT (see
`../SOURCES.md`). An `XBSX_LLVM_MC` env var overrides.

**Verified working (2026-12-06):** `rdna2_roundtrip.exe` does a byte-exact
`asm → bytes → asm` round trip through ROCm 7.2's llvm-mc —
`v_mov_b32_e32 v0, v1 → [0x01,0x03,0x00,0x7e] → v_mov_b32_e32 v0, v1`, **PASS** —
then parses the disassembly into a structured `Rdna2Program` (`DisassembleToProgram`).

The whole shader pipeline now has a working **end-to-end vertical slice**, each
stage proven through our own code by a small exe:

```
RDNA2 bytes ─►(rdna2_decoder: llvm-mc)─► Rdna2Program ─►(shader_lifter)─► HLSL ─►(dxc_compiler: DXC)─► DXIL
     rdna2_roundtrip ….……………………………………………………………… lift_demo ……………………………………………………… dxc_roundtrip
```

- `shaders/rdna2_decoder.{h,cpp}` — disassemble/encode gfx1030 + structured parse.
- `shaders/dxc_compiler.{h,cpp}` — HLSL → DXIL via the Windows SDK's dxc.exe
  (`dxc_roundtrip` proves a trivial `ps_6_6` → 2516-byte DXBC container).
- `shaders/shader_lifter.{h,cpp}` — `Rdna2Program` → HLSL. Table-driven, with a
  strict rule: only emit HLSL when every operand renders to something valid,
  else `// UNHANDLED` + a counter bump (the lift's own self-writing to-do list).
  Coverage so far: moves, integer/float binops, "rev" shifts, unsigned/signed
  min/max, single-operand float intrinsics (rcp/sqrt/rsq/floor/ceil/trunc/frac/
  sin/cos/exp2/log2), fused multiply-add (fma/mad), bitwise not, int↔float
  converts, bit-scan (firstbithigh/low), popcount, bitreverse, 3-input
  min/max/median across unsigned/signed/float, plain scalar shifts
  (lshl/lshr/ashr), 3-input integer combines (or3/xor3/and_or/lshl_or/add3/
  lshl_add), high multiply (`v_mul_hi_u32`/`_i32` via a 64-bit intermediate),
  bitfield extract/insert (`v_bfe_u32`/`v_bfi_b32`) and funnel shift
  (`v_alignbit_b32`), and **compare + select predication (`v_cmp_*`
  unsigned/signed/float → a condition, `v_cndmask_b32` → select)** — VCC is
  modeled as a `uint` 0/1, valid in the current single-invocation
  (`numthreads(1,1,1)`) model, designed from the public RDNA2 ISA semantics.
  `_e32`/`_e64` encoding suffixes are normalized so one table entry covers both.
  `lift_demo` lifts a 4-instruction program; `lift_coverage_demo` lifts a
  50-instruction program spanning all the families above with **0 unhandled and
  the generated HLSL compiling to DXIL via DXC** (verified 2026-12-07) — **PASS**.

  **Global memory (first slice):** `global_load_dword` / `global_store_dword`
  (and the `flat_*` forms) lift to a `RWByteAddressBuffer _xbsx_mem : register(u1)`
  — the 64-bit `v[A:A+1]` address pair's low dword is used as a byte offset (a
  documented flat-addressing simplification), with the `offset:N` immediate folded
  in. The `u1` buffer is only declared when a program actually touches memory, so
  memory-free shaders keep a `u0`-only root signature (`pso_demo` unchanged).
  Multi-dword `dwordx2`/`dwordx4` loads/stores are handled too: a load spreads the
  `Load2`/`Load4` vector across the destination register range (`v[8:9]`,
  `v[10:13]`), and a store packs the source registers into a `uintN`. **Verified
  2026-12-07 (`mem_demo`):** a 9-instruction load/compute/store program mixing
  dword and `dwordx2`/`x4` ops lifts with **0 unhandled**, emits the right
  `.Load/.Load2/.Load4` and `.Store/.Store2` with offsets, and **compiles to
  DXIL** — **PASS**.

  **LDS:** `ds_read_b32`/`b64`/`b128` and `ds_write_b32`/`b64`/`b128` lift to a
  `groupshared uint _xbsx_lds[8192]` array (32 KB, the gfx1030 per-group max,
  emitted only when used), indexing by `(addr + offset) >> 2` (byte address →
  dword index); the multi-dword forms compute the index once and spread/gather
  consecutive words across the register range.

  **Atomics:** LDS atomics (`ds_add_u32`, `ds_and/or/xor_b32`, `ds_min/max_u32`)
  lower to the groupshared `Interlocked*` intrinsics, and global atomics
  (`global_atomic_add/and/or/xor/umin/umax`) to the matching
  `RWByteAddressBuffer.Interlocked*` methods — both honoring `offset:N`. The
  **return forms** (`ds_*_rtn_*` and the `glc` global atomics, which carry a
  leading destination register) lower to the 3-argument `Interlocked*(dest, value,
  old)` overload so the pre-op value lands in the dst register.

  **Buffer (MUBUF) loads/stores:** `buffer_load_dword` / `buffer_store_dword`
  (through a `V#` descriptor in `s[0:3]`) lift to `_xbsx_mem.Load`/`Store` at byte
  address `vaddr + soffset + offset:N` — `vaddr` dropped on `off`, `soffset` on the
  literal 0, with `offen`/`idxen` modifiers tolerated. First-slice simplification:
  the descriptor is treated as the buffer base (its stored base/stride/num-records
  are not modeled yet). The multi-dword `buffer_load/store_dwordx2/x4` forms reuse
  the same `LoadN`/`StoreN` spread/pack as the global path. `mem_demo` is now a
  25-instruction program mixing global dword/`x2`/`x4`, LDS `b32`/`b64`, LDS+global
  atomics (non-returning and return), and MUBUF loads/stores (dword + `x2`/`x4`) —
  **0 unhandled, 30 checks, compiles to DXIL**. (Typed/image loads remain TODO.)

  **Constant-buffer reads (stage I/O, first slice):** `s_buffer_load_dword` /
  `dwordx2` / `dwordx4` — the scalar reads of bound uniforms that open almost every
  real shader (material constants, per-draw transforms) — lift to a read-only
  `ByteAddressBuffer _xbsx_cb : register(t0)`, indexed by the byte offset carried in
  the instruction's third operand (a literal like `0x10`, or a dynamic SGPR offset).
  A single load emits `sD = _xbsx_cb.Load(off)`; the `x2`/`x4` forms do one
  `Load2`/`Load4` and spread the vector across the destination SGPR range. The
  descriptor (the `V#`/`T#` in `s[8:11]`) is treated as the buffer base — the first-
  slice simplification used elsewhere — and the `t0` SRV is declared only when a
  program actually reads a constant buffer, so memory/compute-only shaders keep their
  existing root signature. **Verified 2026-12-07 (`lift_coverage_demo`, now 50
  instructions):** the three `s_buffer_load_*` forms lift with **0 unhandled** and the
  generated HLSL (with the `t0` SRV) **compiles to DXIL** — **PASS**. This is the
  first external-input *resource* beyond the raw `u0`/`u1` UAVs.

  **Constant buffer on the GPU — through a descriptor heap (Scope B).** The read now
  runs end-to-end on hardware, not just compiles. Two binding models sit behind one
  **capability seam** (`gfx::QueryBindingModel`, which reads Shader Model + Resource
  Binding Tier off the device):
  - **Bindless** (`LiftOptions::bindless`, SM6.6 + Binding Tier 3): the lifter drops
    the global `register(t0)` SRV and instead emits, inside `main`,
    `ByteAddressBuffer _xbsx_cb = ResourceDescriptorHeap[0];` — SM6.6 dynamic
    resources. The host (`RunComputeWithConstantBuffer`) builds a root signature
    flagged `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`, uploads the CB to a default-heap raw
    buffer, writes one raw `ByteAddressBuffer` SRV into a shader-visible CBV/SRV/UAV
    heap at slot 0, and dispatches. This path mirrors RDNA2's own in-memory,
    index-computed descriptor model — the authentic long-term target.
  - **Tables** (Model 1, low tier): the classic descriptor-table binding that runs on
    every D3D12 tier. The lifter still emits it (the default `register(t0)` form), but
    the *dispatch* side is **stubbed** on purpose — `RunComputeWithConstantBuffer`
    returns a clear error on a sub-6.6 / sub-Tier-3 device. Filling it in later is
    completing a branch behind the seam, not a rewrite.

  The output buffer stays a root UAV `@u0` (the proven path); only the CB goes through
  the heap. **Verified 2026-12-07 on the RTX 3090 (`cbv_demo`):** the capability query
  reports Bindless, a CB of `{7, 35}` is uploaded, the shader reads both uniforms via
  `ResourceDescriptorHeap[0]` and returns `7 + 35 = 42` on readback — **PASS**. (Why
  so few GPUs need the Tables fallback: Binding Tier 3 covers essentially everything
  from ~2015 on, and SM6.6 is driver-gated but broad; the have-nots are old/low-end
  parts that could not run the real workload anyway — so the fallback is deferred, not
  dropped.)

  The larger stage/image I/O surface — textures (`image_load`/`image_sample` →
  `Texture2D` + `SamplerState`), render targets (`SV_Target`), and vertex
  attributes/interpolants — is the continuation toward real game shaders. The heap
  built here is the same one textures will use; growing it toward **dynamic** (vs.
  fixed slot-0) descriptor indexing is the bindless direction, and the authentic one.

  **Textures — `image_load` on the GPU (first slice).** A typed 2D image fetch
  (`image_load vdata, vaddr, srsrc …`) lowers to `Texture2D<uint4>.Load(int3(x, y, 0))`,
  spreading the fetched components across the destination VGPR range (its width is the
  `dmask` component count); the `dmask`/`dim`/`unorm` modifiers are tolerated, 2D +
  integer coords + `uint` texels is the first-slice shape, and the `T#` descriptor is
  elided to one bound texture. It reuses the **same capability seam** as the constant
  buffer: bindless declares `Texture2D<uint4> _xbsx_tex0 = ResourceDescriptorHeap[N]`
  inside `main`; tables declares it globally at `register(tN)`. Binding slots are a
  **flat allocation** — CB = 0, texture = 1 (texture-only → 0) — the fixed index a
  dynamic-descriptor model would later compute. The host (`RunComputeWithTexture`)
  uploads a row-major `R32G32B32A32_UINT` texture (via `GetCopyableFootprints` + an
  upload buffer at the aligned row pitch + `CopyTextureRegion`), writes one `Texture2D`
  SRV into the shader-visible heap, transitions to `NON_PIXEL_SHADER_RESOURCE`, and
  dispatches; output stays a root UAV `@u0`. **Verified 2026-12-07:** `tex_demo` lifts
  and compiles the `image_load` program in *both* binding modes; `tex_gpu_demo` runs it
  on the RTX 3090 — a known 2×2 texture is uploaded, the shader fetches texel (0,0) via
  `ResourceDescriptorHeap[0]` and returns `R + A = 11 + 44 = 55` on readback — both
  **PASS**.

  **Samplers — `image_sample` (lift + compile).** A filtered 2D sample
  (`image_sample vdata, vaddr, srsrc, ssamp …`) lowers to
  `Texture2D<float4>.SampleLevel(SamplerState, float2(u, v), 0)`. Two deliberate
  choices: (1) a sampled texture is declared `Texture2D<float4>` (filtered reads are
  float) vs. the `uint4` of a loaded one — the lifter tracks which, since mixing
  load+sample on the one modeled texture is out of first-slice scope; (2)
  **`SampleLevel`, not `Sample`** — a compute shader has no pixel quads, so an
  implicit-derivative `.Sample` is invalid at `numthreads(1,1,1)` (DXC rejects it);
  `SampleLevel` takes an explicit LOD and needs no derivatives, and it's what RDNA's
  explicit-LOD sample maps to anyway. Coordinates are float bit patterns in the coord
  VGPRs (`asfloat`), and the float results are written back as raw bits (`asuint`) into
  the destination VGPRs — the RDNA convention where a VGPR holds the pattern and a
  later float op reinterprets it. The sampler gets its own namespace: `register(s0)`
  (tables) / `SamplerDescriptorHeap[0]` (bindless) — samplers are a separate heap type.
  **Verified 2026-12-07 (`tex_demo`):** both `image_load` and `image_sample` programs
  lift with 0 unhandled and compile to DXIL in *both* binding modes — **PASS**.

  **Sampler on the GPU (`image_sample` dispatch).** The sampled read now runs on
  hardware. `RunComputeWithSampledTexture` uploads a `R32G32B32A32_FLOAT` texture,
  writes its SRV into the CBV/SRV/UAV heap, and adds a **second, separate heap** — a
  sampler heap holding one point/clamp sampler — with the root signature carrying
  *both* directly-indexed flags (`CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
  SAMPLER_HEAP_DIRECTLY_INDEXED`) and both heaps bound in one `SetDescriptorHeaps`. The
  shader reads `ResourceDescriptorHeap[0]` (texture) and `SamplerDescriptorHeap[0]`
  (sampler). **Verified 2026-12-07 on the RTX 3090 (`sample_gpu_demo`):** a 2×2 float
  texture is uploaded, the shader point-samples texel (0,0) at uv (0,0) and returns its
  `.w` channel `1.0f` — read back as the bit pattern `0x3F800000` — **PASS**. Point
  filtering + distinct neighboring texels mean a wrong bind or coord couldn't fake it.
  (A construction note the demo embeds: the lifter's output is the highest-numbered
  VGPR, so the sample destination must out-number the coord VGPRs — it writes `v[6:9]`
  with coords in `v[4:5]`.)

  **Multiple textures/samplers per shader.** The single-`_xbsx_tex0` assumption is gone:
  the lifter now maps each distinct `T#` descriptor (the `srsrc` operand) to its own
  `_xbsx_tex<id>` and each distinct `S#` (`ssamp`) to its own `_xbsx_samp<id>`, in
  first-appearance order. Each texture is typed per use — `float4` if it is ever
  sampled, `uint4` if only loaded — and gets a **flat slot**: SRV slot `tex_base + id`
  (with `tex_base` = 1 past the CB if present, else 0) in the CBV/SRV/UAV heap, and
  sampler slot `id` in the sampler heap; tables mode emits `register(t…)`/`register(s…)`
  to match. A single-texture shader is just the `id == 0` case, so the names and slots
  the GPU demos rely on are unchanged. **Verified 2026-12-07 (`tex_demo`):** a program
  that loads texture A (`s[8:15]` → `_xbsx_tex0`, `uint4` @t0) *and* samples texture B
  (`s[16:23]` → `_xbsx_tex1`, `float4` @t1) through sampler `s[24:27]` (→ `_xbsx_samp0`
  @s0) lifts with 0 unhandled and compiles in both modes — **PASS**. (A multi-texture
  GPU dispatch would populate those heap slots host-side; the single-texture
  `RunComputeWith(Sampled)Texture` paths cover the on-GPU proof for now.) Next: render
  targets (`SV_Target`) and vertex attributes/interpolants.

  `LiftProgramToHlslWave` (v1) is a second, **wave-aware** lift path alongside the
  single-invocation one: it models a wave of N lanes explicitly — VGPRs become
  `uint vN[N]`, SGPRs stay scalar (uniform), EXEC/VCC are per-lane masks, VALU ops
  run in an EXEC-gated lane loop, and wave-wide ops (`v_readfirstlane`) are
  explicit cross-lane reductions. Correctness-first (vanilla HLSL, no SM6 wave
  intrinsics yet) and designed from public RDNA2 wave semantics — this is the path
  that can express the **Wave64-on-Wave32** case the scalar lift cannot.

  **Native wave lowering (`LiftProgramToHlslWaveNative`), the real codegen.** The
  explicit-lane path above is a correctness *simulation* — one GPU thread loops over
  N lanes, which is verifiable but would never perform. The native lowering is the
  real thing: it reuses the scalar lifter's entire ALU/memory/control-flow codegen
  (a lane *is* a scalar thread) but emits `[numthreads(32,1,1)]` so each HLSL thread
  **is** one SIMD lane, seeds `v0` with the lane id (the gfx compute-wave
  convention), lowers cross-lane ops to SM6 wave intrinsics (`v_readfirstlane` →
  `WaveReadLaneFirst`, `v_readlane` → `WaveReadLaneAt`), and has each lane write its
  own `_xbsx_out[lane]`. Implemented as a `LiftOptions{wave_native, lanes}` mode on
  the scalar lifter, so scalar and real-wave codegen are the single- and 32-lane
  cases of *one* path. **Verified 2026-12-07 (`wave_native_demo`) on the RTX 3090:**
  a 32-lane dispatch of `v1 = v0 + v0` reads back `[0,2,4,…,62]` (distinct per-lane
  values prove real independent lanes, not a sim), and `v_readlane s0, v0, 5` then
  `v1 = v0 + s0` reads back `[5,6,…,36]` (cross-lane `WaveReadLaneAt` broadcasts lane
  5 to every lane) — both **PASS**. **Divergence** works too: `vcc = (lane < 16)` then
  `s_cbranch_vccz END` guarding `v1 = v0 + 100` reads back `[100..115, 0×16]` — the
  low 16 lanes take the branch and the high 16 don't, in one wave, because each
  thread independently evaluates the reconstructed `if` (so the scalar structurizer's
  control flow *is* real per-lane divergence in the native model). **Wave64-on-Wave32**
  works for non-cross-lane programs: `LiftProgramToHlslWaveNative(prog, 64)` emits a
  64-thread group, which on the RTX 3090 (native Wave32) spans two hardware waves, yet
  each thread is still one logical lane — verified on-GPU (`wave64` + `wave64-divergence`
  cases) with correct results across all 64 lanes, including a divergent branch at
  `lane < 40` that crosses both hardware waves. This is the case the single-invocation
  scalar lift cannot express. **Cross-lane ops at 64 lanes** are handled too: at 32
  lanes the native path uses the SM6 intrinsics directly (the group is one HW wave),
  but at 64 it lowers `v_readlane`/`v_readfirstlane` through a groupshared array
  indexed by the full group-thread id (`_xbsx_xlane[_tid.x]` + a group barrier), so a
  lane in the first HW wave can read a value from the second — verified on-GPU
  (`wave64-readlane`: every lane reads lane 40, which lives in the *second* hardware
  wave, and gets the right value). **Item 1 (real SM6 wave lowering) is complete**:
  Wave32 and Wave64, per-lane + divergence + cross-lane, all correct on the RTX 3090.
  Next: wave-wide ballot/reductions (`WaveActiveBallot`/`WaveActiveSum`/prefix scans),
  then stage + image I/O (textures, render targets, vertex attributes) — the gate for
  real game shaders. **Stage I/O is now under way, and on the GPU:** the constant-
  buffer-read slice (`s_buffer_load_*`, documented above) now runs end-to-end through a
  shader-visible descriptor heap — bindless (`ResourceDescriptorHeap`, SM6.6) where the
  device supports it, with the descriptor-table (Model 1) fallback stubbed behind one
  capability seam. `cbv_demo` reads a CB `{7,35}` and returns `42` on the RTX 3090, and
  `tex_gpu_demo` fetches a texel from an uploaded `Texture2D<uint4>` through the same
  heap, and `sample_gpu_demo` point-samples a float `Texture2D` via a bound sampler
  heap. Multiple textures/samplers per shader are handled (each distinct `T#`/`S#`
  descriptor gets its own flat slot, typed float4-if-sampled / uint4-if-loaded).
  Remaining on the compute side: growing the heap from fixed slots toward dynamic
  descriptor indexing.

- **Graphics pipeline (G1 — vertex + pixel stage lowering).** Everything above is
  *compute* (one CS, resources in, a UAV out). A graphics pipeline is a second PSO
  type built from the same lifter, and the first slice teaches it the RDNA2 `exp`
  (export) instruction family — how the ISA emits a stage's outputs, which compute
  never uses. `LiftOptions::stage` (the canonical `shaders::Stage`) selects the entry
  shape: **vertex** takes `SV_VertexID` (seeded into `v0`, the vertex index at VS
  entry) and returns a generated `{ SV_Position + one TEXCOORD interpolant per
  exported param }` struct; **pixel** returns a `{ SV_Target per exported mrt, plus
  SV_Depth if present }` struct. The exports lower as `exp pos0 → _out.pos`
  (SV_Position), `exp paramN → _out.paramN` (interpolant N), `exp mrtN → _out.mrtN`
  (SV_Target[N]), `exp mrtz → _out.depth` (SV_Depth), and `exp null` → a done-marker
  no-op; each component source is a VGPR float bit pattern (`asfloat`) or `off`→0, and
  `compr` (packed fp16) is out of slice. The stage is gated: `exp` in a *compute* lift
  is unhandled (so a mis-staged program is flagged, never silently miscompiled).
  `gfx_lift_demo` lifts a vertex program (position + a `(float)SV_VertexID` interpolant)
  to `vs_6_6` and a two-render-target pixel program to `ps_6_6`, both compiling to DXIL,
  and asserts the compute-stage gate.

- **Graphics pipeline (G2 — hello triangle, on the GPU).** The first non-compute PSO,
  end to end from hand-authored RDNA2 ISA. `gfx::RunGraphics` builds a real D3D12
  *graphics* pipeline state (VS + PS, solid fill, no cull, no depth, one float4 render
  target, triangle list, **no input-assembler layout**), uploads the vertex buffer to a
  default-heap raw buffer exposed as a `ByteAddressBuffer` SRV at heap slot 0, draws, and
  copies one render-target texel back. The **vertex fetch** matches the ISA: in a vertex
  stage a MUBUF `buffer_load_*` reads the vertex SRV `_xbsx_vtx` (not the u1 UAV) —
  bindless `ResourceDescriptorHeap[0]`, with a tables `register(t0)` form — so the VS
  computes `SV_VertexID * stride`, `buffer_load_dwordx4` its clip-space position, and
  `exp pos0`s it. `gfx_tri_demo` lifts such a VS plus a constant-red PS, uploads a
  full-screen triangle as three `float4`s, draws into an 8×8 float target cleared to 0,
  and reads the **center texel back as red (1,0,0,1) on the RTX 3090** — if vertex fetch,
  position export, rasterization, or the pixel export were wrong the triangle would miss
  the pixel and it would stay 0, so a correct red is an end-to-end proof of the whole
  graphics path (same bindless capability seam as the compute resource paths; tables
  fallback stubbed).

- **Graphics pipeline (G3 — the VS→PS attribute path).** This closes the loop a real
  shader needs: a pixel shader reading the vertex's *interpolated* attributes rather
  than emitting a constant. RDNA2 interpolates a pixel-shader parameter with the
  `v_interp_p1_f32` / `v_interp_p2_f32` pair (two barycentric steps reading the
  parameter cache); in HLSL the rasterizer has already interpolated, so the lifter
  lowers the p1 step to a no-op and the p2 step to a read of the pixel input struct
  field (`vDst = asuint(_in.paramN.c)`), with the pixel entry now taking an `_XbsxPSIn`
  struct whose `param<n> : TEXCOORD<n>` fields match the vertex stage's `exp param<n>`
  outputs by semantic. `gfx_interp_demo` lifts a VS that fetches **two** attributes per
  vertex (position + color, from the vertex SRV) and exports both, and a PS that
  interpolates and emits the color. Two GPU draws on the RTX 3090: three same-colored
  vertices read back the **exact** vertex color (deterministic path check), and three
  **distinct**-colored vertices read back a genuine interpolated blend at the center
  (every channel strictly inside (0,1)) — proof the value is interpolated, not passed
  through. With multiple exported params/MRTs and multiple fetched attributes all
  handled, the compute→graphics lift now spans both pipeline types.

- **Graphics pipeline (G4 — multiple render targets).** `gfx::RunGraphics` now binds
  `num_render_targets` (1..8) render targets, clears each, and after the draw copies the
  chosen texel back from every one (packed into `out_rgba` as consecutive float4s). The
  PSO advertises all RTV formats and per-target write masks; the multi-`mrt` codegen from
  G1 (`exp mrt0..N` to `SV_Target0..N`) was already in place, so this is the device half.
  `gfx_mrt_demo` lifts a PS that writes `mrt0` red and `mrt1` green, draws into two
  targets, and reads the center texel of each back — red from RT0, green from RT1 (a
  swapped or duplicated binding would be caught).

- **Graphics pipeline (G5 — pixel-shader texturing).** The first pixel-stage resource: a
  PS `image_sample`s a bound texture through a graphics PSO (reusing the compute-side
  `image_sample` → `Texture2D.SampleLevel` lowering). The hard part is the shared
  descriptor heap — a graphics pipeline binds ONE CBV/SRV/UAV heap for all stages, but
  the VS's vertex SRV and the PS's texture SRV both independently compute slot 0. New
  `LiftOptions::heap_slot_base` offsets a stage's bindless heap indices (CB / vertex /
  texture SRVs; samplers are a separate heap and unshifted, tables registers are
  per-stage and untouched): the VS lifts with base 0 (vertex SRV at
  `ResourceDescriptorHeap[0]`), the PS with base 1 (texture SRV at
  `ResourceDescriptorHeap[1]`), and the new `gfx::RunGraphicsTextured` lays the heap out
  to match (slot 0 vertex, slot 1 texture, sampler-heap slot 0). `gfx_textured_demo`'s VS
  passes a UV interpolant and its PS interpolates it (`v_interp`) and samples a 2×2
  texture; with point/clamp sampling and UV (0.25,0.25) the center pixel is exactly texel
  (0,0), read back as `(0.25,0.5,0.75,1.0)` on the RTX 3090 — proof UV flows
  VS→interp→`image_sample`→render target through a correctly-shared heap.
- **Graphics pipeline (G6 — depth testing + occlusion).** The piece that makes a draw
  order-independent: `gfx::RunGraphics` gains a `bool enable_depth` that binds a
  `D32_FLOAT` depth buffer (its own DSV heap), clears it to 1.0, and runs the PSO with
  `DepthEnable`/`DepthWriteMask ALL`/`DepthFunc LESS` (hardware `SV_Position.z` is the
  tested depth; the `exp mrtz`→`SV_Depth` lowering from G1 is ready for shader-written
  depth). `gfx_depth_demo` draws two full-screen triangles that both cover the center —
  a NEAR one (z=0.2, green) FIRST, then a FAR one (z=0.8, red) SECOND. With the depth
  test the far triangle's fragments fail (0.8 ≮ 0.2) and are rejected, so the center reads
  back green on the RTX 3090. Drawing the occluded triangle LAST is deliberate: a pipeline
  with no depth test (or a wrong comparison) would instead show the red it was painted
  last with, so green is proof the GPU occluded by depth, not by draw order.
- **Graphics pipeline (G7 — alpha blending / the over operator).** The output-merger's
  last stage: `gfx::RunGraphics` gains a `bool enable_blend` that sets every render
  target's blend to `SrcBlend SRC_ALPHA` / `DestBlend INV_SRC_ALPHA` (`BlendOp ADD`), so a
  translucent fragment composites over the target instead of overwriting it — glass, smoke,
  UI, decals, particles. `gfx_blend_demo` draws two full-screen triangles in one draw: an
  opaque RED one (α=1) first, then a half-alpha GREEN one (α=0.5) second. Green composites
  over red: `rgb = (0,1,0)·0.5 + (1,0,0)·0.5 = (0.5,0.5,0)`, `a = 0.5 + 1·0.5 = 1.0`, so the
  center reads back `(0.5,0.5,0,1)` on the RTX 3090. That half-and-half value exists only if
  blending ran — with blending off the green would overwrite to `(0,1,0,0.5)` — so it is
  proof the merger blended rather than replaced.
- **Graphics pipeline (G8 — shader-written depth).** `exp mrtz` → `SV_Depth` has been
  lifted since G1, but G6 tested depth with the rasterizer's hardware `SV_Position.z`; this
  drives the depth test from a value the PIXEL SHADER computes (soft particles, shader
  depth bias, impostors/ray-marched depth). `gfx_psdepth_demo`'s VS carries a third
  per-vertex attribute — a "depth to write" (stride 48: pos / color / depth) — and the PS
  interpolates it and exports it via `exp mrtz`. Both triangles are emitted at the SAME
  `SV_Position.z = 0.5`; they differ only in written depth: a GREEN one writes 0.9 (drawn
  first), a RED one writes 0.1 (drawn second). With `DepthFunc LESS` the red's 0.1 beats
  0.9 and the center reads back red on the RTX 3090. Because the hardware z is identical
  (0.5 vs 0.5), a pipeline testing `SV_Position.z` would reject the red (0.5 ≮ 0.5) and
  leave green — so red is proof the GPU tested the shader-written `SV_Depth`, exercising the
  `mrtz` lowering end to end.
- **Graphics pipeline (G9 — implicit-derivative sampling / mip selection).** G5 sampled a
  texture, but a pixel-stage `image_sample` lowered to `.SampleLevel(…, 0)` — explicit LOD
  0, mips ignored. The lifter now lowers a PIXEL-stage `image_sample` to implicit-derivative
  `.Sample(s, uv)` (compute still uses `.SampleLevel`, since a compute thread has no 2×2
  quad and no derivatives), so the GPU picks the mip from the UV gradient — the authentic
  RDNA2 `image_sample` behavior. `gfx::RunGraphicsTextured` grew a `tex_mips` arg: it
  uploads every level (finest-first, one `CopyTextureRegion` per subresource) and views all
  of them, the MIP-point sampler choosing one. `gfx_mip_demo` builds an 8×8 / 4-mip texture
  with a flat color per level (mip0 red, mip1 green, mip2 blue, mip3 white) and scales the
  full-screen triangle's UVs so UV moves 0.5 per pixel — 4 texels/pixel on the 8-texel base,
  `LOD = log2(4) = 2`, so the sampler picks mip 2 and the center reads back blue on the RTX
  3090. The SampleLevel-0 path would read mip 0 (red), so blue is proof the derivative-driven
  `.Sample` chose the level.
- **Graphics pipeline (G10 — packed vertex format).** Real meshes don't store every
  attribute as a float4 — a color is one RGBA8 UNORM dword, a quarter the size, unpacked in
  the shader. `gfx_vfmt_demo`'s vertices are stride 20 (position float4 + one packed color
  dword at +16); the VS fetches the dword and decodes it entirely from lifted RDNA2 ALU —
  `v_bfe_u32` to extract each byte, `v_cvt_f32_u32` to float, then `v_mov_b32 0x437F0000`
  (255.0) / `v_rcp_f32` / `v_mul_f32` to normalize to [0,1] — and exports it as an
  interpolant. The packed value `0x8040C020` decodes to `(0x20,0xC0,0x40,0x80)/255 =
  (0.1255, 0.7529, 0.2510, 0.5020)`, which the center texel reads back exactly on the RTX
  3090. This closes the roadmap's vertex-formats item: the SRV fetch is no longer limited to
  raw float4 loads — a packed/typed attribute is decoded with ordinary lifted integer+float
  ALU, the same way RDNA2's own shaders unpack vertex data.
- **Graphics pipeline (G11 — indexed drawing).** Real meshes draw from an index buffer
  (`DrawIndexedInstanced`) so triangles share vertices. The graphics body moved into
  `gfx::RunGraphicsIndexed`, which binds an R32_UINT index buffer when given one; the IA
  reads each index and feeds it as `SV_VertexID`, so the existing SRV-based vertex fetch
  reads the index-selected vertex with no shader change. `RunGraphics` is now a thin wrapper
  that forwards no index buffer (plain `DrawInstanced`), so every earlier demo is unchanged.
  `gfx_index_demo` puts six vertices in the buffer — v0–v2 a full-screen RED triangle, v3–v5
  a GREEN one — and draws with index buffer `[3,4,5]`, so only the green triangle is drawn
  and the center reads back green on the RTX 3090. A non-indexed draw of three vertices would
  fetch v0–v2 (red), so green is proof the index buffer redirected the fetch.
- **Graphics pipeline (G12 — backface culling).** The rasterizer can discard triangles by
  winding order so a mesh's back faces cost nothing. `RunGraphicsIndexed` gained a
  `cull_back` flag that sets `CULL_MODE_BACK` (front = clockwise in screen space, D3D12's
  default `FrontCounterClockwise=FALSE`); `RunGraphics` forwards `false` (both windings, as
  before). `gfx_cull_demo` draws the same full-screen green triangle in two vertex orders
  (O and its reverse R) and checks, winding-independently, that under `CULL_BACK` exactly
  one survives (green) and the other is culled to clear — plus a `CULL_NONE` control proving
  the culled one's geometry did cover the pixel, so it was removed by facing, not by a miss.
  Remaining graphics work is niche (stencil, multi-stream vertex buffers).
  It also models **real lane divergence**: `v_cmpx_*` narrows EXEC to active
  lanes passing the compare, subsequent EXEC-gated ops then run on fewer lanes,
  and a whole-mask `s_mov exec, imm` sets/restores the mask. **Per-lane memory**
  is now wired in too: `global_load/store_dword{,x2,x4}` and
  `ds_read/write_b{32,64,128}` run in the EXEC-gated lane loop so each active lane
  loads/stores from its **own** address (`vD[L] = _xbsx_mem.Load(vA[L] + N)`; the
  multi-dword forms read/write a `uint2`/`uint4` or index LDS once and spread
  consecutive words across the lane's own VGPR range), with the `u1` buffer / LDS
  array declared only when used — the same divergent-address memory access a real
  wave does. **Per-lane atomics** are wired in too: LDS (`ds_add/and/or/xor/min/max`)
  and global (`global_atomic_add/and/or/xor/umin/umax`) lower to `Interlocked*` run
  once per active lane on its own address, including the `_rtn`/`glc` return form
  (the 3-arg `Interlocked*` writes the old value into the lane's dst VGPR). Finally
  **per-lane MUBUF** (`buffer_load/store_dword{,x2,x4}`) is handled with a wave-aware
  address builder that indexes the per-lane vaddr (`va[L]`) while leaving the uniform
  soffset scalar — bringing wave memory to full parity with the scalar path.
  Its per-lane ALU coverage now tracks the scalar path's: unsigned/signed min/max,
  single-operand float intrinsics, FMA, integer bit intrinsics
  (firstbithigh/low, popcount, bitreverse), bitwise not, int↔float converts, "rev"
  shifts, 3-input integer combines (or3/xor3/and_or/lshl_or/add3/lshl_add), 3-input
  min/max/median across unsigned/signed/float, and scalar (uniform) shifts — all
  rendered through the EXEC-gated lane loop. **Verified 2026-12-07
  (`wave64_demo`):** a 45-instruction program (per-lane move/add/float, SGPR
  broadcast, compare→VCC, cndmask, readfirstlane, `v_cmpx` narrow, EXEC restore,
  `v_readlane`/`v_writelane` cross-lane access, per-lane global dword + multi-dword
  (x2/x4) load/store, per-lane LDS b32 + b64/b128 read/write, per-lane LDS + global
  atomics (incl. the `_rtn`/`glc` return form), per-lane MUBUF
  `buffer_load/store_dword{,x2,x4}`, and the full
  min/max/float-unary/fma/convert/shift/3-input ALU set) lifts with 0 unhandled and
  compiles to DXIL at **both wave64 and wave32** — **PASS**.
  Reconstructing structured control flow from branch targets, more wave-wide ops
  (ballot/reductions), lowering to SM6 wave intrinsics, per-lane
  multi-dword/atomic/buffer memory, and stage semantics are the work ahead.

  **Control-flow capture (CFG foundation):** the decoder now preserves the branch
  graph the lift needs to rebuild `if`/loop regions — previously it discarded label
  lines outright. `ParseDisassemblyText` (split out of `DisassembleToProgram` so it
  runs without llvm-mc) attaches each label to the instruction that follows it and,
  for every `s_branch`/`s_cbranch_*`, records the target label on the `Rdna2Inst`
  (`is_branch` + `branch_target`). **Verified 2026-12-07 (`cfg_capture_demo`):** a
  diamond (compare → `s_cbranch_vccz` over a then-block → `s_branch` to exit, two
  labels) parses to 6 instructions with both branch targets recorded and both labels
  attached to the right instruction, and every branch target resolves to a defined
  label — **PASS**. This is plumbing only; actual structurization (rebuilding
  `if`/`for` from the graph) builds on it.

  **Structurization (first slice):** the scalar lift now rebuilds the simplest
  region — a forward `s_cbranch_vccz`/`vccnz` that skips a block becomes a
  structured `if`. The guard is the negation of the branch-taken condition (the
  block runs when the branch is *not* taken: `s_cbranch_vccz END` → `if (vcc != 0u)
  { …block… }`, closed when the `END` label's instruction is reached), tracked with
  an if-region stack so regions nest and always close. **If/else diamonds** are
  handled too: an unconditional `s_branch` at the end of the then-block that lands
  just before the current region's else label is rebuilt as `} else {`, and the
  region then closes at the join label — so `s_cbranch_vccz ELSE / then / s_branch
  ENDIF / ELSE: else / ENDIF:` lifts to a full `if (…) { … } else { … }`.
  **SCC conditions** are handled as well: `s_cmp_<cond>_<u32|i32>` writes the scalar
  condition code (modeled as a `uint scc`, declared only when used), and
  `s_cbranch_scc0`/`scc1` use it as a branch guard the same way as VCC.
  **Backward edges (loops)** are handled now: a conditional branch to an *earlier*
  label is a `do { } while (cond)`. A pre-pass marks every label a backward branch
  targets as a loop header; the `[loop] do {` opens when control first reaches that
  label, and the backward branch emits `} while (<repeat-cond>);` where the repeat
  condition is the branch-*taken* condition (`s_cbranch_scc1 LOOP` → `} while (scc !=
  0u);`). The region stack now carries both if- and loop-regions so they nest and
  close correctly; a malformed unclosed loop is flushed as `} while (false);` so a
  stray open can never spin. **EXEC-mask branches** are handled now too: in the
  single-lane scalar model EXEC is one `uint exec` (lane starts active, `= 1u`),
  `v_cmpx_<cond>` writes it (`exec = ((exec != 0u) && cond) ? 1u : 0u`), and
  `s_cbranch_execz/execnz` guard on it exactly like VCC/SCC — so the ubiquitous
  `v_cmpx … / s_cbranch_execz END` idiom (how shaders spell a plain `if`) rebuilds
  as `exec = cond; if (exec != 0u) { … }`. Remaining branches (unconditional
  backward edges / `break`, `s_setpc`/indirect) stay UNHANDLED for now. **Verified
  2026-12-07 (`cfg_lift_demo`):** `vccz`/`vccnz` skips, an if/else diamond, an SCC
  skip, two backward-edge loops (`s_cbranch_scc1`/`vccnz`), an EXEC-mask if
  (`v_cmpx_lt_u32` → `s_cbranch_execz` → `if (exec != 0u)`), *and* a nested
  if-inside-loop (the `if` opens and closes strictly within the `do { } while`) all
  lift with 0 unhandled and compile to DXIL — **PASS**. The region stack is proven
  to nest if- and loop-regions correctly.

Tooling: ROCm 7.2 llvm-mc (`C:\Program Files\AMD\ROCm\7.2\bin`, has the AMDGPU
backend — stock LLVM.org Windows does not, see `../SOURCES.md`); DXC 1.8 from
Windows SDK 10.0.26100. `FindLlvmMc`/`FindDxc` locate both automatically
(`XBSX_LLVM_MC` / `XBSX_DXC` override).

The public `shaders::Translate()` is now wired to the real pipeline
(`translate_demo`: 12-byte RDNA2 program → 3032-byte DXIL), and unhandled
opcodes feed `obs::MarkUnimplemented` so they rank in the shutdown to-do report.

**Loader** (`loader/pe_image.{h,cpp}`): a hand-rolled, bounds-checked PE/PE32+
reader (no `<windows.h>`) — DOS/NT headers, sections, the import directory (by
name and by ordinal, recording each import's IAT slot RVA), and the base
relocation directory. `loader_demo` parses `smoke.exe` and runs every import
through the four-outcome resolver.

`loader/image_mapper.{h,cpp}` is loader steps 2-3 + 6: it `VirtualAlloc`s
`SizeOfImage`, copies the headers and each section to its RVA, applies the base
relocations for the actual (OS-chosen) load address, and patches every IAT slot.
It deliberately does **not** execute the image — it builds the layout a real
loader would and lets callers verify it. **Verified 2026-12-06 (`map_demo`):**
maps `smoke.exe` (8 sections, 219 imports, 790 relocations), the kernel lands at
a high ASLR base (~2 TB delta from the `0x140000000` preferred base), **all 790
DIR64 fixups applied and all 219 IAT slots patched** — headers, entry-point code,
relocations and IAT all verified in the mapped image — **PASS**.

`loader/import_binder.{h,cpp}` is loader step 6 (IAT binding): it runs every
import through the four-outcome resolver and writes a concrete address into the
mapped slot — an HLE pointer, a real host-DLL export (`GetProcAddress`), or a
trap sentinel for stubs / not-yet-loaded game DLLs. The resolver's host
allowlist now covers the **C/C++ runtime** (`ucrtbase`/`vcruntime`/`msvcp`,
`api-ms-win-crt-*`) — standard-library primitives whose semantics don't depend
on the console; KERNEL32 and the console libraries deliberately stay on
HLE/stub. **Verified 2026-12-06 (`bind_demo`):** on `smoke.exe`, **171/220
imports bound to real CRT addresses** (each cross-checked against an independent
Win32 `GetProcAddress`), the remaining **49 KERNEL32 imports left on the trap**
— the policy split actually applied — **PASS**.

The parser also reads the two directories execution depends on: the **TLS
callback array** (must run before the entry point) and the **x64 exception table**
(`.pdata` RUNTIME_FUNCTIONs). `image_mapper::RegisterExceptionTable` hands the
mapped table to **`RtlAddFunctionTable`** so SEH / stack unwinding works for code
in the image (metadata only — nothing executes; `UnmapImage` deregisters it).
**Verified 2026-12-06 (`exec_prep_demo`):** `smoke.exe` has no TLS callbacks and
a 4080-entry `.pdata` table; after registration an **independent
`RtlLookupFunctionEntry` for an address in the mapped image finds our unwind
entry with the matching image base** — the OS unwinder accepts the registration
— **PASS**.

`image_mapper::ProtectExecutable` is the last piece of the execution primitive:
it flips the mapped image from `PAGE_READWRITE` to **`PAGE_EXECUTE_READ`** (W^X —
no page is ever writable *and* executable at once) and flushes the instruction
cache, so control can be transferred into mapped code. **Verified 2026-12-07
(`exec_demo`):** map `smoke.exe` through the real path (map + relocate +
IAT-patch), **inspect and print the original entry-point bytes** (never executed),
overwrite the entry with a self-authored 6-byte payload (`mov eax, 0x2A ; ret`),
`ProtectExecutable`, then **call the entry as a function pointer — it returns 42**.
The whole map → protect → transfer-control machinery works on real mapped memory,
proven with a payload we wrote and can read, never game or foreign code — **PASS**.

`LoadAndRun` does steps 1-4 + 6 + 7a for real (parse → map → relocate → resolve →
bind IAT → register unwind table). The control-transfer primitive is now proven
in isolation (`exec_demo`); wiring it into `LoadAndRun` for a *real* entry needs
the TLS callbacks run first, the game's own DLLs loaded, and enough HLE that the
entry's KERNEL32 imports no longer hit the trap — those remain TODO.

**Graphics** (`graphics/d3d12_device.{h,cpp}`): brings up a real D3D12 device on
the best adapter (WARP fallback) and queries the feature surface Route A needs.
`d3d12_probe` on this box reports: **RTX 3090, FL 12_2, Shader Model 6.8, 23.8 GB,
binding tier 3 / heap tier 2, mesh shaders = yes (NGG target), wave ops = yes
(Wave64-on-Wave32)** — both key features confirmed present. Links d3d12/dxgi/dxguid.

`TryCreateComputePipeline` closes the loop: it builds a throwaway device + a
minimal root signature (one root UAV at `u0`, matching the lifter's
`RWStructuredBuffer<uint> _xbsx_out`) and feeds our lifted DXIL to
`CreateComputePipelineState`. A live PSO object means the DXIL is not just
well-formed but **valid and bindable on the real GPU**.

**End-to-end (`graphics/pso_demo.cpp`), verified 2026-12-06:** assemble a
3-instruction gfx1030 kernel → `shaders::Translate` → 3032-byte DXIL →
`gfx::TryCreateComputePipeline` → **live D3D12 compute pipeline state on the RTX
3090 — PASS**. This is the full pipeline proven through our own code, from RDNA2
machine bytes to a GPU pipeline object:

```
RDNA2 bytes ─►(llvm-mc)─► Rdna2Program ─►(lifter)─► HLSL ─►(dxc)─► DXIL ─►(D3D12)─► live compute PSO ─►(dispatch)─► readback
```

**Execution + readback (`graphics/dispatch_demo.cpp`), verified 2026-12-07:** the
chain no longer stops at a *bindable* PSO — `gfx::RunComputeAndReadback` builds the
root-UAV@u0 signature + PSO, binds a uint UAV buffer, **dispatches one thread group
on the RTX 3090**, copies the result to a readback heap, and asserts it. A program
that computes `v0 = 7; v1 = v0 + v0` (so `_xbsx_out[0]` = 14) returns exactly **14**
from the GPU — **PASS**. A second program exercises reconstructed control flow: an
`s_cmp`/`s_cbranch_scc0` forward `if` whose then-block computes `v2 = 16` returns
exactly **16** (it would read 0 if the structured `if` had been mis-built), proving
the rebuilt branch executes correctly on hardware — not just that it compiles
(which `cfg_lift_demo` already covers). This closes the loop: the lifted shader
doesn't just compile and bind, it computes the **correct value** on real hardware.

The output-register pick is the numerically-highest VGPR (then SGPR), chosen by
`HighestNumbered`, skipping condition/mask registers (`vcc`/`exec`) that are never a
program result. This replaced an earlier `*regs.rbegin()` heuristic that sorted
*lexicographically* (so `vcc` outranked `v2`, masking the real result, and `v10`
sorted below `v2`); the `forward-if` dispatch case now reads back `v2`=16 from a
VCC-based `if` that previously returned `vcc`=1, confirming the pick is correct.

Proof exes (40 test exes exit 0, plus CLI audit tool `rdna2_coverage`): `smoke`, `rdna2_roundtrip`,
`dxc_roundtrip`, `lift_demo`, `lift_coverage_demo`, `wave64_demo`, `mem_demo`, `cfg_capture_demo`,
`cfg_resolve_demo`, `cfg_lift_demo`, `cfg_branchy_demo`, `translate_demo`, `realisa_compile_demo`,
`loader_demo`, `map_demo`, `bind_demo`, `exec_prep_demo`, `exec_demo`, `d3d12_probe`, `pso_demo`,
`dispatch_demo`, `realisa_pso_demo`, `realisa_dispatch_demo`, `wave_native_demo`, `cbv_demo`,
`tex_demo`, `tex_gpu_demo`, `sample_gpu_demo`, `gfx_lift_demo`, `gfx_tri_demo`, `gfx_interp_demo`,
`gfx_mrt_demo`, `gfx_textured_demo`, `gfx_depth_demo`, `gfx_blend_demo`, `gfx_psdepth_demo`,
`gfx_mip_demo`, `gfx_vfmt_demo`, `gfx_index_demo`, `gfx_cull_demo`.
(`rdna2_coverage` is an audit CLI across arbitrary `.s` inputs; on the 11-shader Xbox Scarlett corpus
it measures **95.6% scalar / 98.7% wave-native / 99.2% wave32&64 (100.0% of real body instructions)**,
and `realisa_dispatch_demo` verifies 5 cooked Scarlett shaders executing live on the RTX 3090 via
`gfx::RunComputeGeneric`.)

Build (verified 2026-12-06):
- Visual Studio 2022 Build Tools or clang-cl, Windows 11 SDK, CMake ≥ 3.20.
- `winget install Microsoft.GDK` for the platform/test-app work (not needed to
  build `observability/`, which is plain Win32 + DbgHelp + D3D12 headers).

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug
```

## Clean-room reminder
Everything here is independently authored or built on licensed open source. No
leaked SDK source, no decryption/circumvention. See [`../TAINT-POLICY.md`](../TAINT-POLICY.md).

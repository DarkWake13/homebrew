cmake_minimum_required(VERSION 3.20)
project(xbsx_compat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Single-target build — see ../TARGET-SPEC.md (Zen 5 / RTX 3090 Ampere / Win11).
# The GAME needs only <= Zen 2 CPU features; OUR OWN code may use more.
#   MSVC:     /arch:AVX2 is a safe baseline for our code.
#   clang-cl: prefer -march=znver5 for our code.
if (MSVC)
  add_compile_options(/W4 /permissive- /arch:AVX2)
endif()

# Component #0 — build first. Plain Win32 + DbgHelp; no GDK dependency.
add_library(observability STATIC
  observability/trace.cpp
  observability/crash.cpp)
target_include_directories(observability PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if (WIN32)
  target_link_libraries(observability PRIVATE Dbghelp)
endif()

# Platform HLE registry (console-library shims). Depends on observability.
add_library(platform STATIC
  platform/emu_config.cpp
  platform/hle_registry.cpp
  platform/hle_kernelx.cpp
  platform/hle_input.cpp
  platform/hle_gdk_surfaces.cpp
  platform/hle_d3d12x.cpp
  platform/hle_dxgi_proxy.cpp
  platform/overlay_ui.cpp
  platform/perf_monitor.cpp)
target_include_directories(platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(platform PRIVATE observability memory vfs graphics shaders)
if (WIN32)
  target_link_libraries(platform PRIVATE d3d12 dxgi dxguid user32 gdi32)
endif()

# Loader: PE/package mapping + four-outcome import resolution + execution host.
add_library(loader STATIC
  loader/loader.cpp
  loader/import_resolver.cpp
  loader/pe_image.cpp
  loader/image_mapper.cpp
  loader/import_binder.cpp)
target_include_directories(loader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(loader PRIVATE observability platform vfs)

# Graphics: pipeline-manager stub + a real D3D12 device bring-up (Route A).
add_library(graphics STATIC
  graphics/pipeline_manager.cpp
  graphics/d3d12_device.cpp)
target_include_directories(graphics PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(graphics PRIVATE observability)
if (WIN32)
  target_link_libraries(graphics PRIVATE d3d12 dxgi dxguid)
endif()

add_library(shaders STATIC
  shaders/shader_translator.cpp
  shaders/rdna2_decoder.cpp
  shaders/dxc_compiler.cpp
  shaders/shader_lifter.cpp)
target_include_directories(shaders PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(shaders PRIVATE observability)

# RDNA2 toolchain round-trip proof (shells out to llvm-mc; SKIPs if absent).
add_executable(rdna2_roundtrip shaders/rdna2_roundtrip.cpp)
target_link_libraries(rdna2_roundtrip PRIVATE shaders observability)

# DXC forward-half proof (HLSL -> DXIL via dxc.exe; SKIPs if absent).
add_executable(dxc_roundtrip shaders/dxc_roundtrip.cpp)
target_link_libraries(dxc_roundtrip PRIVATE shaders observability)

# Coverage audit: lift REAL compiler-generated gfx1030 ISA (e.g. ROCm clang output) and
# report handled vs UNHANDLED — the honest gap between curated demos and real shader output.
add_executable(rdna2_coverage shaders/rdna2_coverage.cpp)
target_link_libraries(rdna2_coverage PRIVATE shaders observability)

# First-slice lift demo: Rdna2Program -> HLSL -> DXIL.
add_executable(lift_demo shaders/lift_demo.cpp)
target_link_libraries(lift_demo PRIVATE shaders observability)

# Expanded opcode coverage: lift min/max, float intrinsics, FMA, converts -> DXIL.
add_executable(lift_coverage_demo shaders/lift_coverage_demo.cpp)
target_link_libraries(lift_coverage_demo PRIVATE shaders observability)

# Wave-aware lift (v1): explicit N-lane model with EXEC/VCC masks + wave ops.
add_executable(wave64_demo shaders/wave64_demo.cpp)
target_link_libraries(wave64_demo PRIVATE shaders observability)

# Texture slice (stage I/O): image_load -> Texture2D<uint4>.Load, lift + compile in
# both binding modes (tables register(t0) and bindless ResourceDescriptorHeap).
add_executable(tex_demo shaders/tex_demo.cpp)
target_link_libraries(tex_demo PRIVATE shaders observability)

# Graphics pipeline (G1): lift an RDNA2 vertex + pixel program via the `exp` export
# family (pos->SV_Position, param->interpolant, mrt->SV_Target) and compile vs_6_6/ps_6_6.
add_executable(gfx_lift_demo shaders/gfx_lift_demo.cpp)
target_link_libraries(gfx_lift_demo PRIVATE shaders observability)

# Memory path: global_load/store_dword -> RWByteAddressBuffer (first slice).
add_executable(mem_demo shaders/mem_demo.cpp)
target_link_libraries(mem_demo PRIVATE shaders observability)

# Control-flow capture: decoder records labels + branch targets (CFG foundation).
add_executable(cfg_capture_demo shaders/cfg_capture_demo.cpp)
target_link_libraries(cfg_capture_demo PRIVATE shaders observability)

# Structurization (first slice): forward s_cbranch_vcc{z,nz} -> structured if.
add_executable(cfg_lift_demo shaders/cfg_lift_demo.cpp)
target_link_libraries(cfg_lift_demo PRIVATE shaders observability)

# CFG bridge: resolve numeric SIMM16 branch targets (real llvm-mc output) to
# synthetic labels via recovered encoding widths, feeding the structurizer.
add_executable(cfg_resolve_demo shaders/cfg_resolve_demo.cpp)
target_link_libraries(cfg_resolve_demo PRIVATE shaders observability)

# CFG end-to-end: asm+labels -> bytes -> disassemble (numeric targets) -> auto-
# resolve -> structured HLSL, via DisassembleToProgramWithCfg.
add_executable(cfg_branchy_demo shaders/cfg_branchy_demo.cpp)
target_link_libraries(cfg_branchy_demo PRIVATE shaders observability)

# Public Translate() end-to-end: RDNA2 bytes -> DXIL.
add_executable(translate_demo shaders/translate_demo.cpp)
target_link_libraries(translate_demo PRIVATE shaders observability)

# Real-ISA compile proof: lift the whole Scarlett shader corpus and prove DXC accepts
# the emitted HLSL in both scalar and wave-native modes (SKIPs without dxc/fixtures).
add_executable(realisa_compile_demo shaders/realisa_compile_demo.cpp)
target_link_libraries(realisa_compile_demo PRIVATE shaders observability)

# Loader proof: parse a real PE and resolve its imports (four-outcome).
add_executable(loader_demo loader/loader_demo.cpp)
target_link_libraries(loader_demo PRIVATE loader platform observability)

# Loader proof: map a real PE into memory, relocate it, and patch its IAT.
add_executable(map_demo loader/map_demo.cpp)
target_link_libraries(map_demo PRIVATE loader observability)

# Loader proof: bind the IAT — host exports to real addresses, rest to a trap.
add_executable(bind_demo loader/bind_demo.cpp)
target_link_libraries(bind_demo PRIVATE loader observability)

# Loader proof: inspect the TLS + exception directories (execution prerequisites).
add_executable(exec_prep_demo loader/exec_prep_demo.cpp)
target_link_libraries(exec_prep_demo PRIVATE loader observability)

# Loader proof: map -> make executable (W^X) -> transfer control to the entry,
# using a self-authored "return 42" payload (never game/foreign code).
add_executable(exec_demo loader/exec_demo.cpp)
target_link_libraries(exec_demo PRIVATE loader observability)

# Graphics proof: bring up a real D3D12 device and report its feature surface.
add_executable(d3d12_probe graphics/d3d12_probe.cpp)
target_link_libraries(d3d12_probe PRIVATE graphics observability)

# End-to-end proof: RDNA2 ISA -> DXIL -> a live D3D12 compute pipeline state.
add_executable(pso_demo graphics/pso_demo.cpp)
target_link_libraries(pso_demo PRIVATE shaders graphics observability)

# Same proof, but for the whole REAL Scarlett corpus: every checked-in shader's lift
# binds to a live compute PSO via a generous (superset) root signature.
add_executable(realisa_pso_demo graphics/realisa_pso_demo.cpp)
target_link_libraries(realisa_pso_demo PRIVATE shaders graphics observability)

add_executable(realisa_dispatch_demo graphics/realisa_dispatch_demo.cpp)
target_link_libraries(realisa_dispatch_demo PRIVATE shaders graphics observability)

# Final proof: lift -> DXIL -> DISPATCH on the GPU -> read back -> assert the value.
add_executable(dispatch_demo graphics/dispatch_demo.cpp)
target_link_libraries(dispatch_demo PRIVATE shaders graphics observability)

# Real wave lowering: numthreads(32) so each thread is a lane; dispatch a 32-lane
# wave and read back all lanes (per-lane independence + cross-lane WaveReadLaneAt).
add_executable(wave_native_demo graphics/wave_native_demo.cpp)
target_link_libraries(wave_native_demo PRIVATE shaders graphics observability)

# Stage I/O (Scope B): a bound constant buffer reaches the shader on the GPU via a
# shader-visible descriptor heap, bindless (SM6.6) where supported. First external-
# input resource beyond the raw u0/u1 UAVs; binding model picked by a capability query.
add_executable(cbv_demo graphics/cbv_demo.cpp)
target_link_libraries(cbv_demo PRIVATE shaders graphics observability)

# Stage I/O (texture): upload a 2D texture and fetch a texel on the GPU via the
# bindless heap (image_load -> Texture2D<uint4>.Load), reading a known value back.
add_executable(tex_gpu_demo graphics/tex_gpu_demo.cpp)
target_link_libraries(tex_gpu_demo PRIVATE shaders graphics observability)

# Stage I/O (sampler): upload a float texture + a point sampler, sample a texel on the
# GPU via the bindless SRV + sampler heaps (image_sample -> Texture2D.SampleLevel).
add_executable(sample_gpu_demo graphics/sample_gpu_demo.cpp)
target_link_libraries(sample_gpu_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G2): lift a vertex + pixel program from RDNA2 ISA, upload a vertex
# buffer as an SRV, draw a triangle into a float render target, and read the center
# texel back — the first non-compute PSO, end to end on the GPU.
add_executable(gfx_tri_demo graphics/gfx_tri_demo.cpp)
target_link_libraries(gfx_tri_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G3): a per-vertex color travels VS param export -> rasterizer
# interpolation -> PS v_interp read -> render target, proving the VS->PS attribute path.
add_executable(gfx_interp_demo graphics/gfx_interp_demo.cpp)
target_link_libraries(gfx_interp_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G4): a pixel shader writes two outputs (exp mrt0/mrt1) into two
# bound render targets; read each center texel back (red / green).
add_executable(gfx_mrt_demo graphics/gfx_mrt_demo.cpp)
target_link_libraries(gfx_mrt_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G5): a pixel shader samples a bound texture (image_sample) through
# a graphics PSO, with a shared heap (vertex SRV slot 0, texture SRV slot 1 via
# LiftOptions::heap_slot_base). Textured-triangle readback.
add_executable(gfx_textured_demo graphics/gfx_textured_demo.cpp)
target_link_libraries(gfx_textured_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G6): a bound depth buffer (D32_FLOAT, DepthFunc LESS) makes a nearer
# triangle occlude a farther one drawn AFTER it — depth testing regardless of draw order.
add_executable(gfx_depth_demo graphics/gfx_depth_demo.cpp)
target_link_libraries(gfx_depth_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G7): alpha blending (over operator) in the output-merger — a 50%
# green triangle composites over an opaque red one, reading back half-and-half.
add_executable(gfx_blend_demo graphics/gfx_blend_demo.cpp)
target_link_libraries(gfx_blend_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G8): shader-written depth — a PS exports its own depth via exp mrtz
# -> SV_Depth, and that (not SV_Position.z) drives the test. Two triangles share z=0.5;
# the one writing the nearer SV_Depth wins, proving the mrtz lowering end to end.
add_executable(gfx_psdepth_demo graphics/gfx_psdepth_demo.cpp)
target_link_libraries(gfx_psdepth_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G9): implicit-derivative sampling — a PS image_sample lifts to
# .Sample (not .SampleLevel), so the GPU picks the mip from the UV gradient. An 8x8/4-mip
# texture with a flat color per level reads back mip 2 (blue) at the tuned UV rate.
add_executable(gfx_mip_demo graphics/gfx_mip_demo.cpp)
target_link_libraries(gfx_mip_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G10): packed vertex format — a VS fetches a single RGBA8 UNORM dword
# and decodes it to a normalized float4 (v_bfe_u32 + v_cvt_f32_u32 + rcp/mul), proving
# packed/typed vertex attributes beyond raw float4 fetch.
add_executable(gfx_vfmt_demo graphics/gfx_vfmt_demo.cpp)
target_link_libraries(gfx_vfmt_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G11): indexed drawing — RunGraphicsIndexed binds an R32_UINT index
# buffer and DrawIndexedInstanced feeds each index as SV_VertexID. An index buffer [3,4,5]
# selects a green triangle out of a 6-vertex buffer (a non-indexed draw would show red).
add_executable(gfx_index_demo graphics/gfx_index_demo.cpp)
target_link_libraries(gfx_index_demo PRIVATE shaders graphics observability)

# Graphics pipeline (G12): backface culling — CULL_MODE_BACK discards one triangle winding.
# The same triangle in two vertex orders: exactly one survives the cull, the other is
# removed (and a CULL_NONE control proves the culled one's geometry covered the pixel).
add_executable(gfx_cull_demo graphics/gfx_cull_demo.cpp)
target_link_libraries(gfx_cull_demo PRIVATE shaders graphics observability)

# Residency (unified->split memory) + VFS (title storage -> unpacked host files):
# compiling interface stubs.
add_library(memory STATIC memory/residency.cpp)
target_include_directories(memory PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(memory PRIVATE observability)

add_library(vfs STATIC vfs/vfs.cpp)
target_include_directories(vfs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(vfs PRIVATE observability)

# Lower-stack smoke test: links the libs into a runnable exe.
add_executable(smoke smoke/smoke.cpp)
target_link_libraries(smoke PRIVATE loader platform graphics shaders memory vfs observability)

# Clean-room CLI runner for unpacked x64 PE guests.
add_executable(xbsx_run runner/xbsx_run.cpp)
target_link_libraries(xbsx_run PRIVATE loader platform vfs observability)

# Standalone clean-room guest PE benchmark (cannot run on native Windows — imports
# ONLY kernelx.dll, xgameruntime.dll, xcrdapi.dll, d3d12_xs.dll via .def stubs + /MT CRT).
if (WIN32 AND MSVC)
  set(XBSX_BENCH_LIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/bench-libs")
  file(MAKE_DIRECTORY "${XBSX_BENCH_LIB_DIR}")
  set(XBSX_BENCH_LIBS "")
  foreach(_dll kernelx xgameruntime xcrdapi d3d12_xs)
    set(_def "${CMAKE_CURRENT_SOURCE_DIR}/bench/defs/${_dll}.def")
    set(_lib "${XBSX_BENCH_LIB_DIR}/${_dll}.lib")
    add_custom_command(
      OUTPUT "${_lib}"
      COMMAND "${CMAKE_AR}" /NOLOGO /MACHINE:X64 "/DEF:${_def}" "/OUT:${_lib}"
      DEPENDS "${_def}"
      COMMENT "Generating clean-room import library ${_dll}.lib from ${_dll}.def"
      VERBATIM)
    list(APPEND XBSX_BENCH_LIBS "${_lib}")
  endforeach()
  add_custom_target(xbsx_bench_implibs DEPENDS ${XBSX_BENCH_LIBS})

  add_executable(xbsx_bench bench/xbsx_bench_guest.cpp)
  add_dependencies(xbsx_bench xbsx_bench_implibs)
  set_property(TARGET xbsx_bench PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
  target_link_libraries(xbsx_bench PRIVATE ${XBSX_BENCH_LIBS})

  # Unified-memory saturation stress guest (large resident pool + per-frame dirty streaming).
  add_executable(xbsx_bench2 bench/xbsx_bench2_guest.cpp)
  add_dependencies(xbsx_bench2 xbsx_bench_implibs)
  set_property(TARGET xbsx_bench2 PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
  target_link_libraries(xbsx_bench2 PRIVATE ${XBSX_BENCH_LIBS})
endif()

# Full emulator end-to-end integration test (cold + warm PSO cache via LoadAndRun).
add_executable(emu_bench_demo bench/emu_bench_demo.cpp)
target_link_libraries(emu_bench_demo PRIVATE loader platform graphics shaders memory vfs observability)
if (TARGET xbsx_bench)
  add_dependencies(emu_bench_demo xbsx_bench)
endif()

# Expanded runtime surfaces test (config, controls/GameInput/XInput, XTaskQueue, XGameSave, DXR, audio).
add_executable(surfaces_demo bench/surfaces_demo.cpp)
target_link_libraries(surfaces_demo PRIVATE platform vfs observability)

# TODO (needs GDK / LLVM): the loader PE impl, the shaders RDNA2 decoder,
# testapp/ — see ../research/04-architecture-and-roadmap.md.

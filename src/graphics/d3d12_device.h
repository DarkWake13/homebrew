// graphics/d3d12_device.h — bring up a real D3D12 device on the host GPU.
// Route A (D3D12.X -> native D3D12, see ../../research/02-graphics-and-shaders.md)
// targets the host's own D3D12 runtime; this proves the device + queries the
// feature surface the translation layer depends on (shader model, binding/heap
// tiers, mesh shaders for NGG, wave ops for Wave64-on-Wave32).
#pragma once

#include <cstdint>
#include <string>

namespace gfx {

struct DeviceInfo {
    bool        created = false;
    std::string adapter;             // adapter description
    uint64_t    vram_bytes = 0;
    uint32_t    feature_level = 0;   // D3D_FEATURE_LEVEL numeric (0xC000 = 12_0 …)
    int         shader_model_major = 0;
    int         shader_model_minor = 0;
    int         resource_binding_tier = 0;
    int         resource_heap_tier = 0;
    bool        mesh_shaders = false;
    bool        wave_ops = false;
    bool        gpu_upload_heaps = false;
    bool        warp = false;        // true if we fell back to the software adapter
    std::string error;
};

// Create a device on the best hardware adapter (highest feature level), falling
// back to WARP if no hardware device can be created. `created`==false on failure.
DeviceInfo CreateBestDevice(bool enable_debug_layer = false, bool prefer_warp = false);

// Create a throwaway device + a minimal root signature (one UAV at u0, matching
// the lifter's `RWStructuredBuffer<uint> _xbsx_out`) and try to build a compute
// pipeline state from the given DXIL. Succeeding proves the DXIL is valid and
// bindable on a live GPU. Returns false and fills `error` otherwise.
bool TryCreateComputePipeline(const uint8_t* dxil, size_t size, std::string* error);

// Like TryCreateComputePipeline, but with a GENEROUS root signature that is a
// superset of every corpus shader's lifted (tables-mode) interface: root UAVs at
// u0+u1, an SRV descriptor table t0..t7, and a sampler table s0..s3. One layout that
// binds any default-lifted compute shader regardless of which CB/texture/sampler
// slots it uses, so a whole real-ISA corpus can be proven PSO-bindable on a live GPU
// without a per-shader root signature. Returns false and fills `error` otherwise.
bool TryCreateComputePipelineGeneric(const uint8_t* dxil, size_t size, std::string* error);

// Dispatch + read back a compute shader against that same generous Tables-mode root
// signature: binds u0 (`out[0..out_count)`), u1 (`mem_inout[0..mem_count)` pre-seeded
// before dispatch and read back afterwards), and t0 (`cb_data[0..cb_count)`), plus
// valid default descriptors in u2..u7, t1..t7, s0..s3.
bool RunComputeGeneric(const uint8_t* dxil, size_t size,
                       uint32_t* mem_inout, size_t mem_count,
                       const uint32_t* cb_data, size_t cb_count,
                       uint32_t* out, size_t out_count, std::string* error);

// Resource binding model for external-input resources (constant buffer, later
// textures/samplers). `Bindless` is the SM6.6 dynamic-resource path
// (`ResourceDescriptorHeap[]`), which mirrors RDNA2's in-memory descriptor model
// and needs Shader Model >= 6.6 and Resource Binding Tier 3. `Tables` is the
// classic descriptor-table / Model-1 path that binds on every D3D12 tier — the
// low-tier fallback (not yet implemented on the dispatch side).
enum class BindingModel { Tables, Bindless };

// Query the best hardware adapter and decide which binding model it supports.
// Returns `Bindless` iff SM >= 6.6 and Resource Binding Tier 3, else `Tables`.
// This is the one capability seam: codegen (LiftOptions::bindless) and dispatch
// both branch on it, so adding the Tables fallback later is filling in a branch,
// not a rewrite.
BindingModel QueryBindingModel();

// Run a lifted compute shader that reads a bound CONSTANT BUFFER, on the GPU,
// through a shader-visible descriptor heap, and read back its output. The output
// stays a root UAV @u0 (the proven path); the constant buffer `cb_data[0..cb_count)`
// is uploaded to a default-heap raw buffer and exposed as a ByteAddressBuffer SRV
// in the heap. On a `Bindless`-capable device the shader indexes it via
// `ResourceDescriptorHeap[0]` (root sig flagged CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED);
// the `Tables` fallback is stubbed and returns an error for now. The DXIL must have
// been lifted with LiftOptions::bindless and compiled as cs_6_6. Returns false and
// fills `error` on any failure (including an unsupported binding model).
bool RunComputeWithConstantBuffer(const uint8_t* dxil, size_t size,
                                  const uint32_t* cb_data, size_t cb_count,
                                  uint32_t* out, size_t out_count, std::string* error);

// Run a lifted compute shader that fetches a 2D TEXTURE, on the GPU, through a
// shader-visible descriptor heap, and read back its output. `texels` is a row-major
// width*height array of RGBA uints (DXGI_FORMAT_R32G32B32A32_UINT, 4 uints/texel),
// uploaded to a default-heap Texture2D and exposed as an SRV at heap slot 0. On a
// `Bindless`-capable device the shader reads it via `ResourceDescriptorHeap[0]`
// (`Texture2D<uint4>`); the `Tables` fallback is stubbed (returns an error), as with
// the constant buffer. Output stays a root UAV @u0. The DXIL must have been lifted
// with LiftOptions::bindless and compiled as cs_6_6. Returns false + `error` on failure.
bool RunComputeWithTexture(const uint8_t* dxil, size_t size, const uint32_t* texels,
                           uint32_t width, uint32_t height, uint32_t* out,
                           size_t out_count, std::string* error);

// Run a lifted compute shader that SAMPLES a 2D texture, on the GPU, through a
// shader-visible SRV heap plus a sampler heap. `texels` is a row-major width*height
// array of RGBA floats (DXGI_FORMAT_R32G32B32A32_FLOAT, 4 floats/texel), uploaded to
// a default-heap Texture2D and exposed as an SRV at SRV-heap slot 0; a point sampler
// (clamp) sits at sampler-heap slot 0. On a `Bindless`-capable device the shader reads
// them via `ResourceDescriptorHeap[0]` / `SamplerDescriptorHeap[0]` (the root sig sets
// both directly-indexed flags); the `Tables` fallback is stubbed. Output stays a root
// UAV @u0. The DXIL must be lifted with LiftOptions::bindless and compiled as cs_6_6.
// Returns false + `error` on failure.
bool RunComputeWithSampledTexture(const uint8_t* dxil, size_t size, const float* texels,
                                  uint32_t width, uint32_t height, uint32_t* out,
                                  size_t out_count, std::string* error);

// Actually RUN the lifted compute shader on the GPU and read back its output.
// Builds the same root-UAV@u0 signature + PSO, binds a `out_count`-element uint
// UAV buffer, dispatches one thread group (1,1,1), copies the buffer to a readback
// heap, and fills `out[0..out_count)` with the result. This is the end-to-end proof
// that the translated shader not only compiles but computes the right values.
// Returns false and fills `error` on any failure.
bool RunComputeAndReadback(const uint8_t* dxil, size_t size, uint32_t* out,
                           size_t out_count, std::string* error);

// Run a lifted GRAPHICS pipeline on the GPU: a vertex + pixel shader, a draw, and a
// pixel read back from the render target — the "hello triangle, lifted from RDNA2
// ISA" proof, and the first non-compute PSO. `vtx_data`/`vtx_bytes` is the vertex
// buffer (uploaded to a default-heap raw buffer, exposed as a ByteAddressBuffer SRV
// at heap slot 0 — the VS fetches from it by SV_VertexID, so there is NO input-
// assembler layout); `vtx_count` vertices are drawn as a triangle list. The target is
// `num_render_targets` (1..8) R32G32B32A32_FLOAT render targets, cleared to 0; after
// the draw, the texel at (`read_x`,`read_y`) of EACH target is copied back, packed into
// `out_rgba` as `num_render_targets` consecutive float4s (RT i at `out_rgba[i*4]`) — so
// a pixel shader writing several `exp mrt0..N` (SV_Target0..N) can be proven. When
// `enable_depth` is true a D32_FLOAT depth buffer is bound and tested (cleared to 1,
// DepthFunc LESS, depth writes on), so a nearer fragment (smaller SV_Position.z) wins
// regardless of draw order. When `enable_blend` is true every bound render target uses the
// standard over-operator alpha blend (out.rgb = src.rgb*src.a + dst.rgb*(1-src.a), out.a =
// src.a + dst.a*(1-src.a)), so a translucent fragment composites over what the target
// already holds instead of overwriting it. On a `Bindless`-capable device the VS reads the vertex SRV
// via `ResourceDescriptorHeap[0]` (root sig flagged CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED);
// the `Tables` fallback is stubbed, as on the compute paths. The DXIL must be lifted
// with LiftOptions::stage Vertex/Pixel (+ bindless) and compiled as vs_6_6 / ps_6_6.
// Returns false + `error` on any failure (including an unsupported binding model).
bool RunGraphics(const uint8_t* vs_dxil, size_t vs_size,
                 const uint8_t* ps_dxil, size_t ps_size,
                 const void* vtx_data, size_t vtx_bytes, uint32_t vtx_count,
                 uint32_t rt_width, uint32_t rt_height, uint32_t num_render_targets,
                 bool enable_depth, bool enable_blend, uint32_t read_x, uint32_t read_y,
                 float* out_rgba, std::string* error);

// Like RunGraphics, but with an optional INDEX BUFFER: when `indices`/`index_count` are
// given, the draw is indexed (R32_UINT index buffer bound, `DrawIndexedInstanced`). The IA
// reads each index and feeds it as SV_VertexID, so the SRV-based vertex fetch reads the
// index-selected vertex — the vertex-reuse path real meshes use (a 4-vertex quad drawn as
// 6 indices, say). With `indices == nullptr` or `index_count == 0` it is a plain
// `DrawInstanced` of `vtx_count` vertices — exactly what RunGraphics forwards. When
// `cull_back` is true the rasterizer culls back-facing triangles (front = clockwise in
// screen space, D3D12's default FrontCounterClockwise=FALSE); false draws both windings, as
// RunGraphics does. All other parameters (render targets, depth, blend, readback) behave as
// in RunGraphics.
bool RunGraphicsIndexed(const uint8_t* vs_dxil, size_t vs_size,
                        const uint8_t* ps_dxil, size_t ps_size,
                        const void* vtx_data, size_t vtx_bytes, uint32_t vtx_count,
                        uint32_t rt_width, uint32_t rt_height, uint32_t num_render_targets,
                        bool enable_depth, bool enable_blend, bool cull_back,
                        const uint32_t* indices, uint32_t index_count,
                        uint32_t read_x, uint32_t read_y,
                        float* out_rgba, std::string* error);

// Like RunGraphics (single render target), but the pixel shader also SAMPLES a 2D
// texture — the first pixel-stage resource. ONE shader-visible CBV/SRV/UAV heap is
// shared across stages: slot 0 is the vertex SRV (the VS lifted with heap_slot_base 0),
// slot 1 is the texture SRV (the PS lifted with heap_slot_base 1, so its
// `ResourceDescriptorHeap[...]` index clears the VS's vertex slot); a point/clamp
// sampler sits at sampler-heap slot 0. `tex_texels` is a row-major `tex_w`*`tex_h` RGBA
// float array (DXGI_FORMAT_R32G32B32A32_FLOAT). The root sig flags both heaps directly
// indexed. One R32G32B32A32_FLOAT render target (cleared to 0); the (`read_x`,`read_y`)
// texel is returned in `out_rgba[0..4)`. Bindless-only (tables stubbed); VS/PS DXIL must
// be lifted with the matching stage + bindless + heap_slot_base and compiled vs/ps_6_6.
//
// `tex_mips` (1..16) is the texture's mip count. `tex_texels` holds every level
// concatenated finest-first — level L is `max(1,tex_w>>L)` x `max(1,tex_h>>L)`, 4
// floats/texel — so a multi-mip texture can be uploaded and the sampler (MIP point) picks
// a level. With `tex_mips == 1` the texture is single-level (the original behavior). A
// pixel shader whose `image_sample` lifts to implicit-derivative `.Sample` then selects
// the mip from the UV gradient; `.SampleLevel` (or a compute lift) always reads level 0.
bool RunGraphicsTextured(const uint8_t* vs_dxil, size_t vs_size,
                         const uint8_t* ps_dxil, size_t ps_size,
                         const void* vtx_data, size_t vtx_bytes, uint32_t vtx_count,
                         const float* tex_texels, uint32_t tex_w, uint32_t tex_h,
                         uint32_t tex_mips,
                         uint32_t rt_width, uint32_t rt_height,
                         uint32_t read_x, uint32_t read_y,
                         float* out_rgba, std::string* error);

} // namespace gfx

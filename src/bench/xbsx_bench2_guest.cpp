// bench/xbsx_bench2_guest.cpp — Xbox Series X Unified-Memory SATURATION benchmark guest PE.
// Linked ONLY against clean-room .def import libs (kernelx.dll, xgameruntime.dll,
// xcrdapi.dll, d3d12_xs.dll) + /MT static CRT: executes strictly inside our emulator,
// never on native Windows. Clean-room own-authored test content (no game material).
//
// Where xbsx_bench proves correctness on a modest workload, THIS one is built to push a
// discrete PC GPU (e.g. RTX 3090, 24 GB) to its limits using the idioms a real Xbox
// Series X title relies on — and to specifically exercise the hardest thing about
// emulating Scarlett's UNIFIED MEMORY on a split CPU-RAM / discrete-VRAM PC:
//
//   * Series X has ONE 16 GB GDDR6 pool shared by CPU and GPU. A title allocates a large
//     resident working set once and the CPU writes new geometry/instance/stream data
//     straight into buffers the GPU reads the same frame — zero staging, zero copies.
//   * On a PC that same pattern means the layer must keep the pool resident in VRAM and,
//     each frame, re-upload over PCIe ONLY the pages the CPU dirtied (MEM_WRITE_WATCH).
//
// So the benchmark builds a multi-GB unified pool of tiles (XMemAlloc), makes every tile
// VRAM-resident, then every frame has the 7 console worker cores "stream" (dirty) a
// configurable fraction of the pool while heavy Scarlett compute + a 3D scene run on top.
// The headline metrics are resident VRAM, per-frame dirty-upload bandwidth, and the
// percentage of the pool the write-watch tracker was able to KEEP (skip re-uploading).
#include "../platform/xbsx_abi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
// kernelx.dll
__declspec(dllimport) void*    XMemAlloc(size_t size, uint64_t attributes);
__declspec(dllimport) void     XMemFree(void* ptr, uint64_t attributes);
__declspec(dllimport) void     XMemQueryStats(XbsxMemoryStats* out);
__declspec(dllimport) int32_t  XbsxGetGamepadState(uint32_t port, XbsxGamepadState* out);

// xgameruntime.dll
__declspec(dllimport) int32_t  XGameRuntimeInitialize();
__declspec(dllimport) void     XGameRuntimeUninitialize();
__declspec(dllimport) uint32_t XSystemGetConsoleType();

// xcrdapi.dll
__declspec(dllimport) int32_t XStorageOpenFile(const char* console_path, void** out_file, uint64_t* out_size);
__declspec(dllimport) int32_t XStorageRead(void* file, uint64_t offset, void* dst, uint32_t bytes);
__declspec(dllimport) void    XStorageCloseFile(void* file);

// d3d12_xs.dll
__declspec(dllimport) int32_t  D3D12XsCreateDevice(const void* params, void** out_dev);
__declspec(dllimport) void     D3D12XsDestroyDevice(void* dev);
__declspec(dllimport) void     D3D12XsBeginFrame(void* dev);
__declspec(dllimport) int32_t  D3D12XsCompileRdna2Shader(void* dev, const char* asm_text, uint32_t stage,
                                                         uint32_t flags, uint64_t pso_hash, void** out_shader);
__declspec(dllimport) int32_t  D3D12XsDrawTriangle(void* dev, void* vs_shader, void* ps_shader,
                                                   const float* vertices, uint32_t vtx_bytes,
                                                   uint32_t vert_count, float* out_center_rgba4);
__declspec(dllimport) void     D3D12XsQueryStats(void* dev, XbsxGpuStats* out_stats);
__declspec(dllimport) int32_t  D3D12XsCreateSwapChainWindow(void* dev, uint32_t width, uint32_t height,
                                                            const char* title);
__declspec(dllimport) int32_t  D3D12XsPumpWindowEvents(void* dev);
__declspec(dllimport) int32_t  D3D12XsDispatchComputeRange(void* dev, void* shader, void* io_cpu_ptr,
                                                           uint64_t io_bytes, const uint32_t* cb_u32,
                                                           uint32_t cb_count, uint32_t tg_x,
                                                           uint32_t repeat_passes);
__declspec(dllimport) int32_t  D3D12XsRenderSceneAndPresent(
    void* dev, void* vs_shader, void* ps_shader, void* vtx_cpu_ptr, uint64_t vtx_bytes,
    uint32_t vtx_count, const uint32_t* indices, uint32_t idx_count, uint32_t layers,
    const char* hud_text, const float* hist_ms, uint32_t hist_count, uint32_t flags);
__declspec(dllimport) void     D3D12XsQueryMonitorStats(void* dev, XbsxMonitorStats* out_stats);
__declspec(dllimport) void     D3D12XsQuerySettings(void* dev, XbsxRuntimeSettings* out_settings);
}

namespace {

struct BenchOpts {
    bool     headless = false;
    uint32_t width = 2560;
    uint32_t height = 1440;
    uint32_t grid = 384;           // render-scene grid (385x385 verts/layer)
    uint32_t layers = 4;
    uint32_t pool_gb = 12;         // unified-memory working set to make VRAM-resident
    uint32_t tile_mb = 256;        // size of each unified tile (one VRAM mirror buffer)
    uint32_t stream_pct = 12;      // % of the pool the CPU re-streams (dirties) each frame
    uint32_t compute_passes = 64;  // trans_cs passes per compute tile per frame
    uint32_t compute_tiles = 6;    // how many tiles get the heavy compute pass each frame
    uint32_t frames = 0;           // 0 => run for `seconds`
    double   seconds = 20.0;
    bool     vsync = false;
};

struct VertexPosCol { float x, y, z, w; float r, g, b, a; };

struct Tile { uint32_t* ptr = nullptr; size_t bytes = 0; };

bool LoadVfsFile(const char* console_path, std::string* out_text) {
    void* f = nullptr;
    uint64_t sz = 0;
    if (XStorageOpenFile(console_path, &f, &sz) != 0 || sz == 0) return false;
    out_text->assign(static_cast<size_t>(sz), '\0');
    const int32_t rc = XStorageRead(f, 0, out_text->data(), static_cast<uint32_t>(sz));
    XStorageCloseFile(f);
    return rc == 0;
}

const char* kMeshVertexShaderIsa =
    "\tv_lshlrev_b32 v1, 5, v0\n"
    "\tbuffer_load_dwordx4 v[4:7], v1, s[0:3], 0\n"
    "\tbuffer_load_dwordx4 v[8:11], v1, s[0:3], 16\n"
    "\texp pos0, v4, v5, v6, v7, done\n"
    "\texp param0, v8, v9, v10, v11, done\n"
    "\ts_endpgm\n";

const char* kMeshPixelShaderIsa =
    "\tv_interp_p1_f32 v0, v2, attr0.x\n"
    "\tv_interp_p2_f32 v0, v3, attr0.x\n"
    "\tv_interp_p1_f32 v1, v2, attr0.y\n"
    "\tv_interp_p2_f32 v1, v3, attr0.y\n"
    "\tv_interp_p1_f32 v4, v2, attr0.z\n"
    "\tv_interp_p2_f32 v4, v3, attr0.z\n"
    "\tv_interp_p1_f32 v5, v2, attr0.w\n"
    "\tv_interp_p2_f32 v5, v3, attr0.w\n"
    "\texp mrt0, v0, v1, v4, v5, done, vm\n"
    "\ts_endpgm\n";

// 7 persistent console game cores. Each frame they do two jobs in parallel: refresh the
// render-scene mesh, and STREAM (dirty) an assigned slice of the unified tile pool — the
// write pattern the write-watch tracker must detect and re-upload over PCIe.
class ConsoleCpuJobPool {
public:
    static constexpr uint32_t kGameCores = 7;

    ConsoleCpuJobPool(VertexPosCol* verts, uint32_t side, const std::vector<Tile>* tiles)
        : verts_(verts), side_(side), tiles_(tiles) {
        for (uint32_t i = 0; i < kGameCores; ++i)
            workers_.emplace_back([this, i]() { WorkerLoop(i); });
    }
    ~ConsoleCpuJobPool() {
        { std::lock_guard<std::mutex> lk(mu_); stop_ = true; ++epoch_; }
        cv_work_.notify_all();
        for (auto& w : workers_) if (w.joinable()) w.join();
    }

    // Refresh the mesh and dirty tiles [stream_begin, stream_begin+stream_count) of the pool.
    void RunFrame(float time_sec, uint32_t stream_begin, uint32_t stream_count, uint64_t seed) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            time_sec_ = time_sec; stream_begin_ = stream_begin;
            stream_count_ = stream_count; seed_ = seed; done_ = 0; ++epoch_;
        }
        cv_work_.notify_all();
        std::unique_lock<std::mutex> lk(mu_);
        cv_done_.wait(lk, [this]() { return done_ == kGameCores; });
    }

private:
    void WorkerLoop(uint32_t id) {
        uint64_t seen = 0;
        for (;;) {
            float t; uint32_t sb, sc; uint64_t seed;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_work_.wait(lk, [&]() { return stop_ || epoch_ != seen; });
                if (stop_) return;
                seen = epoch_; t = time_sec_; sb = stream_begin_; sc = stream_count_; seed = seed_;
            }
            UpdateMeshRows(id, t);
            StreamTiles(id, sb, sc, seed);
            { std::lock_guard<std::mutex> lk(mu_); if (++done_ == kGameCores) cv_done_.notify_one(); }
        }
    }

    void UpdateMeshRows(uint32_t id, float t) {
        if (!verts_ || side_ == 0) return;
        const uint32_t r0 = (side_ * id) / kGameCores;
        const uint32_t r1 = (side_ * (id + 1u)) / kGameCores;
        const float inv = 1.0f / static_cast<float>(side_ - 1u);
        const float ca = std::cosf(t * 0.45f), sa = std::sinf(t * 0.45f);
        const float aspect = 9.0f / 16.0f;
        for (uint32_t r = r0; r < r1; ++r) {
            const float v = static_cast<float>(r) * inv * 2.0f - 1.0f;
            VertexPosCol* row = verts_ + static_cast<size_t>(r) * side_;
            for (uint32_t c = 0; c < side_; ++c) {
                const float u = static_cast<float>(c) * inv * 2.0f - 1.0f;
                const float d = std::sqrtf(u * u + v * v);
                const float h = 0.28f * (std::sinf(u * 5.2f + t * 2.1f) * std::cosf(v * 4.7f - t * 1.6f) +
                                         0.45f * std::sinf(d * 9.5f - t * 3.4f));
                const float rx = u * 1.45f * ca - v * 1.45f * sa;
                const float ry = u * 1.45f * sa + v * 1.45f * ca;
                const float pz = 2.15f + ry * 0.62f + h * 0.25f;
                const float iz = 1.55f / (pz > 0.35f ? pz : 0.35f);
                const float nh = std::min(1.0f, std::max(0.0f, (h + 0.42f) / 0.84f));
                VertexPosCol& o = row[c];
                o.x = rx * iz * aspect; o.y = -(ry * 0.56f - h * 0.72f - 0.05f) * iz;
                o.z = std::min(0.98f, std::max(0.02f, (pz - 0.4f) / 3.8f)); o.w = 1.0f;
                o.r = 0.08f + 0.88f * nh * nh; o.g = 0.22f + 0.72f * (1.0f - std::fabsf(nh - 0.52f) * 1.6f);
                o.b = 0.35f + 0.65f * (1.0f - nh); o.a = 1.0f;
            }
        }
    }

    // Write a fresh pattern across this worker's share of the streamed tiles. Rewriting the
    // whole tile dirties all its pages (the "new chunk streamed in this frame" case).
    void StreamTiles(uint32_t id, uint32_t begin, uint32_t count, uint64_t seed) {
        if (!tiles_ || count == 0) return;
        const size_t n = tiles_->size();
        for (uint32_t k = id; k < count; k += kGameCores) {
            const Tile& tl = (*tiles_)[(begin + k) % n];
            if (!tl.ptr) continue;
            const size_t words = tl.bytes / sizeof(uint32_t);
            uint32_t x = static_cast<uint32_t>(seed * 2654435761u + (begin + k) * 40503u + 1u);
            for (size_t i = 0; i < words; ++i) {
                x ^= x << 13; x ^= x >> 17; x ^= x << 5;  // xorshift stream content
                tl.ptr[i] = x;
            }
        }
    }

    VertexPosCol*            verts_ = nullptr;
    uint32_t                 side_ = 0;
    const std::vector<Tile>* tiles_ = nullptr;
    std::mutex               mu_;
    std::condition_variable  cv_work_, cv_done_;
    std::vector<std::thread> workers_;
    uint64_t                 epoch_ = 0, seed_ = 0;
    uint32_t                 done_ = 0, stream_begin_ = 0, stream_count_ = 0;
    float                    time_sec_ = 0.0f;
    bool                     stop_ = false;
};

BenchOpts ParseArgs(int argc, char** argv) {
    BenchOpts o;
    auto u32 = [](const char* s) { return static_cast<uint32_t>(std::strtoul(s, nullptr, 10)); };
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--headless") o.headless = true;
        else if (a == "--vsync") o.vsync = true;
        else if (a.rfind("--frames=", 0) == 0) o.frames = u32(a.c_str() + 9);
        else if (a.rfind("--seconds=", 0) == 0) o.seconds = std::strtod(a.c_str() + 10, nullptr);
        else if (a.rfind("--grid=", 0) == 0) o.grid = u32(a.c_str() + 7);
        else if (a.rfind("--layers=", 0) == 0) o.layers = u32(a.c_str() + 9);
        else if (a.rfind("--pool-gb=", 0) == 0) o.pool_gb = u32(a.c_str() + 10);
        else if (a.rfind("--tile-mb=", 0) == 0) o.tile_mb = u32(a.c_str() + 10);
        else if (a.rfind("--stream-pct=", 0) == 0) o.stream_pct = u32(a.c_str() + 13);
        else if (a.rfind("--compute-passes=", 0) == 0) o.compute_passes = u32(a.c_str() + 17);
        else if (a.rfind("--compute-tiles=", 0) == 0) o.compute_tiles = u32(a.c_str() + 16);
    }
    if (o.grid < 16) o.grid = 16;
    if (o.grid > 1024) o.grid = 1024;
    if (o.layers < 1) o.layers = 1;
    if (o.tile_mb < 16) o.tile_mb = 16;
    if (o.stream_pct > 100) o.stream_pct = 100;
    if (o.headless && o.frames == 0 && o.seconds <= 0.0) o.frames = 240;
    return o;
}

} // namespace

int main(int argc, char** argv) {
    BenchOpts opts = ParseArgs(argc, argv);

    std::printf("[guest] xbsx_bench2 (Xbox Series X unified-memory saturation) starting...\n");
    if (XGameRuntimeInitialize() != 0) { std::printf("FAIL: XGameRuntimeInitialize\n"); return 1; }
    if (XSystemGetConsoleType() != 5u) { std::printf("FAIL: console type\n"); XGameRuntimeUninitialize(); return 2; }

    std::string branchy_isa, trans_isa;
    if (!LoadVfsFile("G:\\branchy_cs_isa.s", &branchy_isa) ||
        !LoadVfsFile("G:\\trans_cs_isa.s", &trans_isa)) {
        std::printf("FAIL: XStorageOpenFile streaming G:\\*.s\n");
        XGameRuntimeUninitialize(); return 3;
    }

    void* dev = nullptr;
    if (D3D12XsCreateDevice(nullptr, &dev) != 0 || !dev) {
        std::printf("FAIL: D3D12XsCreateDevice\n"); XGameRuntimeUninitialize(); return 4;
    }

    XbsxRuntimeSettings rset{};
    D3D12XsQuerySettings(dev, &rset);
    if (rset.width > 0 && rset.height > 0 && opts.width == 2560 && opts.height == 1440) {
        opts.width = static_cast<uint32_t>(rset.width * rset.render_scale);
        opts.height = static_cast<uint32_t>(rset.height * rset.render_scale);
    }
    // Keep the resident pool under the emulator's VRAM budget (leave headroom for the
    // swapchain, depth buffer and compute scratch) so tiles don't get evicted.
    if (rset.vram_budget_mb > 2048) {
        const uint32_t cap_gb = (rset.vram_budget_mb - 2048u) / 1024u;
        if (cap_gb > 0 && opts.pool_gb > cap_gb) {
            std::printf("[bench2] capping pool %u GB -> %u GB (VRAM budget %u MB)\n",
                        opts.pool_gb, cap_gb, rset.vram_budget_mb);
            opts.pool_gb = cap_gb;
        }
    }

    const auto tc0 = std::chrono::steady_clock::now();
    void* trans_sh = nullptr; void* branchy_sh = nullptr; void* vs_sh = nullptr; void* ps_sh = nullptr;
    if (D3D12XsCompileRdna2Shader(dev, trans_isa.c_str(), XBSX_STAGE_COMPUTE,
                                  XBSX_COMPILE_WAVE_NATIVE, 0xB20000010001ULL, &trans_sh) != 0 ||
        D3D12XsCompileRdna2Shader(dev, branchy_isa.c_str(), XBSX_STAGE_COMPUTE,
                                  XBSX_COMPILE_WAVE_NATIVE, 0xB20000020002ULL, &branchy_sh) != 0 ||
        D3D12XsCompileRdna2Shader(dev, kMeshVertexShaderIsa, XBSX_STAGE_VERTEX,
                                  XBSX_COMPILE_DEFAULT, 0xB20000030003ULL, &vs_sh) != 0 ||
        D3D12XsCompileRdna2Shader(dev, kMeshPixelShaderIsa, XBSX_STAGE_PIXEL,
                                  XBSX_COMPILE_DEFAULT, 0xB20000040004ULL, &ps_sh) != 0) {
        std::printf("FAIL: D3D12XsCompileRdna2Shader\n");
        D3D12XsDestroyDevice(dev); XGameRuntimeUninitialize(); return 5;
    }
    const double compile_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - tc0).count();

    // Allocate the unified tile pool. Each tile becomes one VRAM-resident mirror buffer the
    // first time it is dispatched on, so N tiles * tile_mb drives resident VRAM up toward
    // the pool target. Allocation is best-effort: if XMemAlloc starts failing we keep the
    // tiles we got (the real hardware-memory ceiling of this PC is itself a valid result).
    const size_t tile_bytes = static_cast<size_t>(opts.tile_mb) * 1024ull * 1024ull;
    const uint32_t tile_target =
        static_cast<uint32_t>((static_cast<uint64_t>(opts.pool_gb) * 1024ull + opts.tile_mb - 1u) / opts.tile_mb);
    std::vector<Tile> tiles;
    tiles.reserve(tile_target);
    for (uint32_t i = 0; i < tile_target; ++i) {
        auto* p = static_cast<uint32_t*>(XMemAlloc(tile_bytes, 0));
        if (!p) { std::printf("[bench2] XMemAlloc stopped at tile %u/%u (hit memory ceiling)\n", i, tile_target); break; }
        tiles.push_back({p, tile_bytes});
    }
    if (tiles.empty()) { std::printf("FAIL: no unified tiles allocated\n"); return 6; }
    const double pool_gb_real = static_cast<double>(tiles.size()) * static_cast<double>(tile_bytes) /
                                (1024.0 * 1024.0 * 1024.0);

    // Seed every tile once (touch all pages so they are backed + carry initial content).
    for (auto& tl : tiles) {
        const size_t words = tl.bytes / sizeof(uint32_t);
        for (size_t i = 0; i < words; ++i) tl.ptr[i] = 0x51515100u + static_cast<uint32_t>(i & 0xFFu);
    }

    // Render-scene geometry (same lifted RDNA2 VS/PS pipeline as xbsx_bench).
    const uint32_t side = opts.grid + 1u;
    const uint32_t vtx_count = side * side;
    const uint64_t vtx_bytes = static_cast<uint64_t>(vtx_count) * sizeof(VertexPosCol);
    auto* vtx_pool = static_cast<VertexPosCol*>(XMemAlloc(static_cast<size_t>(vtx_bytes), 0));
    if (!vtx_pool) { std::printf("FAIL: vtx XMemAlloc\n"); return 7; }
    const uint32_t quad = side - 1u;
    const uint32_t idx_count = quad * quad * 6u;
    std::vector<uint32_t> indices(idx_count);
    { size_t p = 0;
      for (uint32_t r = 0; r < quad; ++r) for (uint32_t c = 0; c < quad; ++c) {
          const uint32_t i0 = r * side + c, i2 = i0 + side;
          indices[p++] = i0; indices[p++] = i2; indices[p++] = i0 + 1u;
          indices[p++] = i0 + 1u; indices[p++] = i2; indices[p++] = i2 + 1u;
      } }

    ConsoleCpuJobPool cpu(vtx_pool, side, &tiles);
    cpu.RunFrame(0.0f, 0, 0, 0);

    if (!opts.headless &&
        D3D12XsCreateSwapChainWindow(dev, opts.width, opts.height,
            "XBSX Clean-Room Emulator - Series X UNIFIED-MEMORY Saturation") != 0) {
        std::printf("FAIL: D3D12XsCreateSwapChainWindow\n"); return 8;
    }

    // Residency warm-up: dispatch one compute pass on every tile so each gets its persistent
    // VRAM mirror (the pool becomes fully resident). First touch = full upload of the pool.
    const uint32_t cb[2] = {5u, 0u};
    std::printf("[bench2] warming residency: %zu tiles x %u MB = %.2f GB -> VRAM...\n",
                tiles.size(), opts.tile_mb, pool_gb_real);
    for (auto& tl : tiles) {
        if (D3D12XsDispatchComputeRange(dev, trans_sh, tl.ptr, tl.bytes, cb, 2, 65535u, 1u) != 0) {
            std::printf("[bench2] (warm) dispatch returned error — likely VRAM ceiling, continuing\n");
            break;
        }
    }

    const uint32_t stream_count = std::max<uint32_t>(
        (opts.stream_pct == 0) ? 0u : 1u,
        static_cast<uint32_t>(tiles.size()) * opts.stream_pct / 100u);
    const uint32_t comp_tiles = std::min<uint32_t>(opts.compute_tiles, static_cast<uint32_t>(tiles.size()));

    std::printf("[bench2] pool=%.2f GB (%zu x %u MB) | stream=%u%% (%u tiles/frame) | "
                "compute=%u tiles x %u passes | scene=%u tris x %u layers\n",
                pool_gb_real, tiles.size(), opts.tile_mb, opts.stream_pct, stream_count,
                comp_tiles, opts.compute_passes, idx_count / 3u, opts.layers);

    std::vector<float> hist; hist.reserve(120);
    double sum_ms = 0.0;
    uint32_t frame = 0, stream_cursor = 0, comp_cursor = 0;
    uint64_t last_uploaded = 0;
    const auto t0 = std::chrono::steady_clock::now();
    auto t_log = t0, t_prev = t0;

    for (;;) {
        if (opts.frames > 0 && frame >= opts.frames) break;
        const auto now = std::chrono::steady_clock::now();
        const double el = std::chrono::duration<double>(now - t0).count();
        if (opts.frames == 0 && opts.seconds > 0.0 && el >= opts.seconds) break;
        if (!opts.headless && D3D12XsPumpWindowEvents(dev) != 0) {
            std::printf("[bench2] window closed at frame %u\n", frame); break;
        }

        D3D12XsBeginFrame(dev);

        // 1) 7 cores refresh the scene mesh AND stream (dirty) this frame's slice of the pool.
        cpu.RunFrame(static_cast<float>(el), stream_cursor, stream_count, frame + 1u);
        if (stream_count > 0) stream_cursor = (stream_cursor + stream_count) % static_cast<uint32_t>(tiles.size());

        // 2) Heavy Scarlett compute across a rotating set of resident tiles. The streamed
        //    tiles re-upload only their dirty pages; the rest stay resident (skipped-clean).
        for (uint32_t k = 0; k < comp_tiles; ++k) {
            const Tile& tl = tiles[(comp_cursor + k) % tiles.size()];
            if (D3D12XsDispatchComputeRange(dev, trans_sh, tl.ptr, tl.bytes, cb, 2, 65535u,
                                            opts.compute_passes) != 0) {
                std::printf("FAIL: compute dispatch frame %u\n", frame); return 9;
            }
        }
        if (!tiles.empty()) comp_cursor = (comp_cursor + comp_tiles) % static_cast<uint32_t>(tiles.size());

        XbsxGpuStats gs{}; XbsxMonitorStats ms{};
        D3D12XsQueryStats(dev, &gs);
        D3D12XsQueryMonitorStats(dev, &ms);

        const double dt = std::chrono::duration<double, std::milli>(now - t_prev).count();
        t_prev = now;
        if (frame > 0) {
            sum_ms += dt;
            if (hist.size() == 120) hist.erase(hist.begin());
            hist.push_back(static_cast<float>(dt));
        }

        if (!opts.headless) {
            const double avg = (frame > 0) ? (sum_ms / frame) : ms.gpu_pass_ms;
            const double fps = (avg > 0.001) ? (1000.0 / avg) : 0.0;
            const uint64_t tot = gs.bytes_uploaded + gs.bytes_skipped_clean;
            const double saved = tot ? (100.0 * static_cast<double>(gs.bytes_skipped_clean) / tot) : 0.0;
            const double up_mb = static_cast<double>(gs.bytes_uploaded - last_uploaded) / (1024.0 * 1024.0);
            char hud[1200]{};
            std::snprintf(hud, sizeof(hud),
                "XBSX CLEAN-ROOM EMULATOR | UNIFIED-MEMORY SATURATION (%ux%u)\n"
                "FPS: %6.1f | FRAME: %5.2f MS | GPU: %5.2f MS | %s\n"
                "UNIFIED POOL: %.2f GB RESIDENT (%zu TILES) | VRAM %.2f/%.2f GB\n"
                "STREAM: %u%%/FRAME = %.0f MB DIRTY-UPLOAD | KEPT %.1f%% RESIDENT\n"
                "COMPUTE: %llu DISPATCHES (%llu MTHREADS) | SCENE %u TRIS x%u\n"
                "PCIe TOTAL: UP %.1f GB | CLEAN %.1f GB | PSO %lluH/%lluM | ESC EXIT",
                opts.width, opts.height, fps, avg, ms.gpu_pass_ms, gs.gpu_name,
                pool_gb_real, tiles.size(),
                static_cast<double>(ms.vram_used_bytes) / (1024.0*1024.0*1024.0),
                static_cast<double>(ms.vram_budget_bytes) / (1024.0*1024.0*1024.0),
                opts.stream_pct, up_mb, saved,
                static_cast<unsigned long long>(gs.dispatches),
                static_cast<unsigned long long>(ms.compute_threads / 1000000ull),
                idx_count / 3u, opts.layers,
                static_cast<double>(gs.bytes_uploaded) / (1024.0*1024.0*1024.0),
                static_cast<double>(gs.bytes_skipped_clean) / (1024.0*1024.0*1024.0),
                static_cast<unsigned long long>(gs.pso_cache_hits),
                static_cast<unsigned long long>(gs.pso_cache_misses));
            const uint32_t pf = opts.vsync ? XBSX_PRESENT_VSYNC : XBSX_PRESENT_TEARING;
            if (D3D12XsRenderSceneAndPresent(dev, vs_sh, ps_sh, vtx_pool, vtx_bytes, vtx_count,
                                             indices.data(), idx_count, opts.layers,
                                             hud, hist.data(), static_cast<uint32_t>(hist.size()), pf) != 0) {
                std::printf("FAIL: RenderSceneAndPresent frame %u\n", frame); return 10;
            }
        }
        last_uploaded = gs.bytes_uploaded;

        if (std::chrono::duration<double>(now - t_log).count() >= 1.0) {
            t_log = now;
            const double avg = (frame > 0) ? (sum_ms / frame) : ms.frame_ms;
            std::printf("[mon t=%.1fs] frame=%u fps=%.1f gpu=%.2fms vram=%.2fGB up=%.1fGB kept=%.1f%%\n",
                        el, frame, (avg > 0.001) ? (1000.0 / avg) : 0.0, ms.gpu_pass_ms,
                        static_cast<double>(ms.vram_used_bytes) / (1024.0*1024.0*1024.0),
                        static_cast<double>(gs.bytes_uploaded) / (1024.0*1024.0*1024.0),
                        (gs.bytes_uploaded + gs.bytes_skipped_clean)
                            ? 100.0 * static_cast<double>(gs.bytes_skipped_clean) /
                              static_cast<double>(gs.bytes_uploaded + gs.bytes_skipped_clean) : 0.0);
        }
        ++frame;
    }

    const double total_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    XbsxGpuStats gs{}; XbsxMonitorStats ms{}; XbsxMemoryStats mems{};
    D3D12XsQueryStats(dev, &gs);
    D3D12XsQueryMonitorStats(dev, &ms);
    XMemQueryStats(&mems);
    const uint64_t tot = gs.bytes_uploaded + gs.bytes_skipped_clean;
    const double saved = tot ? (100.0 * static_cast<double>(gs.bytes_skipped_clean) / tot) : 0.0;
    const double up_gb = static_cast<double>(gs.bytes_uploaded) / (1024.0*1024.0*1024.0);
    const double up_bw = (total_s > 0.0) ? (up_gb / total_s) : 0.0;

    std::printf("[bench2] adapter          : %s (ReBAR=%u)\n", gs.gpu_name, gs.gpu_upload_rebar);
    std::printf("[bench2] shader setup     : %.2f ms (PSO hits=%llu misses=%llu)\n", compile_ms,
                static_cast<unsigned long long>(gs.pso_cache_hits),
                static_cast<unsigned long long>(gs.pso_cache_misses));
    std::printf("[bench2] %u frames        : %.2f s (%.2f ms/frame, %.1f FPS)\n",
                frame, total_s, (frame ? total_s * 1000.0 / frame : 0.0),
                (total_s > 0.0 ? frame / total_s : 0.0));
    std::printf("[bench2] unified pool     : %.2f GB resident (%zu x %u MB tiles)\n",
                pool_gb_real, tiles.size(), opts.tile_mb);
    std::printf("[bench2] VRAM residency   : %.2f / %.2f GB used\n",
                static_cast<double>(ms.vram_used_bytes) / (1024.0*1024.0*1024.0),
                static_cast<double>(ms.vram_budget_bytes) / (1024.0*1024.0*1024.0));
    std::printf("[bench2] write-watch PCIe : uploaded=%.2f GB, kept-resident=%.2f GB (%.2f%% kept), %.2f GB/s avg\n",
                up_gb, static_cast<double>(gs.bytes_skipped_clean) / (1024.0*1024.0*1024.0), saved, up_bw);
    std::printf("[bench2] GPU work         : %llu dispatches (%llu Mthreads), %llu draws (%llu Mtris)\n",
                static_cast<unsigned long long>(gs.dispatches),
                static_cast<unsigned long long>(ms.compute_threads / 1000000ull),
                static_cast<unsigned long long>(gs.draws),
                static_cast<unsigned long long>(ms.triangles_rendered / 1000000ull));
    std::printf("[bench2] XMem budget      : allocs=%llu system=%llu MB\n",
                static_cast<unsigned long long>(mems.alloc_count),
                static_cast<unsigned long long>(mems.system_bytes / (1024ull * 1024ull)));

    for (auto& tl : tiles) XMemFree(tl.ptr, 0);
    XMemFree(vtx_pool, 0);
    D3D12XsDestroyDevice(dev);
    XGameRuntimeUninitialize();
    std::printf("PASS: Xbox Series X unified-memory saturation benchmark complete!\n");
    return 0;
}

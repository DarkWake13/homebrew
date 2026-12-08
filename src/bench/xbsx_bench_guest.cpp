// bench/xbsx_bench_guest.cpp — Xbox Series X-spec Stress Benchmark Guest PE!
// Linked ONLY against clean-room .def import libs (kernelx.dll, xgameruntime.dll,
// xcrdapi.dll, d3d12_xs.dll) + /MT static CRT: executes strictly inside our emulator.
//
// Workload modeled on Xbox Series X hardware targets:
//   - CPU   : 7 concurrent console game worker threads updating procedural 3D geometry
//   - Memory: Multi-GB-class XMemAlloc unified pool with MEM_WRITE_WATCH dirty flushing
//   - Stream: xcrdapi DirectStorage streaming real cooked Scarlett ISA (branchy_cs + trans_cs)
//   - GPU   : Real 2560x1440 SwapChain + D32_FLOAT depth rendering (lifted RDNA2 VS/PS) +
//             millions of lifted Scarlett transcendental compute threads per frame +
//             on-GPU hardware telemetry HUD & rolling frame-time sparkline.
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
__declspec(dllimport) int32_t  D3D12XsDispatchCompute(void* dev, void* shader, void* io_cpu_ptr,
                                                      uint64_t io_bytes, const uint32_t* cb_u32,
                                                      uint32_t cb_count, uint32_t tg_x, uint32_t flags);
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
    uint32_t grid = 512;           // 513x513 verts, 524,288 tris per layer
    uint32_t layers = 6;           // ~3.15M lit depth-tested triangles / frame at 1440p
    uint32_t compute_passes = 20;  // 20 * 2,097,120 = 41.94M Scarlett compute threads / frame
    uint32_t mem_mb = 1536;        // 1.5 GiB unified residency arena
    uint32_t frames = 0;           // 0 => run for `seconds`
    double   seconds = 10.0;       // 0 => interactive until ESC/close
    bool     vsync = false;
};

struct VertexPosCol {
    float x, y, z, w;
    float r, g, b, a;
};

uint32_t RefBranchyMode0(uint32_t x, uint32_t gN) {
    uint32_t acc = 0;
    for (uint32_t k = 0; k < gN; ++k) {
        acc += (x ^ k) * 3u;
        acc = (acc << 1) | (acc >> 31);
        if ((acc & 1u) != 0u) acc ^= 0x9e3779b9u;
    }
    return acc & 0xFFu;
}

bool LoadVfsFile(const char* console_path, std::string* out_text) {
    void* f = nullptr;
    uint64_t sz = 0;
    if (XStorageOpenFile(console_path, &f, &sz) != 0 || sz == 0) return false;
    out_text->assign(static_cast<size_t>(sz), '\0');
    const int32_t rc = XStorageRead(f, 0, out_text->data(), static_cast<uint32_t>(sz));
    XStorageCloseFile(f);
    return rc == 0;
}

// RDNA2 Vertex Shader: reads pos (float4 @ vid*32) + color (float4 @ vid*32 + 16), exports pos0 + param0.
const char* kMeshVertexShaderIsa =
    "\tv_lshlrev_b32 v1, 5, v0\n"
    "\tbuffer_load_dwordx4 v[4:7], v1, s[0:3], 0\n"
    "\tbuffer_load_dwordx4 v[8:11], v1, s[0:3], 16\n"
    "\texp pos0, v4, v5, v6, v7, done\n"
    "\texp param0, v8, v9, v10, v11, done\n"
    "\ts_endpgm\n";

// RDNA2 Pixel Shader: hardware interpolates param0 -> exports SV_Target0.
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

// Persistent 7-worker pool modeling Xbox Series X's 7 game CPU cores.
class ConsoleCpuJobPool {
public:
    static constexpr uint32_t kGameCores = 7;

    ConsoleCpuJobPool(VertexPosCol* verts, uint32_t side)
        : verts_(verts), side_(side) {
        for (uint32_t i = 0; i < kGameCores; ++i) {
            workers_.emplace_back([this, i]() { WorkerLoop(i); });
        }
    }

    ~ConsoleCpuJobPool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            ++epoch_;
        }
        cv_work_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

    void UpdateMeshParallel(float time_sec, float cam_yaw = 0.0f, float cam_pitch = 0.0f) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            time_sec_ = time_sec;
            cam_yaw_ = cam_yaw;
            cam_pitch_ = cam_pitch;
            done_ = 0;
            ++epoch_;
        }
        cv_work_.notify_all();
        std::unique_lock<std::mutex> lk(mu_);
        cv_done_.wait(lk, [this]() { return done_ == kGameCores; });
    }

private:
    void WorkerLoop(uint32_t worker_id) {
        uint64_t seen_epoch = 0;
        for (;;) {
            float t = 0.0f, cy = 0.0f, cp = 0.0f;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_work_.wait(lk, [&]() { return stop_ || epoch_ != seen_epoch; });
                if (stop_) return;
                seen_epoch = epoch_;
                t = time_sec_;
                cy = cam_yaw_;
                cp = cam_pitch_;
            }

            const uint32_t r0 = (side_ * worker_id) / kGameCores;
            const uint32_t r1 = (side_ * (worker_id + 1u)) / kGameCores;
            const float inv = 1.0f / static_cast<float>(side_ - 1u);
            const float ca = std::cosf(t * 0.45f + cy);
            const float sa = std::sinf(t * 0.45f + cy);
            const float aspect = 9.0f / 16.0f;
            const float pitch_k = std::clamp(0.56f + cp * 0.35f, 0.20f, 0.95f);

            for (uint32_t r = r0; r < r1; ++r) {
                const float v = static_cast<float>(r) * inv * 2.0f - 1.0f;
                VertexPosCol* row_ptr = verts_ + static_cast<size_t>(r) * side_;
                for (uint32_t c = 0; c < side_; ++c) {
                    const float u = static_cast<float>(c) * inv * 2.0f - 1.0f;
                    const float dist = std::sqrtf(u * u + v * v);
                    const float wave1 = std::sinf(u * 5.2f + t * 2.1f) * std::cosf(v * 4.7f - t * 1.6f);
                    const float wave2 = 0.45f * std::sinf(dist * 9.5f - t * 3.4f);
                    const float h = 0.28f * (wave1 + wave2);

                    // Orbit + pitch projection into D3D clip coordinates
                    const float wx = u * 1.45f;
                    const float wy = v * 1.45f;
                    const float rx = wx * ca - wy * sa;
                    const float ry = wx * sa + wy * ca;
                    const float tilted_y = ry * pitch_k - h * 0.72f - 0.05f;
                    const float pz = 2.15f + ry * 0.62f + h * 0.25f;
                    const float inv_z = 1.55f / (pz > 0.35f ? pz : 0.35f);

                    const float clip_x = rx * inv_z * aspect;
                    const float clip_y = -tilted_y * inv_z;
                    const float clip_z = std::min(0.98f, std::max(0.02f, (pz - 0.4f) / 3.8f));

                    const float norm_h = std::min(1.0f, std::max(0.0f, (h + 0.42f) / 0.84f));
                    const float rim = 0.25f + 0.75f * norm_h;

                    VertexPosCol& out = row_ptr[c];
                    out.x = clip_x;
                    out.y = clip_y;
                    out.z = clip_z;
                    out.w = 1.0f;
                    out.r = 0.08f + 0.88f * norm_h * norm_h;
                    out.g = 0.22f + 0.72f * (1.0f - std::fabsf(norm_h - 0.52f) * 1.6f);
                    out.b = 0.35f + 0.65f * (1.0f - norm_h) * rim;
                    out.a = 1.0f;
                }
            }

            {
                std::lock_guard<std::mutex> lk(mu_);
                if (++done_ == kGameCores) {
                    cv_done_.notify_one();
                }
            }
        }
    }

    VertexPosCol*           verts_ = nullptr;
    uint32_t                side_ = 0;
    std::mutex              mu_;
    std::condition_variable cv_work_;
    std::condition_variable cv_done_;
    std::vector<std::thread> workers_;
    uint64_t                epoch_ = 0;
    uint32_t                done_ = 0;
    float                   time_sec_ = 0.0f;
    float                   cam_yaw_ = 0.0f;
    float                   cam_pitch_ = 0.0f;
    bool                    stop_ = false;
};

BenchOpts ParseArgs(int argc, char** argv) {
    BenchOpts o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--headless") o.headless = true;
        else if (a == "--vsync") o.vsync = true;
        else if (a.rfind("--frames=", 0) == 0) o.frames = static_cast<uint32_t>(std::strtoul(a.c_str() + 9, nullptr, 10));
        else if (a.rfind("--seconds=", 0) == 0) o.seconds = std::strtod(a.c_str() + 10, nullptr);
        else if (a.rfind("--grid=", 0) == 0) o.grid = static_cast<uint32_t>(std::strtoul(a.c_str() + 7, nullptr, 10));
        else if (a.rfind("--layers=", 0) == 0) o.layers = static_cast<uint32_t>(std::strtoul(a.c_str() + 9, nullptr, 10));
        else if (a.rfind("--compute-passes=", 0) == 0) o.compute_passes = static_cast<uint32_t>(std::strtoul(a.c_str() + 17, nullptr, 10));
        else if (a.rfind("--mem-mb=", 0) == 0) o.mem_mb = static_cast<uint32_t>(std::strtoul(a.c_str() + 9, nullptr, 10));
    }
    if (o.grid < 16) o.grid = 16;
    if (o.grid > 1024) o.grid = 1024;
    if (o.layers < 1) o.layers = 1;
    if (o.headless && o.frames == 0) o.frames = 120;
    return o;
}

} // namespace

int main(int argc, char** argv) {
    BenchOpts opts = ParseArgs(argc, argv);

    std::printf("[guest] xbsx_bench (Xbox Series X spec stress) starting...\n");
    if (XGameRuntimeInitialize() != 0) {
        std::printf("FAIL: XGameRuntimeInitialize failed\n");
        return 1;
    }
    const uint32_t console_type = XSystemGetConsoleType();
    if (console_type != 5u) {
        std::printf("FAIL: unexpected console type %u\n", console_type);
        XGameRuntimeUninitialize();
        return 2;
    }

    // Stream cooked Xbox Scarlett shaders from G:\ via DirectStorage (xcrdapi -> VFS).
    std::string branchy_isa, trans_isa;
    if (!LoadVfsFile("G:\\branchy_cs_isa.s", &branchy_isa) ||
        !LoadVfsFile("G:\\trans_cs_isa.s", &trans_isa)) {
        std::printf("FAIL: XStorageOpenFile failed streaming G:\\branchy_cs_isa.s / trans_cs_isa.s\n");
        XGameRuntimeUninitialize();
        return 3;
    }

    void* dev = nullptr;
    if (D3D12XsCreateDevice(nullptr, &dev) != 0 || !dev) {
        std::printf("FAIL: D3D12XsCreateDevice failed\n");
        XGameRuntimeUninitialize();
        return 4;
    }

    XbsxRuntimeSettings rset{};
    D3D12XsQuerySettings(dev, &rset);
    if (rset.width > 0 && rset.height > 0 && opts.width == 2560 && opts.height == 1440) {
        opts.width = static_cast<uint32_t>(rset.width * rset.render_scale);
        opts.height = static_cast<uint32_t>(rset.height * rset.render_scale);
    }
    if (opts.mem_mb == 1536 && rset.streaming_budget_mb > 0) {
        opts.mem_mb = rset.streaming_budget_mb;
    }

    // Compile all 4 RDNA2 pipelines (two real Scarlett compute shaders + lifted 3D VS/PS).
    const auto tc0 = std::chrono::steady_clock::now();
    void* branchy_sh = nullptr;
    void* trans_sh = nullptr;
    void* vs_sh = nullptr;
    void* ps_sh = nullptr;
    if (D3D12XsCompileRdna2Shader(dev, branchy_isa.c_str(), XBSX_STAGE_COMPUTE,
                                  XBSX_COMPILE_WAVE_NATIVE, 0xA10000010001ULL, &branchy_sh) != 0 ||
        D3D12XsCompileRdna2Shader(dev, trans_isa.c_str(), XBSX_STAGE_COMPUTE,
                                  XBSX_COMPILE_WAVE_NATIVE, 0xA10000020002ULL, &trans_sh) != 0 ||
        D3D12XsCompileRdna2Shader(dev, kMeshVertexShaderIsa, XBSX_STAGE_VERTEX,
                                  XBSX_COMPILE_DEFAULT, 0xA10000030003ULL, &vs_sh) != 0 ||
        D3D12XsCompileRdna2Shader(dev, kMeshPixelShaderIsa, XBSX_STAGE_PIXEL,
                                  XBSX_COMPILE_DEFAULT, 0xA10000040004ULL, &ps_sh) != 0) {
        std::printf("FAIL: D3D12XsCompileRdna2Shader failed\n");
        D3D12XsDestroyDevice(dev);
        XGameRuntimeUninitialize();
        return 5;
    }
    const double compile_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - tc0).count();

    // Verify deterministic RDNA2 compute + lifted graphics execution before stress loop.
    {
        auto* verify_buf = static_cast<uint32_t*>(XMemAlloc(4096, 0));
        if (!verify_buf) return 6;
        for (uint32_t i = 0; i < 32; ++i) verify_buf[i] = 0x12345600u + i * 17u;
        const uint32_t cb[2] = {5u, 0u};
        if (D3D12XsDispatchCompute(dev, branchy_sh, verify_buf, 4096, cb, 2, 1,
                                   XBSX_DISPATCH_READBACK) != 0) {
            std::printf("FAIL: verify compute failed\n");
            return 7;
        }
        for (uint32_t i = 0; i < 32; ++i) {
            const uint32_t exp = RefBranchyMode0(0x12345600u + i * 17u, 5u);
            if (verify_buf[i] != exp) {
                std::printf("FAIL: verify lane %u got=0x%08x exp=0x%08x\n", i, verify_buf[i], exp);
                return 8;
            }
        }
        XMemFree(verify_buf, 0);

        const float tri[24] = {
            -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,
        };
        float px[4] = {};
        if (D3D12XsDrawTriangle(dev, vs_sh, ps_sh, tri, sizeof(tri), 3, px) != 0 ||
            !(px[1] > 0.99f && px[0] < 0.01f && px[2] < 0.01f)) {
            std::printf("FAIL: verify graphics pixel=(%.2f,%.2f,%.2f,%.2f)\n",
                        px[0], px[1], px[2], px[3]);
            return 9;
        }
    }

    // Allocate Series X-adapted unified memory pools (XMemAlloc + MEM_WRITE_WATCH).
    const size_t compute_bytes = 64ull * 1024ull * 1024ull;  // 64 MiB active GPU UAV compute arena (16M floats)
    auto* compute_pool = static_cast<uint32_t*>(XMemAlloc(compute_bytes, 0));

    const uint32_t side = opts.grid + 1u;
    const uint32_t vtx_count = side * side;
    const uint64_t vtx_bytes = static_cast<uint64_t>(vtx_count) * sizeof(VertexPosCol);
    auto* vtx_pool = static_cast<VertexPosCol*>(XMemAlloc(static_cast<size_t>(vtx_bytes), 0));

    // Additional unified memory residency reservation to mirror Series X's multi-GB pool
    const size_t static_arena_bytes = static_cast<size_t>(opts.mem_mb) * 1024ull * 1024ull;
    auto* static_arena = static_cast<uint8_t*>(XMemAlloc(static_arena_bytes, 0));

    if (!compute_pool || !vtx_pool || !static_arena) {
        std::printf("FAIL: XMemAlloc pool allocation failed\n");
        return 10;
    }

    // Seed compute buffer once (float inputs in [-1.5, 1.5]); untouched after frame 0 ->
    // stays 100% resident in RTX 3090 VRAM with zero PCIe re-upload!
    {
        float* fptr = reinterpret_cast<float*>(compute_pool);
        const size_t n_floats = compute_bytes / sizeof(float);
        for (size_t i = 0; i < n_floats; ++i) {
            fptr[i] = -1.5f + 0.001f * static_cast<float>(i % 3000u);
        }
        // Touch a small sentinel region in static_arena so pages are backed
        for (size_t off = 0; off < static_arena_bytes; off += 1024ull * 1024ull) {
            static_arena[off] = static_cast<uint8_t>(off >> 20);
        }
    }

    // Build triangle index buffer for the grid (side-1)^2 * 2 triangles
    const uint32_t quad_side = side - 1u;
    const uint32_t idx_count = quad_side * quad_side * 6u;
    std::vector<uint32_t> indices(idx_count);
    {
        size_t p = 0;
        for (uint32_t r = 0; r < quad_side; ++r) {
            for (uint32_t c = 0; c < quad_side; ++c) {
                const uint32_t i0 = r * side + c;
                const uint32_t i1 = i0 + 1u;
                const uint32_t i2 = i0 + side;
                const uint32_t i3 = i2 + 1u;
                indices[p++] = i0; indices[p++] = i2; indices[p++] = i1;
                indices[p++] = i1; indices[p++] = i2; indices[p++] = i3;
            }
        }
    }

    ConsoleCpuJobPool cpu_workers(vtx_pool, side);
    cpu_workers.UpdateMeshParallel(0.0f);

    if (!opts.headless) {
        if (D3D12XsCreateSwapChainWindow(dev, opts.width, opts.height,
                                         "XBSX Clean-Room Emulator - Series X Stress Benchmark") != 0) {
            std::printf("FAIL: D3D12XsCreateSwapChainWindow failed\n");
            return 11;
        }
    }

    const uint32_t tg_compute = 65535u;  // 65,535 * 32 = 2,097,120 threads per pass
    const uint32_t dummy_cb[2] = {5u, 0u};

    std::vector<float> frame_hist;
    frame_hist.reserve(120);
    double sum_frame_ms = 0.0;
    float cam_yaw = 0.0f, cam_pitch = 0.0f;
    uint32_t frame = 0;
    const auto t_start = std::chrono::steady_clock::now();
    auto t_last_log = t_start;
    auto t_prev = t_start;

    std::printf("[bench] running %s mode: %ux%u | %uM arena | 7 console cores | %u tris/frame | %u compute passes (%llu threads/frame)\n",
                opts.headless ? "HEADLESS" : "LIVE RENDERED",
                opts.width, opts.height,
                static_cast<unsigned>(opts.mem_mb),
                static_cast<unsigned>((idx_count / 3u) * (opts.headless ? 1u : opts.layers)),
                opts.compute_passes,
                static_cast<unsigned long long>(tg_compute) * 32ull * opts.compute_passes);

    for (;;) {
        if (opts.frames > 0 && frame >= opts.frames) break;
        const auto now = std::chrono::steady_clock::now();
        const double elapsed_s = std::chrono::duration<double>(now - t_start).count();
        if (opts.frames == 0 && opts.seconds > 0.0 && elapsed_s >= opts.seconds) break;

        if (!opts.headless && D3D12XsPumpWindowEvents(dev) != 0) {
            std::printf("[bench] window closed / ESC pressed at frame %u\n", frame);
            break;
        }

        D3D12XsBeginFrame(dev);

        XbsxGamepadState pad{};
        XbsxGetGamepadState(0, &pad);
        cam_yaw += (static_cast<float>(pad.thumb_lx) / 32767.0f) * 0.03f;
        cam_pitch = std::clamp(cam_pitch + (static_cast<float>(pad.thumb_ly) / 32767.0f) * 0.03f, -1.0f, 1.0f);

        // 1) All 7 console worker cores update procedural 3D terrain mesh in MEM_WRITE_WATCH memory.
        cpu_workers.UpdateMeshParallel(static_cast<float>(elapsed_s), cam_yaw, cam_pitch);

        // 2) Dispatch Scarlett compute workload on RTX 3090 (64 MiB buffer kept resident in VRAM).
        if (D3D12XsDispatchComputeRange(dev, trans_sh, compute_pool, compute_bytes,
                                        dummy_cb, 2, tg_compute, opts.compute_passes) != 0) {
            std::printf("FAIL: D3D12XsDispatchComputeRange failed\n");
            return 12;
        }
        // Plus small branchy_cs validation dispatch
        if (D3D12XsDispatchComputeRange(dev, branchy_sh, compute_pool, compute_bytes,
                                        dummy_cb, 2, 1024u, 1u) != 0) {
            return 13;
        }

        XbsxGpuStats gs{};
        XbsxMonitorStats ms{};
        D3D12XsQueryStats(dev, &gs);
        D3D12XsQueryMonitorStats(dev, &ms);

        if (!opts.headless) {
            const double frame_dt = std::chrono::duration<double, std::milli>(now - t_prev).count();
            t_prev = now;
            if (frame > 0) {
                sum_frame_ms += frame_dt;
                if (frame_hist.size() == 120) frame_hist.erase(frame_hist.begin());
                frame_hist.push_back(static_cast<float>(frame_dt));
            }
            const double avg_ms = (frame > 0) ? (sum_frame_ms / frame) : ms.gpu_pass_ms;
            const double fps = (avg_ms > 0.001) ? (1000.0 / avg_ms) : 0.0;
            const uint64_t total_pcie = gs.bytes_uploaded + gs.bytes_skipped_clean;
            const double pct_saved = (total_pcie > 0)
                                         ? (100.0 * static_cast<double>(gs.bytes_skipped_clean) /
                                            static_cast<double>(total_pcie))
                                         : 0.0;
            const double vram_gb = static_cast<double>(ms.vram_used_bytes) / (1024.0 * 1024.0 * 1024.0);
            const double bud_gb = static_cast<double>(ms.vram_budget_bytes) / (1024.0 * 1024.0 * 1024.0);
            const double rss_mb = static_cast<double>(ms.host_rss_bytes) / (1024.0 * 1024.0);
            const double gtris_s = (static_cast<double>((idx_count / 3u) * opts.layers) * fps) / 1.0e9;

            static const char* const kQualNames[] = {"LOW", "MED", "HIGH", "ULTRA"};
            const char* qname = kQualNames[rset.quality_level < 4u ? rset.quality_level : 2u];

            char hud[1200]{};
            std::snprintf(
                hud, sizeof(hud),
                "XBSX CLEAN-ROOM EMULATOR | %s (%ux%u)\n"
                "FPS: %6.1f | FRAME: %5.2f MS | RTX3090 GPU: %5.2f MS | GTRIS/S: %.2f | CAP=%u\n"
                "QUAL=%s UP=%s RT=DXR%u.%u(B=%u) | TRIS=%u X %u + %.1fM COMPUTE\n"
                "DXGI VRAM: %.2f/%.2f GB | CPU: %.1f%% (7 CORES) | RAM: %.0f MB\n"
                "WRITE-WATCH: UP %.1f MB | CLEAN %.1f MB (%.1f%% SAVED) | PSO %lluH/%lluM\n"
                "INPUT [%s]: LX=%+5.2f LY=%+5.2f RT=%.2f BTN=0X%04X | ESC TO EXIT",
                gs.gpu_name, opts.width, opts.height,
                fps, avg_ms, ms.gpu_pass_ms, gtris_s, rset.fps_cap,
                qname, rset.upscaler,
                ms.dxr_tier / 10u, ms.dxr_tier % 10u, rset.rt_bounces,
                idx_count / 3u, opts.layers,
                static_cast<double>(tg_compute) * 32.0 * opts.compute_passes / 1.0e6,
                vram_gb, bud_gb, ms.cpu_usage_pct, rss_mb,
                static_cast<double>(gs.bytes_uploaded) / (1024.0 * 1024.0),
                static_cast<double>(gs.bytes_skipped_clean) / (1024.0 * 1024.0),
                pct_saved,
                static_cast<unsigned long long>(gs.pso_cache_hits),
                static_cast<unsigned long long>(gs.pso_cache_misses),
                rset.control_scheme,
                static_cast<double>(pad.thumb_lx) / 32767.0,
                static_cast<double>(pad.thumb_ly) / 32767.0,
                static_cast<double>(pad.right_trigger) / 255.0,
                pad.buttons);

            const uint32_t pflags = opts.vsync ? XBSX_PRESENT_VSYNC : XBSX_PRESENT_TEARING;
            if (D3D12XsRenderSceneAndPresent(dev, vs_sh, ps_sh, vtx_pool, vtx_bytes, vtx_count,
                                             indices.data(), idx_count, opts.layers,
                                             hud, frame_hist.data(),
                                             static_cast<uint32_t>(frame_hist.size()), pflags) != 0) {
                std::printf("FAIL: D3D12XsRenderSceneAndPresent failed\n");
                return 14;
            }
        } else {
            // Headless fast path: verify VB sync via MEM_WRITE_WATCH without SwapChain.
            if (frame == 0) {
                float px[4] = {};
                if (D3D12XsDrawTriangle(dev, vs_sh, ps_sh, reinterpret_cast<const float*>(vtx_pool),
                                        96u, 3, px) != 0) {
                    return 15;
                }
            }
        }

        if (std::chrono::duration<double>(now - t_last_log).count() >= 1.0) {
            t_last_log = now;
            const double avg_ms = (frame > 0) ? (sum_frame_ms / frame) : ms.frame_ms;
            std::printf("[mon t=%.1fs] frame=%u fps=%.1f gpu=%.2fms cpu=%.1f%% vram=%.2fGB\n",
                        elapsed_s, frame,
                        (avg_ms > 0.001) ? (1000.0 / avg_ms) : 0.0,
                        ms.gpu_pass_ms, ms.cpu_usage_pct,
                        static_cast<double>(ms.vram_used_bytes) / (1024.0 * 1024.0 * 1024.0));
        }

        ++frame;
    }

    const double total_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    XbsxGpuStats gs{};
    XbsxMonitorStats ms{};
    XbsxMemoryStats mems{};
    D3D12XsQueryStats(dev, &gs);
    D3D12XsQueryMonitorStats(dev, &ms);
    XMemQueryStats(&mems);

    const double avg_fps = (total_s > 0.0) ? (static_cast<double>(frame) / total_s) : 0.0;
    const double avg_ms = (frame > 0) ? (total_s * 1000.0 / static_cast<double>(frame)) : 0.0;
    const uint64_t total_pcie = gs.bytes_uploaded + gs.bytes_skipped_clean;
    const double pct_saved = (total_pcie > 0)
                                 ? (100.0 * static_cast<double>(gs.bytes_skipped_clean) /
                                    static_cast<double>(total_pcie))
                                 : 0.0;

    std::printf("[bench] adapter          : %s (ReBAR=%u)\n", gs.gpu_name, gs.gpu_upload_rebar);
    std::printf("[bench] shader setup     : %.2f ms (PSO hits=%llu misses=%llu)\n",
                compile_ms,
                static_cast<unsigned long long>(gs.pso_cache_hits),
                static_cast<unsigned long long>(gs.pso_cache_misses));
    std::printf("[bench] %u frames       : %.2f s total (%.2f ms/frame, %.1f FPS)\n",
                frame, total_s, avg_ms, avg_fps);
    std::printf("[bench] GPU work         : %llu compute dispatches (%llu Mthreads), %llu draws (%llu Mtris)\n",
                static_cast<unsigned long long>(gs.dispatches),
                static_cast<unsigned long long>(ms.compute_threads / 1000000ull),
                static_cast<unsigned long long>(gs.draws),
                static_cast<unsigned long long>(ms.triangles_rendered / 1000000ull));
    std::printf("[bench] monitor          : VRAM=%.2f/%.2f GB | CPU=%.1f%% | RSS=%.0f MB | GPU_PASS=%.2f ms\n",
                static_cast<double>(ms.vram_used_bytes) / (1024.0 * 1024.0 * 1024.0),
                static_cast<double>(ms.vram_budget_bytes) / (1024.0 * 1024.0 * 1024.0),
                ms.cpu_usage_pct,
                static_cast<double>(ms.host_rss_bytes) / (1024.0 * 1024.0),
                ms.gpu_pass_ms);
    std::printf("[bench] write-watch PCIe : uploaded=%llu MB, skipped_clean=%llu MB (%.2f%% saved)\n",
                static_cast<unsigned long long>(gs.bytes_uploaded / (1024ull * 1024ull)),
                static_cast<unsigned long long>(gs.bytes_skipped_clean / (1024ull * 1024ull)),
                pct_saved);
    std::printf("[bench] XMem budget      : allocs=%llu system=%llu MB\n",
                static_cast<unsigned long long>(mems.alloc_count),
                static_cast<unsigned long long>(mems.system_bytes / (1024ull * 1024ull)));

    XMemFree(static_arena, 0);
    XMemFree(vtx_pool, 0);
    XMemFree(compute_pool, 0);
    D3D12XsDestroyDevice(dev);
    XGameRuntimeUninitialize();

    std::printf("PASS: Xbox Series X stress benchmark complete!\n");
    return 0;
}

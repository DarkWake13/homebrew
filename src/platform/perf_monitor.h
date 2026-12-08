// platform/perf_monitor.h — Built-in frame-time & bottleneck profiler writing
// <log_dir>/perf.jsonl (1 Hz telemetry + hitch spikes) and end-of-run percentile/
// bottleneck breakdown (CPU, GPU timestamps, WaitGPU, PCIe MEM_WRITE_WATCH, PSO
// compile, Present, VFS I/O, and stub-hit rate) into session.jsonl.
#pragma once

#include <cstdint>
#include <string>

namespace platform {

struct FramePerfSample {
    double   wall_frame_ms = 0.0;
    double   wait_gpu_ms = 0.0;
    double   pcie_sync_ms = 0.0;
    double   pso_ms = 0.0;
    double   gpu_exec_ms = 0.0;
    double   present_ms = 0.0;
    uint64_t dirty_bytes = 0;
    uint64_t skipped_bytes = 0;
    uint64_t triangles = 0;
    uint64_t compute_threads = 0;
    double   vram_used_gb = 0.0;
    double   cpu_pct = 0.0;
    uint64_t rss_mb = 0;
};

struct LivePerfSnapshot {
    bool     active = false;
    uint64_t total_frames = 0;
    double   fps = 0.0;
    double   low_1pct_fps = 0.0;
    double   frame_ms = 0.0;
    double   cpu_ms = 0.0;
    double   gpu_ms = 0.0;
    double   wait_ms = 0.0;
    double   pcie_ms = 0.0;
    double   pso_ms = 0.0;
    double   present_ms = 0.0;
    double   vram_used_gb = 0.0;
    double   cpu_pct = 0.0;
    uint64_t rss_mb = 0;
    uint64_t hitches = 0;
    uint64_t stub_hits = 0;
    uint32_t hist_count = 0;
    float    hist_ms[60]{};
    char     bottleneck[32]{"Idle"};
};

namespace perf {

void Init(const std::string& log_dir);
void Shutdown();

void RecordVfsReadBytes(uint64_t bytes);
void RecordStubHit();
void RecordPsoCompile(double ms);
void RecordPcieSync(double ms, uint64_t dirty_bytes, uint64_t skipped_bytes);
void RecordWaitGpu(double ms);

// Commit one completed frame's telemetry (emits hitches & 1 Hz JSONL windows).
void EndFrame(const FramePerfSample& sample);

// Thread-safe snapshot for live HUD / F9 monitor panel.
LivePerfSnapshot GetLiveSnapshot();

} // namespace perf
} // namespace platform

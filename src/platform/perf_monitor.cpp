// platform/perf_monitor.cpp — Frame-time & bottleneck profiler implementation.
#include "platform/perf_monitor.h"
#include "observability/trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace platform {
namespace perf {
namespace {

struct ProfilerState {
    std::mutex mu;
    bool active = false;
    std::string log_dir;
    std::ofstream sink;

    std::chrono::steady_clock::time_point start_tp{};
    std::chrono::steady_clock::time_point window_tp{};

    // Running window accumulators (flushed at 1 Hz)
    uint64_t win_frames = 0;
    double   win_wall_ms = 0.0;
    double   win_wait_ms = 0.0;
    double   win_pcie_ms = 0.0;
    double   win_pso_ms = 0.0;
    double   win_gpu_ms = 0.0;
    double   win_present_ms = 0.0;
    uint64_t win_dirty_b = 0;
    uint64_t win_skip_b = 0;
    uint64_t win_vfs_b = 0;
    uint64_t win_stubs = 0;
    uint64_t win_tris = 0;
    uint64_t win_comp_thr = 0;

    // Session totals & percentiles
    std::vector<double> all_frame_ms;
    double   tot_wall_ms = 0.0;
    double   tot_wait_ms = 0.0;
    double   tot_pcie_ms = 0.0;
    double   tot_pso_ms = 0.0;
    double   tot_gpu_ms = 0.0;
    double   tot_present_ms = 0.0;
    uint64_t tot_hitches = 0;
    uint64_t tot_stubs = 0;
    uint64_t tot_vfs_b = 0;

    // Live UI snapshot state
    LivePerfSnapshot live{};
    uint32_t hist_cursor = 0;
    double   last_p99_ms = 0.0;

    // Atomic per-frame increments from any thread
    std::atomic<uint64_t> cur_vfs_b{0};
    std::atomic<uint64_t> cur_stubs{0};
    std::atomic<uint64_t> cur_dirty_b{0};
    std::atomic<uint64_t> cur_skip_b{0};
    std::atomic<int64_t>  cur_pcie_us{0};
    std::atomic<int64_t>  cur_wait_us{0};
    std::atomic<int64_t>  cur_pso_us{0};
};

ProfilerState& S() {
    static ProfilerState st;
    return st;
}

const char* ClassifyBottleneck(double avg_wall, double avg_cpu, double avg_gpu,
                               double avg_wait, double avg_pcie, double avg_pso,
                               double avg_pres, uint64_t stubs_per_s) {
    if (stubs_per_s > 500) return "Stub-Spam";
    if (avg_pso > 2.0 && avg_pso >= avg_gpu * 0.4) return "PSO-Compile-Stall";
    if (avg_pcie > avg_gpu && avg_pcie > avg_cpu) return "PCIe-DirtySync";
    if (avg_pres > avg_gpu && avg_pres > avg_cpu && avg_pres > 1.0) return "Present/VSync";
    if (avg_wait > avg_cpu && avg_wait >= avg_gpu * 0.5) return "GPU-Backpressure";
    if (avg_gpu >= avg_cpu && avg_gpu > avg_wall * 0.35) return "GPU-Bound";
    return "CPU/Guest-Bound";
}

} // namespace

void Init(const std::string& log_dir) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.mu);
    st.log_dir = log_dir.empty() ? "xbsx-logs" : log_dir;
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(st.log_dir, ec);
    st.sink.close();
    st.sink.open((fs::path(st.log_dir) / "perf.jsonl").string(), std::ios::trunc);

    st.start_tp = std::chrono::steady_clock::now();
    st.window_tp = st.start_tp;
    st.win_frames = 0;
    st.win_wall_ms = st.win_wait_ms = st.win_pcie_ms = st.win_pso_ms = 0.0;
    st.win_gpu_ms = st.win_present_ms = 0.0;
    st.win_dirty_b = st.win_skip_b = st.win_vfs_b = st.win_stubs = 0;
    st.win_tris = st.win_comp_thr = 0;

    st.all_frame_ms.clear();
    st.all_frame_ms.reserve(8192);
    st.tot_wall_ms = st.tot_wait_ms = st.tot_pcie_ms = st.tot_pso_ms = 0.0;
    st.tot_gpu_ms = st.tot_present_ms = 0.0;
    st.tot_hitches = st.tot_stubs = st.tot_vfs_b = 0;

    st.cur_vfs_b.store(0); st.cur_stubs.store(0);
    st.cur_dirty_b.store(0); st.cur_skip_b.store(0);
    st.cur_pcie_us.store(0); st.cur_wait_us.store(0); st.cur_pso_us.store(0);
    st.live = LivePerfSnapshot{};
    st.live.active = true;
    st.hist_cursor = 0;
    st.last_p99_ms = 0.0;
    st.active = true;
}

void Shutdown() {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.mu);
    if (!st.active) return;

    const size_t n = st.all_frame_ms.size();
    if (n > 0) {
        std::vector<double> sorted = st.all_frame_ms;
        std::sort(sorted.begin(), sorted.end());
        auto pct = [&](double q) -> double {
            const size_t idx = std::min(n - 1, static_cast<size_t>(q * static_cast<double>(n - 1)));
            return sorted[idx];
        };
        const double inv_n = 1.0 / static_cast<double>(n);
        const double avg_wall = st.tot_wall_ms * inv_n;
        const double avg_wait = st.tot_wait_ms * inv_n;
        const double avg_pcie = st.tot_pcie_ms * inv_n;
        const double avg_pso  = st.tot_pso_ms  * inv_n;
        const double avg_gpu  = st.tot_gpu_ms  * inv_n;
        const double avg_pres = st.tot_present_ms * inv_n;
        const double avg_cpu  = std::max(0.0, avg_wall - avg_wait - avg_pcie - avg_pso - avg_pres);
        const double p50 = pct(0.50);
        const double p95 = pct(0.95);
        const double p99 = pct(0.99);
        const double avg_fps = avg_wall > 0.001 ? 1000.0 / avg_wall : 0.0;
        const double low1_fps = p99 > 0.001 ? 1000.0 / p99 : 0.0;
        const char* top = ClassifyBottleneck(avg_wall, avg_cpu, avg_gpu, avg_wait,
                                             avg_pcie, avg_pso, avg_pres, 0);

        char summary[512]{};
        std::snprintf(
            summary, sizeof(summary),
            "{\"summary\":true,\"frames\":%zu,\"avg_fps\":%.1f,\"low_1pct_fps\":%.1f,"
            "\"p50_ms\":%.2f,\"p95_ms\":%.2f,\"p99_ms\":%.2f,\"hitches\":%llu,"
            "\"avg_cpu_ms\":%.2f,\"avg_gpu_ms\":%.2f,\"avg_wait_ms\":%.2f,"
            "\"avg_pcie_ms\":%.2f,\"avg_pso_ms\":%.2f,\"avg_present_ms\":%.2f,"
            "\"vfs_read_mb\":%.2f,\"stub_hits\":%llu,\"primary_bottleneck\":\"%s\"}",
            n, avg_fps, low1_fps, p50, p95, p99,
            static_cast<unsigned long long>(st.tot_hitches),
            avg_cpu, avg_gpu, avg_wait, avg_pcie, avg_pso, avg_pres,
            static_cast<double>(st.tot_vfs_b) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(st.tot_stubs), top);
        if (st.sink.is_open()) st.sink << summary << '\n';

        OBS_INFO("perf",
                 "summary: frames=%zu avg=%.1ffps 1%%low=%.1ffps (p50=%.2f p95=%.2f p99=%.2fms hitches=%llu) "
                 "breakdown[cpu=%.2f gpu=%.2f wait=%.2f pcie=%.2f pso=%.2f pres=%.2f] -> %s",
                 n, avg_fps, low1_fps, p50, p95, p99,
                 static_cast<unsigned long long>(st.tot_hitches),
                 avg_cpu, avg_gpu, avg_wait, avg_pcie, avg_pso, avg_pres, top);
    }

    if (st.sink.is_open()) st.sink.close();
    st.active = false;
}

void RecordVfsReadBytes(uint64_t bytes) {
    S().cur_vfs_b.fetch_add(bytes, std::memory_order_relaxed);
}

void RecordStubHit() {
    S().cur_stubs.fetch_add(1, std::memory_order_relaxed);
}

void RecordPsoCompile(double ms) {
    S().cur_pso_us.fetch_add(static_cast<int64_t>(ms * 1000.0), std::memory_order_relaxed);
}

void RecordPcieSync(double ms, uint64_t dirty_bytes, uint64_t skipped_bytes) {
    auto& st = S();
    st.cur_pcie_us.fetch_add(static_cast<int64_t>(ms * 1000.0), std::memory_order_relaxed);
    st.cur_dirty_b.fetch_add(dirty_bytes, std::memory_order_relaxed);
    st.cur_skip_b.fetch_add(skipped_bytes, std::memory_order_relaxed);
}

void RecordWaitGpu(double ms) {
    S().cur_wait_us.fetch_add(static_cast<int64_t>(ms * 1000.0), std::memory_order_relaxed);
}

void EndFrame(const FramePerfSample& sample) {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.mu);
    if (!st.active) return;

    const double wait_ms = sample.wait_gpu_ms +
                           static_cast<double>(st.cur_wait_us.exchange(0, std::memory_order_relaxed)) / 1000.0;
    const double pcie_ms = sample.pcie_sync_ms +
                           static_cast<double>(st.cur_pcie_us.exchange(0, std::memory_order_relaxed)) / 1000.0;
    const double pso_ms  = sample.pso_ms +
                           static_cast<double>(st.cur_pso_us.exchange(0, std::memory_order_relaxed)) / 1000.0;
    const uint64_t dirty_b = sample.dirty_bytes + st.cur_dirty_b.exchange(0, std::memory_order_relaxed);
    const uint64_t skip_b  = sample.skipped_bytes + st.cur_skip_b.exchange(0, std::memory_order_relaxed);
    const uint64_t vfs_b   = st.cur_vfs_b.exchange(0, std::memory_order_relaxed);
    const uint64_t stubs   = st.cur_stubs.exchange(0, std::memory_order_relaxed);

    const double wall = sample.wall_frame_ms;
    st.all_frame_ms.push_back(wall);
    st.tot_wall_ms += wall;
    st.tot_wait_ms += wait_ms;
    st.tot_pcie_ms += pcie_ms;
    st.tot_pso_ms += pso_ms;
    st.tot_gpu_ms += sample.gpu_exec_ms;
    st.tot_present_ms += sample.present_ms;
    st.tot_stubs += stubs;
    st.tot_vfs_b += vfs_b;

    st.win_frames++;
    st.win_wall_ms += wall;
    st.win_wait_ms += wait_ms;
    st.win_pcie_ms += pcie_ms;
    st.win_pso_ms += pso_ms;
    st.win_gpu_ms += sample.gpu_exec_ms;
    st.win_present_ms += sample.present_ms;
    st.win_dirty_b += dirty_b;
    st.win_skip_b += skip_b;
    st.win_vfs_b += vfs_b;
    st.win_stubs += stubs;
    st.win_tris += sample.triangles;
    st.win_comp_thr += sample.compute_threads;

    const double cpu_ms = std::max(0.0, wall - wait_ms - pcie_ms - pso_ms - sample.present_ms);
    if (st.all_frame_ms.size() > 8 && wall > 33.3) {
        ++st.tot_hitches;
        const char* cause = ClassifyBottleneck(wall, cpu_ms, sample.gpu_exec_ms,
                                               wait_ms, pcie_ms, pso_ms, sample.present_ms, stubs);
        OBS_WARN("perf",
                 "HITCH frame=%zu wall=%.2fms [cpu=%.2f gpu=%.2f wait=%.2f pcie=%.2f pso=%.2f pres=%.2f vfs=%lluKB stubs=%llu] (%s)",
                 st.all_frame_ms.size(), wall, cpu_ms, sample.gpu_exec_ms,
                 wait_ms, pcie_ms, pso_ms, sample.present_ms,
                 static_cast<unsigned long long>(vfs_b / 1024ull),
                 static_cast<unsigned long long>(stubs), cause);
    }

    // Update live ring buffer & smoothed HUD snapshot
    st.live.active = true;
    st.live.total_frames = st.all_frame_ms.size();
    st.live.hist_ms[st.hist_cursor % 60u] = static_cast<float>(wall);
    st.hist_cursor++;
    if (st.live.hist_count < 60u) st.live.hist_count++;
    const double alpha = 0.15;
    st.live.frame_ms = (st.live.total_frames <= 1) ? wall : (st.live.frame_ms * (1.0 - alpha) + wall * alpha);
    st.live.fps = st.live.frame_ms > 0.001 ? 1000.0 / st.live.frame_ms : 0.0;
    st.live.cpu_ms = cpu_ms;
    st.live.gpu_ms = sample.gpu_exec_ms;
    st.live.wait_ms = wait_ms;
    st.live.pcie_ms = pcie_ms;
    st.live.pso_ms = pso_ms;
    st.live.present_ms = sample.present_ms;
    st.live.vram_used_gb = sample.vram_used_gb;
    st.live.cpu_pct = sample.cpu_pct;
    st.live.rss_mb = sample.rss_mb;
    st.live.hitches = st.tot_hitches;
    st.live.stub_hits = st.tot_stubs;
    const char* live_cause = ClassifyBottleneck(wall, cpu_ms, sample.gpu_exec_ms,
                                                wait_ms, pcie_ms, pso_ms, sample.present_ms, stubs);
    std::snprintf(st.live.bottleneck, sizeof(st.live.bottleneck), "%s", live_cause);
    if ((st.live.total_frames % 30u) == 0u || st.live.low_1pct_fps <= 0.01) {
        const size_t tail = std::min<size_t>(st.all_frame_ms.size(), 180u);
        if (tail > 0) {
            std::vector<double> sub(st.all_frame_ms.end() - static_cast<ptrdiff_t>(tail),
                                    st.all_frame_ms.end());
            std::sort(sub.begin(), sub.end());
            const double p99w = sub[std::min(tail - 1, static_cast<size_t>(0.99 * static_cast<double>(tail - 1)))];
            st.live.low_1pct_fps = (p99w > 0.001) ? (1000.0 / p99w) : 0.0;
        }
    }

    const auto now = std::chrono::steady_clock::now();
    const double win_dt_s = std::chrono::duration<double>(now - st.window_tp).count();
    if (win_dt_s >= 1.0 && st.win_frames > 0) {
        const double t_s = std::chrono::duration<double>(now - st.start_tp).count();
        const double inv = 1.0 / static_cast<double>(st.win_frames);
        const double awall = st.win_wall_ms * inv;
        const double await = st.win_wait_ms * inv;
        const double apcie = st.win_pcie_ms * inv;
        const double apso  = st.win_pso_ms  * inv;
        const double agpu  = st.win_gpu_ms  * inv;
        const double apres = st.win_present_ms * inv;
        const double acpu  = std::max(0.0, awall - await - apcie - apso - apres);
        const double fps   = awall > 0.001 ? 1000.0 / awall : 0.0;
        const uint64_t stubs_s = static_cast<uint64_t>(static_cast<double>(st.win_stubs) / win_dt_s);
        const char* cause = ClassifyBottleneck(awall, acpu, agpu, await, apcie, apso, apres, stubs_s);

        if (st.sink.is_open()) {
            char line[512]{};
            std::snprintf(
                line, sizeof(line),
                "{\"t\":%.2f,\"frames\":%zu,\"fps\":%.1f,\"frame_ms\":%.2f,"
                "\"cpu_ms\":%.2f,\"gpu_ms\":%.2f,\"wait_ms\":%.2f,\"pcie_ms\":%.2f,"
                "\"pso_ms\":%.2f,\"present_ms\":%.2f,\"dirty_mb\":%.1f,\"skip_mb\":%.1f,"
                "\"vfs_kb\":%llu,\"stubs\":%llu,\"vram_gb\":%.2f,\"cpu_pct\":%.1f,"
                "\"rss_mb\":%llu,\"bottleneck\":\"%s\"}",
                t_s, st.all_frame_ms.size(), fps, awall, acpu, agpu, await, apcie, apso, apres,
                static_cast<double>(st.win_dirty_b) / (1024.0 * 1024.0),
                static_cast<double>(st.win_skip_b) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(st.win_vfs_b / 1024ull),
                static_cast<unsigned long long>(st.win_stubs),
                sample.vram_used_gb, sample.cpu_pct,
                static_cast<unsigned long long>(sample.rss_mb), cause);
            st.sink << line << '\n';
            st.sink.flush();
        }
        OBS_INFO("perf",
                 "t=%.1fs fps=%.1f (%.2fms) [cpu=%.2f gpu=%.2f wait=%.2f pcie=%.2f pso=%.2f] vram=%.2fGB host_cpu=%.1f%% (%s)",
                 t_s, fps, awall, acpu, agpu, await, apcie, apso,
                 sample.vram_used_gb, sample.cpu_pct, cause);

        st.window_tp = now;
        st.win_frames = 0;
        st.win_wall_ms = st.win_wait_ms = st.win_pcie_ms = st.win_pso_ms = 0.0;
        st.win_gpu_ms = st.win_present_ms = 0.0;
        st.win_dirty_b = st.win_skip_b = st.win_vfs_b = st.win_stubs = 0;
        st.win_tris = st.win_comp_thr = 0;
    }
}

LivePerfSnapshot GetLiveSnapshot() {
    auto& st = S();
    std::lock_guard<std::mutex> lk(st.mu);
    LivePerfSnapshot out = st.live;
    if (st.live.hist_count == 60u) {
        const uint32_t start = st.hist_cursor % 60u;
        for (uint32_t i = 0; i < 60u; ++i) {
            out.hist_ms[i] = st.live.hist_ms[(start + i) % 60u];
        }
    }
    return out;
}

} // namespace perf
} // namespace platform

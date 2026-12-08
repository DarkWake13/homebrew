// graphics/pipeline_manager.h — pipeline creation with stall mitigation.
// Shader-compile stalls are the #1 problem (see ../../research/06-reference-implementations.md).
// Models the full mitigation: disk-backed DXIL cache, background worker pool with
// giant-compile serialization, stand-in returns for graphics, blocking waits for
// compute, and per-frame stall budgets.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gfx {

using PipelineHandle = uint64_t;  // 0 == invalid

enum class PipelineKind { Graphics, Compute };

enum class BindResult {
    Ready,    // the real pipeline is built and bound
    StandIn,  // a stand-in was bound (graphics only) — draw may still be skipped
    Skip,     // per-frame stall budget exhausted — caller skips this draw
    Waited,   // blocked until the real pipeline was ready (compute path)
};

// Tunables. Defaults mirror the sibling's observed values (doc 06 §3).
struct PipelineConfig {
    uint32_t bind_backstop_ms      = 3000;  // max wait for one bind
    uint32_t frame_stall_budget_ms = 1000;  // total per-frame wait before skipping
    uint32_t present_wait_cap_ms   = 50;    // max wait inside a presented frame
    uint32_t giant_compile_ms      = 5000;  // >= this is a "giant": serialize it
    uint32_t worker_threads        = 0;     // 0 => derive from host core topology
};

struct PipelineStats {
    uint64_t requests = 0;
    uint64_t cache_hits = 0;
    uint64_t cache_misses = 0;
    uint64_t compiles_done = 0;
    uint64_t compile_failures = 0;
    uint64_t standins_issued = 0;
    uint64_t skips = 0;
    double   total_compile_ms = 0.0;
};

using CompileCallback = std::function<bool(std::vector<uint8_t>* out_dxil, std::string* err)>;

class PipelineManager {
public:
    virtual ~PipelineManager() = default;

    // Request a pipeline by its content hash (the dedup/cache key — split per title).
    virtual PipelineHandle Request(uint64_t pso_hash, PipelineKind kind) = 0;
    virtual PipelineHandle RequestAsync(uint64_t pso_hash, PipelineKind kind, CompileCallback fn) {
        (void)fn;
        return Request(pso_hash, kind);
    }

    // Bind for draw/dispatch under the deadline policy:
    //  - Graphics: Ready / StandIn / Skip once per-frame stall budget is spent.
    //  - Compute: Waited until ready (or Skip on failure/timeout).
    virtual BindResult Bind(PipelineHandle h) = 0;

    // Call once per Present(): resets the per-frame stall budget and advances obs::g_frame.
    virtual void BeginFrame() = 0;

    virtual bool GetDxil(PipelineHandle h, std::vector<uint8_t>* out_dxil) const {
        (void)h; (void)out_dxil;
        return false;
    }
    virtual PipelineStats Stats() const { return {}; }
};

// Construct a real multi-threaded, disk-cached pipeline manager storing `.dxil`
// artifacts under `cache_dir` (empty => in-memory only).
std::unique_ptr<PipelineManager> CreatePipelineManager(const PipelineConfig& cfg,
                                                       const std::string& cache_dir);

// Warm-up compiles can run in worker processes / threads so warm cache hits are
// already populated on disk for the next run.
void RunShaderWarmUp(const PipelineConfig& cfg);

} // namespace gfx

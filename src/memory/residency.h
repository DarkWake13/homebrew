// memory/residency.h — model the console's unified memory on a split-memory PC.
// Console: one GDDR6 pool shared by CPU and GPU. PC: VRAM + system RAM across
// PCIe. Supports real MEM_WRITE_WATCH dirty-page tracking (4 KiB pages coalesced
// into contiguous DMA ranges), canonical console GPUVA mapping, and budget accounting.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace memory {

// Where a block physically lives on the host.
enum class Pool {
    Vram,          // device-local (DEFAULT VRAM — canonical GPU residency)
    GpuUpload,     // ReBAR CPU-writable VRAM (when GPUUploadHeapSupported == true)
    SystemShared,  // host DDR5 shadow with MEM_WRITE_WATCH dirty-page tracking
    SystemCached,  // host-only (staging, CPU-side scratch)
};

enum class Residency { Resident, Evicted };

using AllocId = uint64_t;
constexpr AllocId kInvalidAlloc = 0;

struct AllocDesc {
    uint64_t    size = 0;
    uint32_t    alignment = 256;
    bool        gpu_visible = true;   // console: always; PC: picks the pool
    bool        cpu_writable = false; // upload / write-watched shared backing
    const char* tag = nullptr;        // for tracing / metrics
    bool        cpu_readable = false; // requires cached DDR5 shadow (avoid WC BAR reads)
    void*       requested_va = nullptr;
};

struct Budget {
    uint64_t vram_total = 0;
    uint64_t vram_used = 0;
    uint64_t system_used = 0;
};

struct DirtyRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// Advertise whether the active adapter supports ReBAR GPU_UPLOAD heaps.
void SetGpuUploadSupported(bool supported);
bool IsGpuUploadSupported();

// Place an allocation per access pattern/budget and commit real write-watched
// backing when CPU-accessible (`cpu_writable || cpu_readable`).
AllocId   Allocate(const AllocDesc& desc);
void      Free(AllocId id);
Pool      PoolOf(AllocId id);
Residency ResidencyOf(AllocId id);
bool      MakeResident(AllocId id);
Budget    QueryBudget();

// Direct CPU backing pointer (null for pure-GPU DEFAULT VRAM allocations), size,
// and synthetic console GPUVA assigned to this block.
void*    CpuPtr(AllocId id);
uint64_t AllocSize(AllocId id);
uint64_t GpuVa(AllocId id);

// Look up the allocation containing a CPU pointer or synthetic GPUVA.
bool FindByCpuPtr(const void* ptr, AllocId* out_id, uint64_t* out_offset = nullptr);
bool FindByGpuVa(uint64_t gpu_va, AllocId* out_id, uint64_t* out_offset = nullptr);

// Query coalesced dirty byte ranges written by the CPU since the last flush (via
// Win32 MEM_WRITE_WATCH / GetWriteWatch). If write-watch is unavailable, returns the
// whole allocation range once. `reset` clears the hardware dirty bits.
std::vector<DirtyRange> FlushDirtyRanges(AllocId id, bool reset = true);

} // namespace memory

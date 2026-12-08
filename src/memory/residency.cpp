// memory/residency.cpp — see residency.h.
// Backs CPU-visible allocations with real Win32 MEM_COMMIT | MEM_WRITE_WATCH
// memory, tracks coalesced 4 KiB dirty-page spans via GetWriteWatch, and maintains
// VRAM / System RAM accounting + address lookup tables.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "memory/residency.h"
#include "observability/trace.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace memory {
namespace {

constexpr uint64_t kVramTotal = 24ull * 1024 * 1024 * 1024;
constexpr uint64_t kPageSize  = 4096ull;
constexpr uint64_t kGpuVaBase = 0x000100000000ull;

struct AllocRecord {
    AllocId   id = kInvalidAlloc;
    AllocDesc desc;
    Pool      pool = Pool::Vram;
    Residency res = Residency::Resident;
    void*     cpu_ptr = nullptr;
    bool      write_watch = false;
    bool      force_full_dirty = false;
    uint64_t  aligned_size = 0;
    uint64_t  vram_charged = 0;
    uint64_t  sys_charged = 0;
    uint64_t  gpu_va = 0;
};

std::mutex g_mu;
std::atomic<AllocId>  g_next{1};
std::atomic<uint64_t> g_vram_used{0};
std::atomic<uint64_t> g_sys_used{0};
std::atomic<bool>     g_gpu_upload_ok{false};
uint64_t g_next_gpu_va = kGpuVaBase;
std::unordered_map<AllocId, AllocRecord> g_allocs;

uint64_t AlignUp(uint64_t v, uint64_t a) {
    if (a <= 1) return v;
    return (v + a - 1) & ~(a - 1);
}

} // namespace

void SetGpuUploadSupported(bool supported) {
    g_gpu_upload_ok.store(supported, std::memory_order_relaxed);
}

bool IsGpuUploadSupported() {
    return g_gpu_upload_ok.load(std::memory_order_relaxed);
}

AllocId Allocate(const AllocDesc& desc) {
    const AllocId id = g_next.fetch_add(1, std::memory_order_relaxed);
    const uint64_t sz = std::max<uint64_t>(desc.size, 1);

    AllocRecord rec;
    rec.id = id;
    rec.desc = desc;

    const bool need_cpu = desc.cpu_writable || desc.cpu_readable;
    if (!desc.gpu_visible) {
        rec.pool = Pool::SystemCached;
        rec.aligned_size = AlignUp(sz, std::max<uint64_t>(desc.alignment, kPageSize));
        rec.sys_charged = desc.size;
    } else if (need_cpu && desc.cpu_writable && !desc.cpu_readable &&
               g_gpu_upload_ok.load(std::memory_order_relaxed)) {
        // ReBAR fast path: write-combined VRAM directly (still keep host backing if requested).
        rec.pool = Pool::GpuUpload;
        rec.aligned_size = AlignUp(sz, std::max<uint64_t>(desc.alignment, kPageSize));
        rec.vram_charged = desc.size;
    } else if (need_cpu) {
        // Split-memory coherent path: cached DDR5 with OS write-watch + paired VRAM copy.
        rec.pool = Pool::SystemShared;
        rec.aligned_size = AlignUp(sz, kPageSize);
        rec.sys_charged = rec.aligned_size;
        rec.vram_charged = desc.size;
    } else {
        rec.pool = Pool::Vram;
        rec.aligned_size = AlignUp(sz, std::max<uint64_t>(desc.alignment, 256));
        rec.vram_charged = desc.size;
    }

#if defined(_WIN32)
    if (need_cpu || !desc.gpu_visible) {
        const DWORD flags = MEM_RESERVE | MEM_COMMIT |
                            (desc.cpu_writable ? MEM_WRITE_WATCH : 0u);
        void* p = ::VirtualAlloc(desc.requested_va, static_cast<SIZE_T>(rec.aligned_size),
                                 flags, PAGE_READWRITE);
        if (!p && desc.requested_va != nullptr) {
            p = ::VirtualAlloc(nullptr, static_cast<SIZE_T>(rec.aligned_size),
                               flags, PAGE_READWRITE);
        }
        if (!p) {
            // Retry without MEM_WRITE_WATCH if unsupported on custom requested memory.
            p = ::VirtualAlloc(nullptr, static_cast<SIZE_T>(rec.aligned_size),
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            rec.write_watch = false;
            rec.force_full_dirty = (p != nullptr);
        } else {
            rec.write_watch = desc.cpu_writable;
            rec.force_full_dirty = !rec.write_watch;
        }
        rec.cpu_ptr = p;
        if (!p) {
            OBS_ERROR("mem", "VirtualAlloc failed for #%llu size=%llu",
                      (unsigned long long)id, (unsigned long long)rec.aligned_size);
            return kInvalidAlloc;
        }
    }
#endif

    {
        std::lock_guard<std::mutex> lk(g_mu);
        rec.gpu_va = g_next_gpu_va;
        g_next_gpu_va += AlignUp(rec.aligned_size, 65536ull);
        g_allocs.emplace(id, rec);
    }
    if (rec.vram_charged) g_vram_used.fetch_add(rec.vram_charged, std::memory_order_relaxed);
    if (rec.sys_charged)  g_sys_used.fetch_add(rec.sys_charged, std::memory_order_relaxed);

    OBS_INFO("mem", "alloc #%llu size=%llu align=%u pool=%d cpu=%p gpuVA=0x%llx tag=%s",
             (unsigned long long)id, (unsigned long long)desc.size, desc.alignment,
             static_cast<int>(rec.pool), rec.cpu_ptr, (unsigned long long)rec.gpu_va,
             desc.tag ? desc.tag : "(none)");
    return id;
}

void Free(AllocId id) {
    if (id == kInvalidAlloc) return;
    AllocRecord rec;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_allocs.find(id);
        if (it == g_allocs.end()) return;
        rec = it->second;
        g_allocs.erase(it);
    }
#if defined(_WIN32)
    if (rec.cpu_ptr) {
        ::VirtualFree(rec.cpu_ptr, 0, MEM_RELEASE);
    }
#endif
    if (rec.vram_charged) g_vram_used.fetch_sub(rec.vram_charged, std::memory_order_relaxed);
    if (rec.sys_charged)  g_sys_used.fetch_sub(rec.sys_charged, std::memory_order_relaxed);
    OBS_INFO("mem", "free #%llu (%s)", (unsigned long long)id,
             rec.desc.tag ? rec.desc.tag : "(none)");
}

Pool PoolOf(AllocId id) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_allocs.find(id);
    return it == g_allocs.end() ? Pool::Vram : it->second.pool;
}

Residency ResidencyOf(AllocId id) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_allocs.find(id);
    return it == g_allocs.end() ? Residency::Resident : it->second.res;
}

bool MakeResident(AllocId id) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_allocs.find(id);
    if (it == g_allocs.end()) return false;
    it->second.res = Residency::Resident;
    return true;
}

Budget QueryBudget() {
    Budget b;
    b.vram_total  = kVramTotal;
    b.vram_used   = g_vram_used.load(std::memory_order_relaxed);
    b.system_used = g_sys_used.load(std::memory_order_relaxed);
    return b;
}

void* CpuPtr(AllocId id) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_allocs.find(id);
    return it == g_allocs.end() ? nullptr : it->second.cpu_ptr;
}

uint64_t AllocSize(AllocId id) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_allocs.find(id);
    return it == g_allocs.end() ? 0 : it->second.desc.size;
}

uint64_t GpuVa(AllocId id) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_allocs.find(id);
    return it == g_allocs.end() ? 0 : it->second.gpu_va;
}

bool FindByCpuPtr(const void* ptr, AllocId* out_id, uint64_t* out_offset) {
    if (!ptr) return false;
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& kv : g_allocs) {
        if (!kv.second.cpu_ptr) continue;
        const auto base = reinterpret_cast<uintptr_t>(kv.second.cpu_ptr);
        if (addr >= base && addr < base + kv.second.aligned_size) {
            if (out_id) *out_id = kv.first;
            if (out_offset) *out_offset = static_cast<uint64_t>(addr - base);
            return true;
        }
    }
    return false;
}

bool FindByGpuVa(uint64_t gpu_va, AllocId* out_id, uint64_t* out_offset) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& kv : g_allocs) {
        const uint64_t base = kv.second.gpu_va;
        if (gpu_va >= base && gpu_va < base + kv.second.aligned_size) {
            if (out_id) *out_id = kv.first;
            if (out_offset) *out_offset = gpu_va - base;
            return true;
        }
    }
    return false;
}

std::vector<DirtyRange> FlushDirtyRanges(AllocId id, bool reset) {
    std::vector<DirtyRange> ranges;
    void* base = nullptr;
    uint64_t aligned_size = 0;
    uint64_t logical_size = 0;
    bool ww = false;
    bool force_full = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_allocs.find(id);
        if (it == g_allocs.end() || !it->second.cpu_ptr || it->second.desc.size == 0) {
            return ranges;
        }
        base = it->second.cpu_ptr;
        aligned_size = it->second.aligned_size;
        logical_size = it->second.desc.size;
        ww = it->second.write_watch;
        force_full = it->second.force_full_dirty;
        if (reset && force_full) it->second.force_full_dirty = false;
    }

#if defined(_WIN32)
    if (ww) {
        const ULONG max_pages = static_cast<ULONG>((aligned_size + kPageSize - 1) / kPageSize);
        std::vector<void*> dirty_pages(max_pages);
        ULONG_PTR count = max_pages;
        DWORD gran = 0;
        const DWORD flags = reset ? WRITE_WATCH_FLAG_RESET : 0u;
        if (::GetWriteWatch(flags, base, static_cast<SIZE_T>(aligned_size),
                            dirty_pages.data(), &count, &gran) == 0) {
            const uint64_t page_bytes = (gran > 0) ? gran : kPageSize;
            const auto base_u = reinterpret_cast<uintptr_t>(base);
            std::vector<uint64_t> offs;
            offs.reserve(static_cast<size_t>(count));
            for (ULONG_PTR i = 0; i < count; ++i) {
                const auto p = reinterpret_cast<uintptr_t>(dirty_pages[static_cast<size_t>(i)]);
                if (p >= base_u && p < base_u + logical_size) {
                    offs.push_back(static_cast<uint64_t>(p - base_u));
                }
            }
            std::sort(offs.begin(), offs.end());
            for (uint64_t off : offs) {
                const uint64_t span = std::min(page_bytes, logical_size - off);
                if (!ranges.empty() && ranges.back().offset + ranges.back().size == off) {
                    ranges.back().size += span;
                } else {
                    ranges.push_back({off, span});
                }
            }
            return ranges;
        }
    }
#endif
    if (force_full && logical_size > 0) {
        ranges.push_back({0, logical_size});
    }
    return ranges;
}

} // namespace memory

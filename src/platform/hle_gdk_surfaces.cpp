// platform/hle_gdk_surfaces.cpp — Extended clean-room console HLE surfaces:
//   - xgameruntime: real threaded XTaskQueue, XAsyncBlock engine, XUser offline profile,
//                   VFS-backed XGameSave containers/blobs, XPackage, XSystem
//   - xcrdapi     : DStorageGetFactory clean-room COM factory over VFS + memory
//   - xaudio2_9   : native Windows XAudio2_9 forwarding (XAudio2Create)
//   - bink2w64    : safe video playback stubs
//   - kernelx     : 7-core console affinity virtualization + XMem auxiliary hooks
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>
#include <d3d12.h>

#include "platform/hle_registry.h"
#include "platform/tiny_inflate.h"
#include "observability/trace.h"
#include "vfs/vfs.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace platform {
namespace {

// ============================================================================
// XTaskQueue & XAsyncBlock Engine
// ============================================================================

struct QueuedWorkItem {
    void (CALLBACK* cb)(void* context, bool canceled) = nullptr;
    void*    ctx = nullptr;
    uint32_t port = 0;  // 0 = work, 1 = completion
};

struct XTaskQueueObj {
    std::atomic<uint32_t>   refs{1};
    uint32_t                work_mode = 0;
    uint32_t                comp_mode = 0;
    std::mutex              mu;
    std::condition_variable cv;
    std::queue<QueuedWorkItem> auto_q;
    std::queue<QueuedWorkItem> manual_work_q;
    std::queue<QueuedWorkItem> manual_comp_q;
    bool                    terminated = false;
    std::thread             worker;

    XTaskQueueObj(uint32_t wm, uint32_t cm) : work_mode(wm), comp_mode(cm) {
        if (wm != 2 || cm != 2) {
            worker = std::thread([this]() { WorkerLoop(); });
        }
    }

    ~XTaskQueueObj() {
        {
            std::lock_guard<std::mutex> lk(mu);
            terminated = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }

    void WorkerLoop() {
        for (;;) {
            QueuedWorkItem item{};
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&]() { return terminated || !auto_q.empty(); });
                if (terminated && auto_q.empty()) return;
                item = auto_q.front();
                auto_q.pop();
            }
            if (item.cb) item.cb(item.ctx, false);
        }
    }
};

struct XAsyncBlockRaw {
    void*  queue;
    void*  context;
    void   (CALLBACK* callback)(XAsyncBlockRaw* async);
    uint8_t reserved[sizeof(void*) * 4];
};

struct AsyncRecord {
    HRESULT                 status = E_PENDING;
    size_t                  result_size = 0;
    std::vector<uint8_t>    payload;
    std::mutex              mu;
    std::condition_variable cv;
};

std::mutex g_async_mu;
std::unordered_map<XAsyncBlockRaw*, std::shared_ptr<AsyncRecord>> g_async_map;

std::shared_ptr<AsyncRecord> TrackAsync(XAsyncBlockRaw* ab) {
    auto rec = std::make_shared<AsyncRecord>();
    std::lock_guard<std::mutex> lk(g_async_mu);
    g_async_map[ab] = rec;
    return rec;
}

void CompleteAsync(XAsyncBlockRaw* ab, const std::shared_ptr<AsyncRecord>& rec,
                   HRESULT hr, std::vector<uint8_t> data = {}) {
    {
        std::lock_guard<std::mutex> lk(rec->mu);
        rec->status = hr;
        rec->result_size = data.size();
        rec->payload = std::move(data);
    }
    rec->cv.notify_all();
    if (ab && ab->callback) {
        ab->callback(ab);
    }
}

HRESULT WINAPI Hle_XTaskQueueCreate(uint32_t work_mode, uint32_t comp_mode, void** out_queue) {
    if (!out_queue) return E_POINTER;
    *out_queue = new XTaskQueueObj(work_mode, comp_mode);
    return S_OK;
}

HRESULT WINAPI Hle_XTaskQueueDuplicateHandle(void* queue, void** out_queue) {
    if (!queue || !out_queue) return E_INVALIDARG;
    auto* q = static_cast<XTaskQueueObj*>(queue);
    q->refs.fetch_add(1, std::memory_order_relaxed);
    *out_queue = q;
    return S_OK;
}

void WINAPI Hle_XTaskQueueCloseHandle(void* queue) {
    if (!queue) return;
    auto* q = static_cast<XTaskQueueObj*>(queue);
    if (q->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete q;
    }
}

HRESULT WINAPI Hle_XTaskQueueSubmitCallback(void* queue, uint32_t port, void* ctx,
                                            void (CALLBACK* cb)(void*, bool)) {
    if (!queue || !cb) return E_INVALIDARG;
    auto* q = static_cast<XTaskQueueObj*>(queue);
    std::lock_guard<std::mutex> lk(q->mu);
    if (q->terminated) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const uint32_t mode = (port == 0) ? q->work_mode : q->comp_mode;
    if (mode == 2) {  // Manual dispatch
        if (port == 0) q->manual_work_q.push({cb, ctx, port});
        else           q->manual_comp_q.push({cb, ctx, port});
    } else {
        q->auto_q.push({cb, ctx, port});
        q->cv.notify_one();
    }
    return S_OK;
}

HRESULT WINAPI Hle_XTaskQueueSubmitDelayedCallback(void* queue, uint32_t port,
                                                   uint32_t delay_ms, void* ctx,
                                                   void (CALLBACK* cb)(void*, bool)) {
    if (!queue || !cb) return E_INVALIDARG;
    if (delay_ms == 0) return Hle_XTaskQueueSubmitCallback(queue, port, ctx, cb);
    std::thread([queue, port, delay_ms, ctx, cb]() {
        ::Sleep(delay_ms);
        Hle_XTaskQueueSubmitCallback(queue, port, ctx, cb);
    }).detach();
    return S_OK;
}

BOOL WINAPI Hle_XTaskQueueDispatch(void* queue, uint32_t port, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (!queue) return FALSE;
    auto* q = static_cast<XTaskQueueObj*>(queue);
    bool ran_any = false;
    for (;;) {
        QueuedWorkItem item{};
        {
            std::lock_guard<std::mutex> lk(q->mu);
            auto& mq = (port == 0) ? q->manual_work_q : q->manual_comp_q;
            if (mq.empty()) break;
            item = mq.front();
            mq.pop();
        }
        if (item.cb) item.cb(item.ctx, false);
        ran_any = true;
    }
    return ran_any ? TRUE : FALSE;
}

HRESULT WINAPI Hle_XAsyncGetStatus(XAsyncBlockRaw* async, BOOL wait) {
    if (!async) return E_INVALIDARG;
    std::shared_ptr<AsyncRecord> rec;
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        auto it = g_async_map.find(async);
        if (it == g_async_map.end()) return S_OK;
        rec = it->second;
    }
    std::unique_lock<std::mutex> lk(rec->mu);
    if (wait && rec->status == E_PENDING) {
        rec->cv.wait(lk, [&]() { return rec->status != E_PENDING; });
    }
    return rec->status;
}

HRESULT WINAPI Hle_XAsyncGetResultSize(XAsyncBlockRaw* async, size_t* out_size) {
    if (!async || !out_size) return E_INVALIDARG;
    std::shared_ptr<AsyncRecord> rec;
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        auto it = g_async_map.find(async);
        if (it == g_async_map.end()) {
            *out_size = 0;
            return E_HANDLE;
        }
        rec = it->second;
    }
    std::lock_guard<std::mutex> lk(rec->mu);
    *out_size = rec->result_size;
    return S_OK;
}

void WINAPI Hle_XAsyncCancel(XAsyncBlockRaw* async) {
    if (!async) return;
    std::shared_ptr<AsyncRecord> rec;
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        auto it = g_async_map.find(async);
        if (it != g_async_map.end()) rec = it->second;
    }
    if (rec) CompleteAsync(async, rec, E_ABORT);
}

// ============================================================================
// XUser & XSystem & XPackage (Offline clean-room title identity)
// ============================================================================

struct XUserHandleObj {
    uint64_t    xuid = 0x0009000000000001ULL;
    std::string gamertag = "Player1";
};

HRESULT WINAPI Hle_XUserAddAsync(uint32_t options, XAsyncBlockRaw* async) {
    (void)options;
    if (!async) return E_INVALIDARG;
    auto rec = TrackAsync(async);
    auto* user = new XUserHandleObj{};
    std::vector<uint8_t> bytes(sizeof(void*));
    std::memcpy(bytes.data(), &user, sizeof(void*));
    CompleteAsync(async, rec, S_OK, std::move(bytes));
    return S_OK;
}

HRESULT WINAPI Hle_XUserAddResult(XAsyncBlockRaw* async, void** out_user) {
    if (!async || !out_user) return E_INVALIDARG;
    std::shared_ptr<AsyncRecord> rec;
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        auto it = g_async_map.find(async);
        if (it == g_async_map.end()) return E_HANDLE;
        rec = it->second;
    }
    std::lock_guard<std::mutex> lk(rec->mu);
    if (FAILED(rec->status)) return rec->status;
    if (rec->payload.size() < sizeof(void*)) return E_FAIL;
    std::memcpy(out_user, rec->payload.data(), sizeof(void*));
    return S_OK;
}

HRESULT WINAPI Hle_XUserGetId(void* user, uint64_t* out_id) {
    if (!out_id) return E_POINTER;
    auto* u = static_cast<XUserHandleObj*>(user);
    *out_id = u ? u->xuid : 0x0009000000000001ULL;
    return S_OK;
}

HRESULT WINAPI Hle_XUserGetGamertag(void* user, uint32_t component, size_t buf_sz,
                                    char* buf, size_t* used_sz) {
    (void)component;
    auto* u = static_cast<XUserHandleObj*>(user);
    const std::string tag = u ? u->gamertag : "Player1";
    const size_t need = tag.size() + 1;
    if (used_sz) *used_sz = need;
    if (!buf || buf_sz < need) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(buf, tag.c_str(), need);
    return S_OK;
}

HRESULT WINAPI Hle_XUserGetState(void* user, uint32_t* out_state) {
    (void)user;
    if (!out_state) return E_POINTER;
    *out_state = 0;  // SignedIn
    return S_OK;
}

void WINAPI Hle_XUserCloseHandle(void* user) {
    delete static_cast<XUserHandleObj*>(user);
}

uint32_t WINAPI Hle_XSystemGetDeviceType() {
    return 2u;  // XboxSeriesX clean-room device type
}

BOOL WINAPI Hle_XSystemIsHandleValid(void* handle) {
    return (handle != nullptr && handle != INVALID_HANDLE_VALUE) ? TRUE : FALSE;
}

HRESULT WINAPI Hle_XPackageGetCurrentProcessPackageIdentifier(size_t buf_sz, char* buf) {
    static constexpr const char kPkgId[] = "XBSX.CleanRoom.Title_1.0.0.0_x64__cleanroom";
    if (!buf || buf_sz < sizeof(kPkgId)) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(buf, kPkgId, sizeof(kPkgId));
    return S_OK;
}

// ============================================================================
// XGameSave (VFS / host-folder save container & blob storage)
// ============================================================================

struct XGameSaveProviderObj {
    std::string root_dir;
};

struct XGameSaveContainerObj {
    std::string dir;
};

struct XGameSaveUpdateObj {
    XGameSaveContainerObj* container = nullptr;
    std::unordered_map<std::string, std::vector<uint8_t>> writes;
};

std::string ResolveSaveRoot() {
    std::string host;
    if (vfs::Resolve("S:\\saves", &host)) return host;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p = fs::current_path(ec) / "xbsx-saves";
    fs::create_directories(p, ec);
    return p.string();
}

HRESULT WINAPI Hle_XGameSaveInitializeProviderAsync(void* user, const char* scid,
                                                     BOOL sync_on_demand, XAsyncBlockRaw* async) {
    (void)user; (void)scid; (void)sync_on_demand;
    if (!async) return E_INVALIDARG;
    auto rec = TrackAsync(async);
    auto* prov = new XGameSaveProviderObj{ResolveSaveRoot()};
    std::vector<uint8_t> bytes(sizeof(void*));
    std::memcpy(bytes.data(), &prov, sizeof(void*));
    CompleteAsync(async, rec, S_OK, std::move(bytes));
    return S_OK;
}

HRESULT WINAPI Hle_XGameSaveInitializeProviderResult(XAsyncBlockRaw* async, void** out_prov) {
    return Hle_XUserAddResult(async, out_prov);
}

void WINAPI Hle_XGameSaveCloseProvider(void* prov) {
    delete static_cast<XGameSaveProviderObj*>(prov);
}

HRESULT WINAPI Hle_XGameSaveCreateContainer(void* prov, const char* name, void** out_cont) {
    auto* p = static_cast<XGameSaveProviderObj*>(prov);
    if (!p || !name || !out_cont) return E_INVALIDARG;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::path(p->root_dir) / name;
    fs::create_directories(dir, ec);
    *out_cont = new XGameSaveContainerObj{dir.string()};
    return S_OK;
}

void WINAPI Hle_XGameSaveCloseContainer(void* cont) {
    delete static_cast<XGameSaveContainerObj*>(cont);
}

HRESULT WINAPI Hle_XGameSaveCreateUpdate(void* cont, const char* display_name, void** out_upd) {
    (void)display_name;
    auto* c = static_cast<XGameSaveContainerObj*>(cont);
    if (!c || !out_upd) return E_INVALIDARG;
    *out_upd = new XGameSaveUpdateObj{c, {}};
    return S_OK;
}

HRESULT WINAPI Hle_XGameSaveSubmitBlobWrite(void* upd, const char* blob_name,
                                            const uint8_t* data, size_t size) {
    auto* u = static_cast<XGameSaveUpdateObj*>(upd);
    if (!u || !blob_name) return E_INVALIDARG;
    std::vector<uint8_t> copy;
    if (data && size > 0) copy.assign(data, data + size);
    u->writes[blob_name] = std::move(copy);
    return S_OK;
}

HRESULT WINAPI Hle_XGameSaveSubmitUpdate(void* upd) {
    auto* u = static_cast<XGameSaveUpdateObj*>(upd);
    if (!u || !u->container) return E_INVALIDARG;
    namespace fs = std::filesystem;
    for (const auto& kv : u->writes) {
        const fs::path p = fs::path(u->container->dir) / (kv.first + ".bin");
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        if (!kv.second.empty()) {
            f.write(reinterpret_cast<const char*>(kv.second.data()),
                    static_cast<std::streamsize>(kv.second.size()));
        }
    }
    return S_OK;
}

void WINAPI Hle_XGameSaveCloseUpdate(void* upd) {
    delete static_cast<XGameSaveUpdateObj*>(upd);
}

HRESULT WINAPI Hle_XGameSaveReadBlobDataSync(void* cont, const char* blob_name,
                                              size_t buf_size, uint8_t* out_buf,
                                              size_t* out_read) {
    auto* c = static_cast<XGameSaveContainerObj*>(cont);
    if (!c || !blob_name || !out_buf) return E_INVALIDARG;
    namespace fs = std::filesystem;
    const fs::path p = fs::path(c->dir) / (std::string(blob_name) + ".bin");
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    const size_t sz = static_cast<size_t>(f.tellg());
    if (out_read) *out_read = sz;
    if (sz > buf_size) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(out_buf), static_cast<std::streamsize>(sz));
    return S_OK;
}

// ============================================================================
// Audio (xaudio2_9) & Video (bink2w64) & DirectStorage (xcrdapi) & KernelX CPU
// ============================================================================

using PfnXAudio2Create = HRESULT (WINAPI*)(void**, UINT32, UINT32);
HMODULE g_host_xa2 = nullptr;

HRESULT WINAPI Hle_XAudio2Create(void** ppXAudio2, UINT32 flags, UINT32 proc) {
    if (!g_host_xa2) g_host_xa2 = ::LoadLibraryW(L"XAudio2_9.dll");
    if (g_host_xa2) {
        auto fn = reinterpret_cast<PfnXAudio2Create>(::GetProcAddress(g_host_xa2, "XAudio2Create"));
        if (fn) {
            const HRESULT hr = fn(ppXAudio2, flags, proc);
            OBS_INFO("audio", "XAudio2Create forwarded to host XAudio2_9.dll -> hr=0x%08lx",
                     static_cast<unsigned long>(hr));
            return hr;
        }
    }
    if (ppXAudio2) *ppXAudio2 = nullptr;
    return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
}

struct BinkDummy { uint32_t magic = 0x42494E4Bu; };
void* WINAPI Hle_BinkOpen(const char* name, uint32_t flags) {
    (void)flags;
    OBS_INFO("bink", "BinkOpen(%s) -> skipped cleanly", name ? name : "<null>");
    return new BinkDummy{};
}
void WINAPI Hle_BinkClose(void* b) { delete static_cast<BinkDummy*>(b); }
int32_t WINAPI Hle_BinkWait(void*) { return 0; }
int32_t WINAPI Hle_BinkDoFrame(void*) { return 0; }
void WINAPI Hle_BinkNextFrame(void*) {}
int32_t WINAPI Hle_BinkCopyToBuffer(void*, void*, int32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
void* WINAPI Hle_BinkSetSoundSystem(void*, void*) { return nullptr; }

// Virtualize 7-core Xbox Series CPU masks onto host 16C/32T topology cleanly.
DWORD_PTR WINAPI Hle_SetThreadAffinityMask(HANDLE hThread, DWORD_PTR dwThreadAffinityMask) {
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    if (!::GetProcessAffinityMask(::GetCurrentProcess(), &proc_mask, &sys_mask) || proc_mask == 0) {
        return ::SetThreadAffinityMask(hThread, dwThreadAffinityMask);
    }
    DWORD_PTR clipped = dwThreadAffinityMask & proc_mask;
    if (clipped == 0) clipped = proc_mask;
    return ::SetThreadAffinityMask(hThread, clipped);
}

DWORD WINAPI Hle_SetThreadIdealProcessor(HANDLE hThread, DWORD dwIdealProcessor) {
    SYSTEM_INFO si{};
    ::GetNativeSystemInfo(&si);
    const DWORD cpus = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1u;
    return ::SetThreadIdealProcessor(hThread, dwIdealProcessor % cpus);
}

BOOL WINAPI Hle_XMemPrecommitTitleMemory(const void*, size_t) { return TRUE; }
void WINAPI Hle_XMemSetAllocationHooks(void*, void*) {}

// Minimal clean-room IDStorageFactoryX COM shim on xcrdapi.dll
struct XbsxDsFile : public IUnknown {
    std::atomic<ULONG> refs{1};
    vfs::Handle        h = vfs::kInvalid;
    uint64_t           size = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs;
        if (r == 0) { if (h != vfs::kInvalid) vfs::Close(h); delete this; }
        return r;
    }
    virtual void STDMETHODCALLTYPE Close() {
        if (h != vfs::kInvalid) { vfs::Close(h); h = vfs::kInvalid; }
    }
    virtual HRESULT STDMETHODCALLTYPE GetFileInformation(void* info) {
        if (info) std::memset(info, 0, 64);
        return S_OK;
    }
};

struct XbsxDsStatusArray : public IUnknown {
    std::atomic<ULONG> refs{1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs;
        if (r == 0) delete this;
        return r;
    }
    virtual BOOL STDMETHODCALLTYPE IsComplete(uint32_t index) {
        (void)index;
        return TRUE;
    }
    virtual HRESULT STDMETHODCALLTYPE GetHResult(uint32_t index) {
        (void)index;
        return S_OK;
    }
};

// --- DirectStorage request servicing (the emulator's own job: transport the bytes the guest
// asks for from the opened .rpf file into the request's destination). Xbox DSTORAGE_REQUEST
// layout (dstorage_xs.h / GDK 261000):
//   @0  DSTORAGE_REQUEST_OPTIONS Options (u64 bitfield)
//   @8  union { void* Destination; struct{ PULONG_PTR DestinationPageArray; UINT16 DestinationPageOffset; } }
//   @24 UINT32 DestinationSize
//   @32 union { struct{ IDStorageFileX* File; UINT64 FileOffset; }; void* Source; ... }
//   @48 UINT32 SourceSize   @52 UINT32 IntermediateSize   @56 UINT64 CancellationTag   @64 const char* Name
// Options bits: ZlibDecompress:1, BcpackMode:4, SwizzleMode:16, DestinationIsPhysicalPages:1,
//               SourceType:1 (0=FILE,1=MEMORY), SourceIsPhysicalPages:1.
static std::atomic<uint64_t> g_ds_reads{0};
static std::atomic<uint64_t> g_ds_unhandled{0};

struct DsReqDecoded {
    uint64_t    opts    = 0;
    void*       dest    = nullptr;
    uint32_t    dstSize = 0;
    XbsxDsFile* file    = nullptr;
    uint64_t    fileOff = 0;
    uint32_t    srcSize = 0;
    uint64_t    raw[10] = {};
    bool        ok      = false;
};
static DsReqDecoded DecodeDsRequest(const void* req) {
    DsReqDecoded r{};
    if (!req || reinterpret_cast<uintptr_t>(req) < 0x10000ull) return r;
    __try {
        const uint8_t* p = static_cast<const uint8_t*>(req);
        for (int i = 0; i < 10; ++i) r.raw[i] = *reinterpret_cast<const uint64_t*>(p + i * 8);
        r.opts    = *reinterpret_cast<const uint64_t*>(p + 0);
        r.dest    = *reinterpret_cast<void* const*>(p + 8);
        r.dstSize = *reinterpret_cast<const uint32_t*>(p + 24);
        r.file    = *reinterpret_cast<XbsxDsFile* const*>(p + 32);
        r.fileOff = *reinterpret_cast<const uint64_t*>(p + 40);
        r.srcSize = *reinterpret_cast<const uint32_t*>(p + 48);
        r.ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { r.ok = false; }
    return r;
}
static size_t DsReadInto(vfs::Handle h, uint64_t off, void* dst, size_t n) {
    size_t got = 0;
    __try { got = vfs::ReadAt(h, off, dst, n); }
    __except (EXCEPTION_EXECUTE_HANDLER) { got = 0; }
    return got;
}
// Inflate `src` into guest memory `dest` under SEH (dest is guest-owned). No non-POD locals here.
static int DsInflateGuarded(void* dest, unsigned long dstCap, const uint8_t* src,
                            unsigned long srcLen, unsigned long* produced) {
    int rc = -99; unsigned long dl = dstCap;
    __try { rc = tinf::zlib_uncompress(dest, &dl, src, srcLen); }
    __except (EXCEPTION_EXECUTE_HANDLER) { rc = -98; dl = 0; }
    *produced = dl;
    return rc;
}
// Read `srcSize` zlib-compressed bytes from the file and inflate them into the destination.
static int DsZlibInto(vfs::Handle h, uint64_t off, uint32_t srcSize, void* dest, uint32_t dstSize,
                      unsigned long* produced) {
    *produced = 0;
    if (!dest || !srcSize || !dstSize) return -30;
    std::vector<uint8_t> staging(srcSize);
    const size_t got = DsReadInto(h, off, staging.data(), srcSize);
    if (got == 0) return -31;
    return DsInflateGuarded(dest, dstSize, staging.data(), static_cast<unsigned long>(got), produced);
}

// IDStorageQueueX1 / X2 shim. Vtable order must match dstorage_xs.h exactly
// (GDK 261000): EnqueueRequest, EnqueueStatus, EnqueueSignal, Submit,
// CancelRequestsWithTag, Close, GetErrorEvent, RetrieveErrorRecord, Query,
// EnqueueSetEvent (X1), Query1 (X2).
struct XbsxDsQueue : public IUnknown {
    std::atomic<ULONG> refs{1};
    uint16_t    capacity = 0x80;
    int8_t      priority = 0;
    uint64_t    options  = 0;
    const char* name     = nullptr;
    HANDLE      errorEvent = nullptr;

    void InitFromDesc1(uint64_t descPtr) {
        if (descPtr < 0x10000ull) return;
        __try {
            const uint8_t* d = reinterpret_cast<const uint8_t*>(descPtr);
            const uint16_t cap = *reinterpret_cast<const uint16_t*>(d + 8);
            if (cap >= 0x80 && cap <= 0x2000) capacity = cap;
            priority = *reinterpret_cast<const int8_t*>(d + 10);
            name     = *reinterpret_cast<const char* const*>(d + 16);
            options  = *reinterpret_cast<const uint64_t*>(d + 24);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    void WriteInfo(void* out) {
        if (!out) return;
        __try {
            std::memset(out, 0, 48);
            uint8_t* o = reinterpret_cast<uint8_t*>(out);
            *reinterpret_cast<uint16_t*>(o + 8)     = capacity;          // echo DESC1 back
            *reinterpret_cast<int8_t*>(o + 10)      = priority;
            *reinterpret_cast<const char**>(o + 16) = name;
            *reinterpret_cast<uint64_t*>(o + 24)    = options;
            *reinterpret_cast<uint16_t*>(o + 32)    = static_cast<uint16_t>(capacity - 1); // EmptySlotCount (empty)
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs;
        if (r == 0) { if (errorEvent) ::CloseHandle(errorEvent); delete this; }
        return r;
    }
    // slot 3: service the request synchronously — read the file range into the destination.
    virtual void STDMETHODCALLTYPE EnqueueRequest(const void* req) {
        static std::atomic<uint32_t> cnt{0};
        const uint32_t n = cnt.fetch_add(1);
        const DsReqDecoded r = DecodeDsRequest(req);
        if (!r.ok) {
            if (n < 8) OBS_WARN("vfs", "IDStorageQueue::EnqueueRequest(req=%p) undecodable", req);
            return;
        }
        const bool     zlib    = (r.opts & 0x1ull) != 0;
        const uint32_t bcpack  = static_cast<uint32_t>((r.opts >> 1) & 0xFull);
        const uint32_t swizzle = static_cast<uint32_t>((r.opts >> 5) & 0xFFFFull);
        const bool     dstPhys = ((r.opts >> 21) & 0x1ull) != 0;
        const uint32_t srcType = static_cast<uint32_t>((r.opts >> 22) & 0x1ull);
        const bool     srcPhys = ((r.opts >> 23) & 0x1ull) != 0;
        const bool fileMem = (srcType == 0) && r.file && (r.file->h != vfs::kInvalid) && r.dest &&
                             !dstPhys && !srcPhys;
        size_t got = 0; int zrc = 0; bool filled = false;
        if (fileMem && !zlib && bcpack == 0 && swizzle == 0) {
            // Uncompressed, plain-memory destination: copy the file range straight in.
            got = DsReadInto(r.file->h, r.fileOff, r.dest, r.dstSize ? r.dstSize : r.srcSize);
            filled = true;
        } else if (fileMem && zlib && bcpack == 0 && swizzle == 0) {
            // RFC1950 zlib: read compressed bytes, inflate into the destination.
            unsigned long produced = 0;
            zrc = DsZlibInto(r.file->h, r.fileOff, r.srcSize, r.dest, r.dstSize, &produced);
            got = produced; filled = (zrc == 0);
        }
        if (filled) g_ds_reads.fetch_add(1); else g_ds_unhandled.fetch_add(1);
        if (n < 16) {
            OBS_INFO("vfs",
                     "DS EnqueueRequest #%u src=%s file=%p off=0x%llx srcSz=%u dstSz=%u dest=%p "
                     "zlib=%d bcp=%u swz=%u dphys=%d -> %s read=%zu zrc=%d",
                     n, srcType == 0 ? "FILE" : "MEM", static_cast<void*>(r.file),
                     static_cast<unsigned long long>(r.fileOff), r.srcSize, r.dstSize, r.dest,
                     zlib ? 1 : 0, bcpack, swizzle, dstPhys ? 1 : 0, filled ? "FILLED" : "UNHANDLED", got, zrc);
            if (n == 0)
                OBS_INFO("vfs", "  DS req raw qwords: %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx",
                         (unsigned long long)r.raw[0], (unsigned long long)r.raw[1],
                         (unsigned long long)r.raw[2], (unsigned long long)r.raw[3],
                         (unsigned long long)r.raw[4], (unsigned long long)r.raw[5],
                         (unsigned long long)r.raw[6], (unsigned long long)r.raw[7],
                         (unsigned long long)r.raw[8], (unsigned long long)r.raw[9]);
        }
    }
    // slot 4
    virtual void STDMETHODCALLTYPE EnqueueStatus(void* statusArray, uint32_t index) {
        (void)statusArray; (void)index;
    }
    // slot 5
    virtual void STDMETHODCALLTYPE EnqueueSignal(ID3D12Fence* fence, uint64_t val) {
        if (fence) fence->Signal(val);
    }
    // slot 6
    virtual void STDMETHODCALLTYPE Submit() {
        static std::atomic<uint32_t> cnt{0};
        if (cnt.fetch_add(1) < 8) OBS_INFO("vfs", "IDStorageQueue::Submit()");
    }
    // slot 7
    virtual void STDMETHODCALLTYPE CancelRequestsWithTag(uint64_t, uint64_t) {}
    // slot 8
    virtual void STDMETHODCALLTYPE Close() {}
    // slot 9
    virtual HANDLE STDMETHODCALLTYPE GetErrorEvent() {
        if (!errorEvent) errorEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        return errorEvent; // never signaled: we don't surface errors
    }
    // slot 10
    virtual void STDMETHODCALLTYPE RetrieveErrorRecord(void* out) {
        if (out) std::memset(out, 0, 64); // no error
    }
    // slot 11
    virtual void STDMETHODCALLTYPE Query(void* out) { WriteInfo(out); }
    // slot 12 (X1)
    virtual void STDMETHODCALLTYPE EnqueueSetEvent(HANDLE ev) {
        if (ev) ::SetEvent(ev);
    }
    // slot 13 (X2)
    virtual void STDMETHODCALLTYPE Query1(void* out) { WriteInfo(out); }
};

struct XbsxDsFactory : public IUnknown {
    std::atomic<ULONG> refs{1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs;
        if (r == 0) delete this;
        return r;
    }
    virtual HRESULT STDMETHODCALLTYPE CreateQueue(const void*, REFIID, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = new XbsxDsQueue{};
        OBS_INFO("vfs", "IDStorageFactory::CreateQueue -> S_OK");
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE OpenFile(const wchar_t* path, REFIID, void** ppv) {
        if (!path || !ppv) return E_INVALIDARG;
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
        std::string u8(static_cast<size_t>(n > 1 ? n - 1 : 0), '\0');
        if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, path, -1, u8.data(), n, nullptr, nullptr);
        const vfs::Handle h = vfs::Open(u8, vfs::OpenMode::Read);
        if (h == vfs::kInvalid) {
            OBS_WARN("vfs", "IDStorageFactory::OpenFile('%s') failed", u8.c_str());
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        auto* f = new XbsxDsFile{};
        f->h = h;
        f->size = vfs::Size(h);
        *ppv = f;
        OBS_INFO("vfs", "IDStorageFactory::OpenFile('%s', size=%llu) -> S_OK",
                 u8.c_str(), static_cast<unsigned long long>(f->size));
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE CreateStatusArray(uint32_t, const char*, REFIID, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = new XbsxDsStatusArray{};
        OBS_INFO("vfs", "IDStorageFactory::CreateStatusArray -> S_OK");
        return S_OK;
    }
    // slot 6 = SetCpuAffinity(UINT64)  (was mislabeled SetDebugFlags)
    virtual HRESULT STDMETHODCALLTYPE SetCpuAffinity(uint64_t affinity) {
        OBS_INFO("vfs", "IDStorageFactory::SetCpuAffinity(0x%llx) -> S_OK",
                 static_cast<unsigned long long>(affinity));
        return S_OK;
    }
    // slot 7 = SetDebugFlags(UINT32)
    virtual HRESULT STDMETHODCALLTYPE SetDebugFlags(uint32_t f) {
        OBS_INFO("vfs", "IDStorageFactory::SetDebugFlags(0x%x) -> S_OK", f);
        return S_OK;
    }
    // slot 8 = SetStagingBufferSize
    virtual HRESULT STDMETHODCALLTYPE SetStagingBufferSize(uint32_t sz) {
        OBS_INFO("vfs", "IDStorageFactory::SetStagingBufferSize(0x%x) -> S_OK", sz);
        return S_OK;
    }
    // slot 9 = GetStats (FactoryX1) — writes a DSTORAGE_FACTORY_STATS out-param
    virtual HRESULT STDMETHODCALLTYPE GetStats(void* out) {
        if (out) std::memset(out, 0, 32);
        return S_OK;
    }
    // slot 10 = CreateQueue1(const DSTORAGE_QUEUE_DESC1*, REFIID, void** ppv) (FactoryX2)
    virtual HRESULT STDMETHODCALLTYPE CreateQueue1(const void* desc, REFIID, void** ppv) {
        if (!ppv) return E_POINTER;
        auto* q = new XbsxDsQueue{};
        q->InitFromDesc1(reinterpret_cast<uint64_t>(desc));
        *ppv = q;
        static std::atomic<uint32_t> cnt{0};
        if (cnt.fetch_add(1) < 20)
            OBS_INFO("vfs", "IDStorageFactory::CreateQueue1(cap=0x%x prio=%d opts=0x%llx) -> queue=%p",
                     q->capacity, static_cast<int>(q->priority),
                     static_cast<unsigned long long>(q->options), static_cast<void*>(q));
        return S_OK;
    }
    // slot 11 = (no such slot in GDK 261000; newer runtime if called)
    virtual HRESULT STDMETHODCALLTYPE Slot11(uint64_t a0, uint64_t a1, uint64_t a2) {
        (void)a1; (void)a2;
        OBS_WARN("vfs", "IDStorageFactory::Slot11(0x%llx) -> S_OK (unknown, newer than GDK 261000)",
                 static_cast<unsigned long long>(a0));
        return S_OK;
    }
};

HRESULT WINAPI Hle_DStorageGetFactory(REFIID riid, void** ppv) {
    (void)riid;
    if (!ppv) return E_POINTER;
    *ppv = new XbsxDsFactory{};
    return S_OK;
}

// ============================================================================
// xg_xs.dll / acphal.dll / xapu.dll / chad.dll — Clean-room console audio/tex
// ============================================================================

struct XbsxPadCom {
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = this;
        AddRef();
        return S_OK;
    }
    virtual ULONG STDMETHODCALLTYPE AddRef() { return ++ref_; }
    virtual ULONG STDMETHODCALLTYPE Release() {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    virtual uint64_t STDMETHODCALLTYPE S03() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S04() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S05() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S06() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S07() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S08() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S09() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S10() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S11() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S12() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S13() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S14() { return 0; }
    virtual uint64_t STDMETHODCALLTYPE S15() { return 0; }
    virtual ~XbsxPadCom() = default;
    std::atomic<ULONG> ref_{1};
};

std::mutex g_apu_mu;
std::unordered_map<void*, uint64_t> g_apu_allocs;

HRESULT WINAPI Hle_XGCreateTextureComputer(const void* desc, void** out_comp) {
    (void)desc;
    if (!out_comp) return E_POINTER;
    *out_comp = new XbsxPadCom{};
    return S_OK;
}

uint32_t WINAPI Hle_XGSuggestSwizzleMode(const void* desc, uint32_t* out_mode) {
    (void)desc;
    if (out_mode) *out_mode = 0;
    return 0;
}

HRESULT WINAPI Hle_AcpHalCreate(void** out_hal) {
    if (!out_hal) return E_POINTER;
    *out_hal = new XbsxPadCom{};
    return S_OK;
}

HRESULT WINAPI Hle_AcpHalAllocateShapeContexts(void* ctx) {
    (void)ctx;
    return S_OK;
}

void WINAPI Hle_AcpHalReleaseShapeContexts() {}

HRESULT WINAPI Hle_ApuCreateHeap(uint32_t cached_bytes, uint32_t noncached_bytes) {
    (void)cached_bytes; (void)noncached_bytes;
    return S_OK;
}

HRESULT WINAPI Hle_ApuAlloc(void** pp_va, void** pp_pa, uint32_t size, uint32_t align, uint32_t flags) {
    (void)align; (void)flags;
    if (!pp_va) return E_POINTER;
    const SIZE_T sz = size ? size : 4096u;
    void* p = ::VirtualAlloc(nullptr, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return E_OUTOFMEMORY;
    *pp_va = p;
    if (pp_pa) *pp_pa = p;
    std::lock_guard<std::mutex> lk(g_apu_mu);
    g_apu_allocs[p] = sz;
    return S_OK;
}

void WINAPI Hle_ApuFree(void* p) {
    if (!p) return;
    bool owned = false;
    {
        std::lock_guard<std::mutex> lk(g_apu_mu);
        owned = (g_apu_allocs.erase(p) > 0);
    }
    if (owned) ::VirtualFree(p, 0, MEM_RELEASE);
}

BOOL WINAPI Hle_ApuIsVirtualAddressValid(const void* p) {
    std::lock_guard<std::mutex> lk(g_apu_mu);
    return g_apu_allocs.find(const_cast<void*>(p)) != g_apu_allocs.end() ? TRUE : FALSE;
}

uint32_t WINAPI Hle_ApuMapVirtualAddress(const void* p) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p) & 0xFFFFFFFFu);
}

void* WINAPI Hle_ApuMapApuAddress(uint32_t apu_addr) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(apu_addr));
}

HRESULT WINAPI Hle_RetOk0() { return S_OK; }
uint32_t WINAPI Hle_RetZero() { return 0; }

} // namespace

void RegisterGdkAndAudioShims() {
    // xgameruntime
    RegisterHleExport("xgameruntime.dll", "XTaskQueueCreate", reinterpret_cast<void*>(&Hle_XTaskQueueCreate));
    RegisterHleExport("xgameruntime.dll", "XTaskQueueDuplicateHandle", reinterpret_cast<void*>(&Hle_XTaskQueueDuplicateHandle));
    RegisterHleExport("xgameruntime.dll", "XTaskQueueCloseHandle", reinterpret_cast<void*>(&Hle_XTaskQueueCloseHandle));
    RegisterHleExport("xgameruntime.dll", "XTaskQueueSubmitCallback", reinterpret_cast<void*>(&Hle_XTaskQueueSubmitCallback));
    RegisterHleExport("xgameruntime.dll", "XTaskQueueSubmitDelayedCallback", reinterpret_cast<void*>(&Hle_XTaskQueueSubmitDelayedCallback));
    RegisterHleExport("xgameruntime.dll", "XTaskQueueDispatch", reinterpret_cast<void*>(&Hle_XTaskQueueDispatch));

    RegisterHleExport("xgameruntime.dll", "XAsyncGetStatus", reinterpret_cast<void*>(&Hle_XAsyncGetStatus));
    RegisterHleExport("xgameruntime.dll", "XAsyncGetResultSize", reinterpret_cast<void*>(&Hle_XAsyncGetResultSize));
    RegisterHleExport("xgameruntime.dll", "XAsyncCancel", reinterpret_cast<void*>(&Hle_XAsyncCancel));

    RegisterHleExport("xgameruntime.dll", "XUserAddAsync", reinterpret_cast<void*>(&Hle_XUserAddAsync));
    RegisterHleExport("xgameruntime.dll", "XUserAddResult", reinterpret_cast<void*>(&Hle_XUserAddResult));
    RegisterHleExport("xgameruntime.dll", "XUserGetId", reinterpret_cast<void*>(&Hle_XUserGetId));
    RegisterHleExport("xgameruntime.dll", "XUserGetGamertag", reinterpret_cast<void*>(&Hle_XUserGetGamertag));
    RegisterHleExport("xgameruntime.dll", "XUserGetState", reinterpret_cast<void*>(&Hle_XUserGetState));
    RegisterHleExport("xgameruntime.dll", "XUserCloseHandle", reinterpret_cast<void*>(&Hle_XUserCloseHandle));

    RegisterHleExport("xgameruntime.dll", "XSystemGetDeviceType", reinterpret_cast<void*>(&Hle_XSystemGetDeviceType));
    RegisterHleExport("xgameruntime.dll", "XSystemIsHandleValid", reinterpret_cast<void*>(&Hle_XSystemIsHandleValid));
    RegisterHleExport("xgameruntime.dll", "XPackageGetCurrentProcessPackageIdentifier",
                      reinterpret_cast<void*>(&Hle_XPackageGetCurrentProcessPackageIdentifier));

    RegisterHleExport("xgameruntime.dll", "XGameSaveInitializeProviderAsync",
                      reinterpret_cast<void*>(&Hle_XGameSaveInitializeProviderAsync));
    RegisterHleExport("xgameruntime.dll", "XGameSaveInitializeProviderResult",
                      reinterpret_cast<void*>(&Hle_XGameSaveInitializeProviderResult));
    RegisterHleExport("xgameruntime.dll", "XGameSaveCloseProvider",
                      reinterpret_cast<void*>(&Hle_XGameSaveCloseProvider));
    RegisterHleExport("xgameruntime.dll", "XGameSaveCreateContainer",
                      reinterpret_cast<void*>(&Hle_XGameSaveCreateContainer));
    RegisterHleExport("xgameruntime.dll", "XGameSaveCloseContainer",
                      reinterpret_cast<void*>(&Hle_XGameSaveCloseContainer));
    RegisterHleExport("xgameruntime.dll", "XGameSaveCreateUpdate",
                      reinterpret_cast<void*>(&Hle_XGameSaveCreateUpdate));
    RegisterHleExport("xgameruntime.dll", "XGameSaveSubmitBlobWrite",
                      reinterpret_cast<void*>(&Hle_XGameSaveSubmitBlobWrite));
    RegisterHleExport("xgameruntime.dll", "XGameSaveSubmitUpdate",
                      reinterpret_cast<void*>(&Hle_XGameSaveSubmitUpdate));
    RegisterHleExport("xgameruntime.dll", "XGameSaveCloseUpdate",
                      reinterpret_cast<void*>(&Hle_XGameSaveCloseUpdate));
    RegisterHleExport("xgameruntime.dll", "XGameSaveReadBlobDataSync",
                      reinterpret_cast<void*>(&Hle_XGameSaveReadBlobDataSync));

    // xcrdapi
    RegisterHleExport("xcrdapi.dll", "DStorageGetFactory", reinterpret_cast<void*>(&Hle_DStorageGetFactory));

    // xaudio2_9 / redist (also ordinal #1 = XAudio2Create)
    RegisterHleExport("xaudio2_9.dll", "XAudio2Create", reinterpret_cast<void*>(&Hle_XAudio2Create));
    RegisterHleExport("xaudio2_9.dll", "XAudio2CreateWithVersionInfo", reinterpret_cast<void*>(&Hle_XAudio2Create));
    RegisterHleOrdinal("xaudio2_9.dll", 1, reinterpret_cast<void*>(&Hle_XAudio2Create));
    RegisterHleExport("xaudio2_9redist.dll", "XAudio2Create", reinterpret_cast<void*>(&Hle_XAudio2Create));
    RegisterHleOrdinal("xaudio2_9redist.dll", 1, reinterpret_cast<void*>(&Hle_XAudio2Create));

    // xg_xs / acphal / xapu / chad
    RegisterHleExport("xg_xs.dll", "XGCreateTextureComputer", reinterpret_cast<void*>(&Hle_XGCreateTextureComputer));
    RegisterHleExport("xg_xs.dll", "XGSuggestSwizzleMode", reinterpret_cast<void*>(&Hle_XGSuggestSwizzleMode));

    RegisterHleExport("acphal.dll", "AcpHalCreate", reinterpret_cast<void*>(&Hle_AcpHalCreate));
    RegisterHleExport("acphal.dll", "AcpHalAllocateShapeContexts", reinterpret_cast<void*>(&Hle_AcpHalAllocateShapeContexts));
    RegisterHleExport("acphal.dll", "AcpHalReleaseShapeContexts", reinterpret_cast<void*>(&Hle_AcpHalReleaseShapeContexts));
    RegisterHleExport("acphal.dll", "ApuCreateHeap", reinterpret_cast<void*>(&Hle_ApuCreateHeap));
    RegisterHleExport("acphal.dll", "ApuAlloc", reinterpret_cast<void*>(&Hle_ApuAlloc));
    RegisterHleExport("acphal.dll", "ApuFree", reinterpret_cast<void*>(&Hle_ApuFree));
    RegisterHleExport("acphal.dll", "ApuIsVirtualAddressValid", reinterpret_cast<void*>(&Hle_ApuIsVirtualAddressValid));
    RegisterHleExport("acphal.dll", "ApuMapVirtualAddress", reinterpret_cast<void*>(&Hle_ApuMapVirtualAddress));
    RegisterHleExport("acphal.dll", "ApuMapApuAddress", reinterpret_cast<void*>(&Hle_ApuMapApuAddress));

    for (const char* fn : {"XApuConnect", "XApuEnqueueCommand", "XApuDequeueResult"}) {
        RegisterHleExport("xapu.dll", fn, reinterpret_cast<void*>(&Hle_RetOk0));
    }
    RegisterHleExport("xapu.dll", "XApuDisconnect", reinterpret_cast<void*>(&Hle_RetZero));
    RegisterHleExport("xapu.dll", "XApuGetResultCount", reinterpret_cast<void*>(&Hle_RetZero));

    for (const char* fn : {"XDspActivate", "XDspConnectWithMaximumStreamLimit", "XDspSubmitCommand"}) {
        RegisterHleExport("chad.dll", fn, reinterpret_cast<void*>(&Hle_RetOk0));
    }
    for (const char* fn : {"XDspDeactivate", "XDspDisconnect"}) {
        RegisterHleExport("chad.dll", fn, reinterpret_cast<void*>(&Hle_RetZero));
    }

    // bink2w64
    RegisterHleExport("bink2w64.dll", "BinkOpen", reinterpret_cast<void*>(&Hle_BinkOpen));
    RegisterHleExport("bink2w64.dll", "BinkClose", reinterpret_cast<void*>(&Hle_BinkClose));
    RegisterHleExport("bink2w64.dll", "BinkWait", reinterpret_cast<void*>(&Hle_BinkWait));
    RegisterHleExport("bink2w64.dll", "BinkDoFrame", reinterpret_cast<void*>(&Hle_BinkDoFrame));
    RegisterHleExport("bink2w64.dll", "BinkNextFrame", reinterpret_cast<void*>(&Hle_BinkNextFrame));
    RegisterHleExport("bink2w64.dll", "BinkCopyToBuffer", reinterpret_cast<void*>(&Hle_BinkCopyToBuffer));
    RegisterHleExport("bink2w64.dll", "BinkSetSoundSystem", reinterpret_cast<void*>(&Hle_BinkSetSoundSystem));

    // kernelx + kernel32 topology virtualization + auxiliary XMem hooks
    for (const char* mod : {"kernelx.dll", "kernel32.dll", "kernelbase.dll"}) {
        RegisterHleExport(mod, "SetThreadAffinityMask", reinterpret_cast<void*>(&Hle_SetThreadAffinityMask));
        RegisterHleExport(mod, "SetThreadIdealProcessor", reinterpret_cast<void*>(&Hle_SetThreadIdealProcessor));
    }
    RegisterHleExport("kernelx.dll", "XMemPrecommitTitleMemory",
                      reinterpret_cast<void*>(&Hle_XMemPrecommitTitleMemory));
    RegisterHleExport("kernelx.dll", "XMemSetAllocationHooks",
                      reinterpret_cast<void*>(&Hle_XMemSetAllocationHooks));
}

void ShutdownGdkAndAudioShims() {
    {
        std::lock_guard<std::mutex> lk(g_async_mu);
        g_async_map.clear();
    }
    if (g_host_xa2) {
        ::FreeLibrary(g_host_xa2);
        g_host_xa2 = nullptr;
    }
}

} // namespace platform

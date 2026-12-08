// vfs/vfs.cpp — see vfs.h.
// Real Win32/C-stdio backed virtual filesystem over mounted unpacked host dirs.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "vfs/vfs.h"
#include "observability/trace.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace vfs {
namespace {

struct OpenFile {
    OpenMode    mode = OpenMode::Read;
    std::string host_path;
#if defined(_WIN32)
    HANDLE      win_handle = INVALID_HANDLE_VALUE;
#endif
    uint64_t    cursor = 0;
    uint64_t    size = 0;
};

std::mutex g_mu;
std::vector<MountPoint> g_mounts;
std::atomic<Handle> g_next{1};
std::unordered_map<Handle, OpenFile> g_files;

std::string NormalizeSlashes(const std::string& s) {
    std::string r = s;
    for (char& c : r) if (c == '/') c = '\\';
    return r;
}

bool IPrefixMatch(const std::string& str, const std::string& pfx) {
    if (str.size() < pfx.size()) return false;
    for (size_t i = 0; i < pfx.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[i])) !=
            std::tolower(static_cast<unsigned char>(pfx[i]))) {
            return false;
        }
    }
    return true;
}

bool ResolveLocked(const std::string& console_path, OpenMode mode, std::string* host_path) {
    const std::string norm = NormalizeSlashes(console_path);
    const MountPoint* best = nullptr;
    for (const auto& m : g_mounts) {
        if (mode == OpenMode::Write && m.kind != Mount::WritableOverlay) continue;
        const std::string mpfx = NormalizeSlashes(m.console_prefix);
        if (!IPrefixMatch(norm, mpfx)) continue;
        if (!best || mpfx.size() > best->console_prefix.size() ||
            (mpfx.size() == best->console_prefix.size() &&
             m.kind == Mount::WritableOverlay && best->kind != Mount::WritableOverlay)) {
            best = &m;
        }
    }
    if (!best) return false;
    if (host_path) {
        std::string hp = NormalizeSlashes(best->host_path);
        const std::string mpfx = NormalizeSlashes(best->console_prefix);
        std::string rel = norm.substr(mpfx.size());
        if (!hp.empty() && hp.back() != '\\' && !rel.empty() && rel.front() != '\\') {
            hp.push_back('\\');
        }
        *host_path = hp + rel;
    }
    return true;
}

} // namespace

void AddMount(const MountPoint& m) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_mounts.push_back(m);
    OBS_INFO("vfs", "mount %s -> %s (%s)", m.console_prefix.c_str(), m.host_path.c_str(),
             m.kind == Mount::WritableOverlay ? "overlay" : "base");
}

void ClearMounts() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_mounts.clear();
}

bool Resolve(const std::string& console_path, std::string* host_path) {
    std::lock_guard<std::mutex> lk(g_mu);
    // Prefer an overlay mount if a file exists there (or if overlay matches cleanly),
    // otherwise fall back to base mount.
    std::string overlay_p;
    if (ResolveLocked(console_path, OpenMode::Write, &overlay_p)) {
        std::error_code ec;
        if (std::filesystem::exists(overlay_p, ec)) {
            if (host_path) *host_path = overlay_p;
            return true;
        }
    }
    std::string base_p;
    if (ResolveLocked(console_path, OpenMode::Read, &base_p)) {
        if (host_path) *host_path = base_p;
        return true;
    }
    if (!overlay_p.empty()) {
        if (host_path) *host_path = overlay_p;
        return true;
    }
    return false;
}

bool Exists(const std::string& console_path) {
    std::string host;
    if (!Resolve(console_path, &host)) return false;
    std::error_code ec;
    return std::filesystem::exists(host, ec);
}

Handle Open(const std::string& console_path, OpenMode mode) {
    std::string host;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!ResolveLocked(console_path, mode, &host)) {
            OBS_WARN("vfs", "open unresolved: %s", console_path.c_str());
            return kInvalid;
        }
    }

    OpenFile f;
    f.mode = mode;
    f.host_path = host;

#if defined(_WIN32)
    const DWORD access = (mode == OpenMode::Write) ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
    const DWORD share  = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const DWORD disp   = (mode == OpenMode::Write) ? OPEN_ALWAYS : OPEN_EXISTING;
    HANDLE wh = ::CreateFileA(host.c_str(), access, share, nullptr, disp,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (wh == INVALID_HANDLE_VALUE) {
        OBS_WARN("vfs", "CreateFileA failed (%lu) for %s -> %s",
                 static_cast<unsigned long>(::GetLastError()),
                 console_path.c_str(), host.c_str());
        return kInvalid;
    }
    LARGE_INTEGER li{};
    if (::GetFileSizeEx(wh, &li)) {
        f.size = static_cast<uint64_t>(li.QuadPart);
    }
    f.win_handle = wh;
#endif

    const Handle h = g_next.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_files.emplace(h, f);
    }
    OBS_INFO("vfs", "open #%llu %s -> %s (%s, %lluB)",
             (unsigned long long)h, console_path.c_str(), host.c_str(),
             mode == OpenMode::Write ? "rw" : "r", (unsigned long long)f.size);
    return h;
}

void Close(Handle h) {
    if (h == kInvalid) return;
    OpenFile f;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_files.find(h);
        if (it == g_files.end()) return;
        f = it->second;
        g_files.erase(it);
    }
#if defined(_WIN32)
    if (f.win_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(f.win_handle);
    }
#endif
    OBS_INFO("vfs", "close #%llu", (unsigned long long)h);
}

uint64_t Size(Handle h) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_files.find(h);
    return it == g_files.end() ? 0 : it->second.size;
}

size_t ReadAt(Handle h, uint64_t offset, void* dst, size_t bytes) {
    if (!dst || bytes == 0) return 0;
#if defined(_WIN32)
    HANDLE wh = INVALID_HANDLE_VALUE;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_files.find(h);
        if (it == g_files.end()) return 0;
        wh = it->second.win_handle;
    }
    OVERLAPPED ov{};
    ov.Offset     = static_cast<DWORD>(offset & 0xFFFFFFFFull);
    ov.OffsetHigh = static_cast<DWORD>((offset >> 32) & 0xFFFFFFFFull);
    DWORD got = 0;
    if (!::ReadFile(wh, dst, static_cast<DWORD>(bytes), &got, &ov)) {
        if (::GetLastError() != ERROR_HANDLE_EOF) return 0;
    }
    return static_cast<size_t>(got);
#else
    (void)h; (void)offset; (void)dst; (void)bytes;
    return 0;
#endif
}

size_t ReadSeq(Handle h, void* dst, size_t bytes) {
    if (!dst || bytes == 0) return 0;
#if defined(_WIN32)
    uint64_t cur = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_files.find(h);
        if (it == g_files.end()) return 0;
        cur = it->second.cursor;
    }
    const size_t got = ReadAt(h, cur, dst, bytes);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_files.find(h);
        if (it != g_files.end()) it->second.cursor = cur + got;
    }
    return got;
#else
    (void)h; (void)dst; (void)bytes;
    return 0;
#endif
}

size_t WriteSeq(Handle h, const void* src, size_t bytes) {
    if (!src || bytes == 0) return 0;
#if defined(_WIN32)
    HANDLE wh = INVALID_HANDLE_VALUE;
    uint64_t cur = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_files.find(h);
        if (it == g_files.end() || it->second.mode != OpenMode::Write) return 0;
        wh = it->second.win_handle;
        cur = it->second.cursor;
    }
    OVERLAPPED ov{};
    ov.Offset     = static_cast<DWORD>(cur & 0xFFFFFFFFull);
    ov.OffsetHigh = static_cast<DWORD>((cur >> 32) & 0xFFFFFFFFull);
    DWORD wrote = 0;
    if (!::WriteFile(wh, src, static_cast<DWORD>(bytes), &wrote, &ov)) return 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_files.find(h);
        if (it != g_files.end()) {
            it->second.cursor = cur + wrote;
            if (it->second.cursor > it->second.size) it->second.size = it->second.cursor;
        }
    }
    return static_cast<size_t>(wrote);
#else
    (void)h; (void)src; (void)bytes;
    return 0;
#endif
}

bool Seek(Handle h, int64_t offset, int origin, uint64_t* new_pos) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    int64_t base = 0;
    if (origin == 1) base = static_cast<int64_t>(it->second.cursor);
    else if (origin == 2) base = static_cast<int64_t>(it->second.size);
    const int64_t dst = base + offset;
    if (dst < 0) return false;
    it->second.cursor = static_cast<uint64_t>(dst);
    if (new_pos) *new_pos = it->second.cursor;
    return true;
}

} // namespace vfs

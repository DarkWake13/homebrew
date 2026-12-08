// vfs/vfs.h — map the console's title-storage namespace onto host files.
// The game addresses content by console paths / drive letters (e.g. G:\..., the
// title install root). We serve those from the user's ALREADY-UNPACKED files on
// disk — never decrypting or unpacking ourselves (see ../../TAINT-POLICY.md) —
// as a READ-ONLY base with a WRITABLE overlay for save data and caches.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace vfs {

enum class Mount { ReadOnlyBase, WritableOverlay };
enum class OpenMode { Read, Write };

struct MountPoint {
    std::string console_prefix; // e.g. "G:\\" or the title root
    std::string host_path;      // where the unpacked files live on disk
    Mount       kind = Mount::ReadOnlyBase;
};

using Handle = uint64_t;
constexpr Handle kInvalid = 0;

// Register where unpacked content / writable storage lives.
void AddMount(const MountPoint& m);
void ClearMounts();
// Resolve a console path to a host path (an overlay wins over the base).
bool Resolve(const std::string& console_path, /*out*/ std::string* host_path);
bool Exists(const std::string& console_path);

// Open a console path backed by real host file I/O.
Handle Open(const std::string& console_path, OpenMode mode);
void   Close(Handle h);
uint64_t Size(Handle h);
size_t ReadAt(Handle h, uint64_t offset, void* dst, size_t bytes);
size_t ReadSeq(Handle h, void* dst, size_t bytes);
size_t WriteSeq(Handle h, const void* src, size_t bytes);
bool   Seek(Handle h, int64_t offset, int origin, uint64_t* new_pos = nullptr);

} // namespace vfs

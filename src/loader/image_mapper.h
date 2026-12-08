// loader/image_mapper.h — map a parsed PE image into committed memory, apply base
// relocations for the actual load address, and patch the import address table.
//
// This is loader steps 2-3 + 6 (map / relocate / IAT patch), built on the
// read-only parse in pe_image.h. It deliberately does NOT transfer control to the
// image — it builds the in-memory layout a real loader would and lets callers
// verify it. No decryption / DRM circumvention: it maps an already-unpacked file
// the user supplies (see ../../TAINT-POLICY.md).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "loader/pe_image.h"

namespace loader {

struct MappedImage {
    bool        mapped = false;
    uint8_t*    base = nullptr;         // actual load base (page-aligned)
    uint64_t    preferred_base = 0;     // the PE's requested ImageBase
    uint32_t    size = 0;               // SizeOfImage (bytes reserved)
    int64_t     reloc_delta = 0;        // base - preferred_base
    size_t      relocs_applied = 0;     // DIR64/HIGHLOW fixups written
    size_t      iat_patched = 0;        // IAT slots pointed at the stub
    void*       fn_table = nullptr;     // registered RUNTIME_FUNCTION table (if any)
    size_t      fn_count = 0;           // entries registered with RtlAddFunctionTable
    std::string error;
};

// Reserve + commit SizeOfImage bytes, copy the headers and each section to its
// RVA, apply base relocations for (base - preferred_base), and patch every
// import's IAT slot to `stub_addr` (a sentinel/trap address — real HLE wiring
// comes later). Returns false and fills `error` on failure. Frees with UnmapImage.
bool MapImage(const std::string& path, const PeInfo& pe, uint64_t stub_addr,
              MappedImage* out, std::string* error);

// Register the mapped image's exception (.pdata) table with the OS unwinder via
// RtlAddFunctionTable, so SEH / stack unwinding works for code in the image. This
// registers metadata only — it does NOT execute the image. A no-op (returns true)
// when the image has no exception table. UnmapImage deregisters it. Windows-only.
bool RegisterExceptionTable(MappedImage& img, const PeInfo& pe, std::string* error);

// Make the whole mapped image executable: VirtualProtect to PAGE_EXECUTE_READ
// (W^X — no page is left writable+executable) and flush the instruction cache, so
// control can be transferred into mapped code. This only changes page protection;
// it does not itself run anything. Windows-only. (A production loader would set
// per-section protections from the section flags; this is the whole-image form.)
bool ProtectExecutable(MappedImage& img, std::string* error);

// Apply per-section W^X VirtualProtect protections (.text=RX, .rdata=R, .data=RW)
// and flush the instruction cache. Used by real PE execution.
bool ProtectImageSections(MappedImage& img, const PeInfo& pe, std::string* error);

// Release the mapping created by MapImage (deregistering any exception table).
void UnmapImage(MappedImage* img);

// Bounds-checked reads from the mapped image, by RVA (for verification/inspection).
bool ReadU64(const MappedImage& img, uint32_t rva, uint64_t* out);
bool ReadBytes(const MappedImage& img, uint32_t rva, void* dst, size_t len);

} // namespace loader

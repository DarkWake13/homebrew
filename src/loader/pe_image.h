// loader/pe_image.h — parse a PE / PE32+ image from disk (read-only).
// The GameCore executable is a PE variant; this reads its headers, sections, and
// import directory so the loader can map it and resolve imports (import_resolver).
// It only READS an already-unpacked file — no mapping, no execution, no
// decryption or DRM circumvention (see ../../TAINT-POLICY.md).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace loader {

constexpr uint16_t kMachineAmd64 = 0x8664;

struct PeSection {
    std::string name;
    uint32_t    vaddr = 0;
    uint32_t    vsize = 0;
    uint32_t    raw_ptr = 0;
    uint32_t    raw_size = 0;
    uint32_t    characteristics = 0;
};

struct PeImport {
    std::string module;        // importing DLL name, as the PE names it
    std::string name;          // import name (empty if by_ordinal)
    uint16_t    ordinal = 0;   // valid when by_ordinal
    bool        by_ordinal = false;
    uint32_t    iat_rva = 0;   // RVA of this import's slot in the FirstThunk (IAT)
};

// One base-relocation fixup (from the .reloc directory). `type` is the
// IMAGE_REL_BASED_* code; only DIR64 (10) and HIGHLOW (3) carry a delta.
struct PeReloc {
    uint32_t rva = 0;
    uint16_t type = 0;
};

struct PeExport {
    std::string name;
    uint16_t    ordinal = 0;
    uint32_t    rva = 0;
    std::string forwarder;
};

constexpr uint16_t kRelDir64   = 10;  // IMAGE_REL_BASED_DIR64 (PE32+)
constexpr uint16_t kRelHighLow = 3;   // IMAGE_REL_BASED_HIGHLOW (PE32)

struct PeInfo {
    bool                   is_pe64 = false;
    bool                   is_dll = false;
    uint16_t               machine = 0;
    uint64_t               image_base = 0;
    uint32_t               size_of_image = 0;
    uint32_t               size_of_headers = 0;
    uint32_t               entry_rva = 0;
    uint16_t               subsystem = 0;
    std::vector<PeSection> sections;
    std::vector<PeImport>  imports;
    std::vector<PeExport>  exports;
    std::vector<PeReloc>   relocs;

    // Execution-prep directories (steps 5/7). The loader must initialize the PE
    // TLS template/slot (_tls_index + TEB ThreadLocalStoragePointer), run every
    // TLS callback before the entry point, and hand the exception (.pdata)
    // table to RtlAddFunctionTable so SEH/stack-unwinding works.
    std::vector<uint32_t>  tls_callbacks;       // callback RVAs (converted from VAs)
    uint32_t               tls_dir_rva = 0;     // IMAGE_TLS_DIRECTORY RVA (0 if none)
    uint32_t               tls_raw_start_rva = 0;
    uint32_t               tls_raw_end_rva = 0;
    uint32_t               tls_index_rva = 0;
    uint32_t               tls_zero_fill = 0;
    uint32_t               exception_dir_rva = 0;  // .pdata RVA (RUNTIME_FUNCTION[])
    uint32_t               exception_count = 0;    // number of RUNTIME_FUNCTION entries
};

// Parse the PE at `path`. Returns false and fills `error` on any malformed field.
bool ParsePe(const std::string& path, PeInfo* out, std::string* error);

// Look up an export by name or ordinal inside `pe` (linear/indexed helper).
const PeExport* FindExport(const PeInfo& pe, const std::string& name,
                           uint16_t ordinal, bool by_ordinal);

} // namespace loader

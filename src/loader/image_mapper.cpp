// loader/image_mapper.cpp — see image_mapper.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "loader/image_mapper.h"
#include "observability/trace.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace loader {

bool ReadBytes(const MappedImage& img, uint32_t rva, void* dst, size_t len) {
    if (!img.mapped || !img.base) {
        return false;
    }
    if (rva > img.size || len > static_cast<size_t>(img.size) - rva) {
        return false;  // out of the mapped image
    }
    std::memcpy(dst, img.base + rva, len);
    return true;
}

bool ReadU64(const MappedImage& img, uint32_t rva, uint64_t* out) {
    uint64_t v = 0;
    if (!ReadBytes(img, rva, &v, sizeof(v))) {
        return false;
    }
    if (out) *out = v;
    return true;
}

#if defined(_WIN32)

bool MapImage(const std::string& path, const PeInfo& pe, uint64_t stub_addr,
              MappedImage* out, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("mapper", "%s", m.c_str());
        return false;
    };
    if (!out) {
        return fail("null out");
    }
    if (pe.size_of_image == 0) {
        return fail("SizeOfImage is zero");
    }

    std::ifstream f(path, std::ios::binary);
    if (!f.good()) {
        return fail("cannot reopen image file");
    }
    const std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
    const size_t fn = file.size();

    MappedImage img;
    img.preferred_base = pe.image_base;
    img.size = pe.size_of_image;

    // Reserve + commit the whole image. Let the OS choose the base so relocations
    // are actually exercised (a DYNAMICBASE image won't land at ImageBase anyway).
    void* mem = ::VirtualAlloc(nullptr, pe.size_of_image, MEM_RESERVE | MEM_COMMIT,
                               PAGE_READWRITE);
    if (!mem) {
        return fail("VirtualAlloc failed");
    }
    img.base = static_cast<uint8_t*>(mem);
    img.mapped = true;

    auto in_image = [&](uint64_t rva, uint64_t len) {
        return rva <= pe.size_of_image && len <= pe.size_of_image - rva;
    };

    // Copy the PE headers.
    const uint32_t hdr = pe.size_of_headers;
    if (hdr == 0 || !in_image(0, hdr) || hdr > fn) {
        UnmapImage(&img);
        return fail("bad SizeOfHeaders");
    }
    std::memcpy(img.base, file.data(), hdr);

    // Copy each section's raw bytes to its virtual address (zero-fill is implicit
    // — VirtualAlloc gives zeroed pages, so BSS-style tails need no work).
    for (const auto& s : pe.sections) {
        if (s.raw_size == 0) {
            continue;
        }
        const uint32_t copy = (s.raw_size < s.vsize || s.vsize == 0) ? s.raw_size : s.vsize;
        if (!in_image(s.vaddr, copy) || s.raw_ptr > fn || copy > fn - s.raw_ptr) {
            UnmapImage(&img);
            return fail("section '" + s.name + "' out of bounds");
        }
        std::memcpy(img.base + s.vaddr, file.data() + s.raw_ptr, copy);
    }

    // Apply base relocations for the actual load delta.
    img.reloc_delta = static_cast<int64_t>(reinterpret_cast<uint64_t>(img.base) -
                                           pe.image_base);
    if (img.reloc_delta != 0) {
        for (const auto& r : pe.relocs) {
            if (r.type == kRelDir64) {
                if (!in_image(r.rva, 8)) continue;
                uint64_t v;
                std::memcpy(&v, img.base + r.rva, 8);
                v = static_cast<uint64_t>(static_cast<int64_t>(v) + img.reloc_delta);
                std::memcpy(img.base + r.rva, &v, 8);
                ++img.relocs_applied;
            } else if (r.type == kRelHighLow) {
                if (!in_image(r.rva, 4)) continue;
                uint32_t v;
                std::memcpy(&v, img.base + r.rva, 4);
                v = static_cast<uint32_t>(v + static_cast<int32_t>(img.reloc_delta));
                std::memcpy(img.base + r.rva, &v, 4);
                ++img.relocs_applied;
            }
            // other IMAGE_REL_BASED_* types are not emitted for x64 images
        }
    }

    // Patch the IAT: point every import slot at the stub address. A real loader
    // writes the resolved HLE/host/game function here; for now one sentinel
    // proves the slots are found and writable at the mapped layout.
    const size_t slot = pe.is_pe64 ? 8 : 4;
    for (const auto& imp : pe.imports) {
        if (imp.iat_rva == 0 || !in_image(imp.iat_rva, slot)) {
            continue;
        }
        if (pe.is_pe64) {
            std::memcpy(img.base + imp.iat_rva, &stub_addr, 8);
        } else {
            const uint32_t s32 = static_cast<uint32_t>(stub_addr);
            std::memcpy(img.base + imp.iat_rva, &s32, 4);
        }
        ++img.iat_patched;
    }

    OBS_INFO("mapper",
             "mapped %s: base=0x%p pref=0x%llx delta=%lld size=%u relocs=%zu iat=%zu",
             path.c_str(), static_cast<void*>(img.base),
             static_cast<unsigned long long>(img.preferred_base),
             static_cast<long long>(img.reloc_delta), img.size,
             img.relocs_applied, img.iat_patched);

    *out = img;
    return true;
}

bool RegisterExceptionTable(MappedImage& img, const PeInfo& pe, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("mapper", "exception table: %s", m.c_str());
        return false;
    };
    if (!img.mapped || !img.base) {
        return fail("image not mapped");
    }
    if (pe.exception_count == 0 || pe.exception_dir_rva == 0) {
        return true;  // nothing to register — not an error
    }
    const uint64_t bytes = static_cast<uint64_t>(pe.exception_count) * 12u;
    if (pe.exception_dir_rva > img.size || bytes > img.size - pe.exception_dir_rva) {
        return fail("exception table out of image bounds");
    }
    auto* table = reinterpret_cast<PRUNTIME_FUNCTION>(img.base + pe.exception_dir_rva);
    if (!::RtlAddFunctionTable(table, pe.exception_count,
                               reinterpret_cast<DWORD64>(img.base))) {
        return fail("RtlAddFunctionTable failed");
    }
    img.fn_table = table;
    img.fn_count = pe.exception_count;
    OBS_INFO("mapper", "registered %u RUNTIME_FUNCTIONs at base %p",
             pe.exception_count, static_cast<void*>(img.base));
    return true;
}

bool ProtectExecutable(MappedImage& img, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("mapper", "protect-executable: %s", m.c_str());
        return false;
    };
    if (!img.mapped || !img.base) {
        return fail("image not mapped");
    }
    DWORD old = 0;
    if (!::VirtualProtect(img.base, img.size, PAGE_EXECUTE_READ, &old)) {
        return fail("VirtualProtect(PAGE_EXECUTE_READ) failed");
    }
    ::FlushInstructionCache(::GetCurrentProcess(), img.base, img.size);
    OBS_INFO("mapper", "image marked executable (RX): base=%p size=%u",
             static_cast<void*>(img.base), img.size);
    return true;
}

bool ProtectImageSections(MappedImage& img, const PeInfo& pe, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        OBS_WARN("mapper", "protect-sections: %s", m.c_str());
        return false;
    };
    if (!img.mapped || !img.base) return fail("image not mapped");

    DWORD old = 0;
    if (pe.size_of_headers > 0 && pe.size_of_headers <= img.size) {
        ::VirtualProtect(img.base, pe.size_of_headers, PAGE_READONLY, &old);
    }
    for (const auto& s : pe.sections) {
        const uint32_t span = s.vsize > s.raw_size ? s.vsize : s.raw_size;
        if (span == 0 || s.vaddr >= img.size) continue;
        const uint32_t len = (span <= img.size - s.vaddr) ? span : (img.size - s.vaddr);
        const bool ex = (s.characteristics & 0x20000000u) != 0;
        const bool rd = (s.characteristics & 0x40000000u) != 0;
        const bool wr = (s.characteristics & 0x80000000u) != 0;
        DWORD prot = PAGE_READONLY;
        if (ex) {
            prot = wr ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
        } else if (wr) {
            prot = PAGE_READWRITE;
        } else if (rd) {
            prot = PAGE_READONLY;
        }
        if (!::VirtualProtect(img.base + s.vaddr, len, prot, &old)) {
            return fail("VirtualProtect failed for section " + s.name);
        }
    }
    ::FlushInstructionCache(::GetCurrentProcess(), img.base, img.size);
    OBS_INFO("mapper", "per-section W^X applied: base=%p sections=%zu",
             static_cast<void*>(img.base), pe.sections.size());
    return true;
}

void UnmapImage(MappedImage* img) {
    if (img && img->fn_table) {
        ::RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(img->fn_table));
        img->fn_table = nullptr;
        img->fn_count = 0;
    }
    if (img && img->base) {
        ::VirtualFree(img->base, 0, MEM_RELEASE);
        img->base = nullptr;
        img->mapped = false;
    }
}

#else  // non-Windows: no VirtualAlloc — the single target is Windows (see TARGET-SPEC).

bool MapImage(const std::string&, const PeInfo&, uint64_t, MappedImage*,
              std::string* error) {
    if (error) *error = "image mapping is implemented for Windows only";
    return false;
}
bool RegisterExceptionTable(MappedImage&, const PeInfo&, std::string* error) {
    if (error) *error = "exception-table registration is Windows only";
    return false;
}
bool ProtectExecutable(MappedImage&, std::string* error) {
    if (error) *error = "executable protection is Windows only";
    return false;
}
bool ProtectImageSections(MappedImage&, const PeInfo&, std::string* error) {
    if (error) *error = "section protection is Windows only";
    return false;
}
void UnmapImage(MappedImage*) {}

#endif

} // namespace loader

// loader/pe_image.cpp — see pe_image.h. Hand-rolled little-endian PE reader with
// bounds checks (no <windows.h> dependency, so it is portable and testable).
#include "loader/pe_image.h"

#include <fstream>
#include <iterator>

namespace loader {

bool ParsePe(const std::string& path, PeInfo* out, std::string* error) {
    auto fail = [&](const char* msg) {
        if (error) *error = msg;
        return false;
    };
    if (!out) {
        return fail("null out");
    }

    std::ifstream f(path, std::ios::binary);
    if (!f.good()) {
        return fail("cannot open file");
    }
    const std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
    const uint8_t* d = buf.data();
    const size_t n = buf.size();

    auto ok = [&](size_t off, size_t len) { return off <= n && len <= n - off; };
    auto r16 = [&](size_t o) -> uint16_t {
        return static_cast<uint16_t>(d[o] | (d[o + 1] << 8));
    };
    auto r32 = [&](size_t o) -> uint32_t {
        return static_cast<uint32_t>(d[o]) | (static_cast<uint32_t>(d[o + 1]) << 8) |
               (static_cast<uint32_t>(d[o + 2]) << 16) | (static_cast<uint32_t>(d[o + 3]) << 24);
    };
    auto r64 = [&](size_t o) -> uint64_t {
        return static_cast<uint64_t>(r32(o)) | (static_cast<uint64_t>(r32(o + 4)) << 32);
    };

    PeInfo info;

    // DOS header.
    if (!ok(0, 0x40) || r16(0) != 0x5A4D /* 'MZ' */) {
        return fail("not an MZ/PE file");
    }
    const uint32_t e_lfanew = r32(0x3C);
    if (!ok(e_lfanew, 24) || r32(e_lfanew) != 0x00004550 /* 'PE\0\0' */) {
        return fail("bad PE signature");
    }

    // COFF file header (immediately after the 4-byte PE signature).
    const size_t fh = e_lfanew + 4;
    info.machine = r16(fh + 0);
    const uint16_t num_sections = r16(fh + 2);
    const uint16_t size_opt = r16(fh + 16);
    const uint16_t chars = r16(fh + 18);
    info.is_dll = (chars & 0x2000u) != 0;

    // Optional header.
    const size_t oh = fh + 20;
    if (!ok(oh, 2)) {
        return fail("truncated optional header");
    }
    const uint16_t magic = r16(oh + 0);
    info.is_pe64 = (magic == 0x20B);
    const bool pe32 = (magic == 0x10B);
    if (!info.is_pe64 && !pe32) {
        return fail("unknown optional-header magic");
    }
    if (!ok(oh, info.is_pe64 ? 112 : 96)) {
        return fail("truncated optional header body");
    }
    info.entry_rva = r32(oh + 16);
    info.image_base = info.is_pe64 ? r64(oh + 24) : r32(oh + 28);
    info.size_of_image = r32(oh + 56);
    info.size_of_headers = r32(oh + 60);
    info.subsystem = r16(oh + 68);
    const size_t dd_base = oh + (info.is_pe64 ? 112 : 96);  // data directories

    // Section table.
    const size_t sec_off = oh + size_opt;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const size_t so = sec_off + static_cast<size_t>(i) * 40;
        if (!ok(so, 40)) {
            break;
        }
        PeSection s;
        char nm[9] = {0};
        for (int k = 0; k < 8; ++k) {
            nm[k] = static_cast<char>(d[so + k]);
        }
        s.name = nm;
        s.vsize = r32(so + 8);
        s.vaddr = r32(so + 12);
        s.raw_size = r32(so + 16);
        s.raw_ptr = r32(so + 20);
        s.characteristics = r32(so + 36);
        info.sections.push_back(std::move(s));
    }

    auto rva2off = [&](uint32_t rva) -> size_t {
        for (const auto& s : info.sections) {
            const uint32_t span = s.vsize > s.raw_size ? s.vsize : s.raw_size;
            if (rva >= s.vaddr && rva < s.vaddr + span) {
                return static_cast<size_t>(rva - s.vaddr) + s.raw_ptr;
            }
        }
        return static_cast<size_t>(-1);
    };
    auto cstr = [&](size_t off) -> std::string {
        if (off == static_cast<size_t>(-1)) {
            return "";
        }
        std::string s;
        while (off < n && d[off]) {
            s.push_back(static_cast<char>(d[off++]));
        }
        return s;
    };

    // Export directory = data directory entry #0.
    if (ok(dd_base + 0, 8)) {
        const uint32_t exp_rva = r32(dd_base + 0);
        const uint32_t exp_size = r32(dd_base + 4);
        const size_t ed = (exp_rva != 0) ? rva2off(exp_rva) : static_cast<size_t>(-1);
        if (ed != static_cast<size_t>(-1) && ok(ed, 40)) {
            const uint32_t ord_base = r32(ed + 16);
            const uint32_t n_funcs = r32(ed + 20);
            const uint32_t n_names = r32(ed + 24);
            const uint32_t rva_funcs = r32(ed + 28);
            const uint32_t rva_names = r32(ed + 32);
            const uint32_t rva_ords = r32(ed + 36);
            const size_t off_funcs = rva_funcs ? rva2off(rva_funcs) : static_cast<size_t>(-1);
            const size_t off_names = rva_names ? rva2off(rva_names) : static_cast<size_t>(-1);
            const size_t off_ords = rva_ords ? rva2off(rva_ords) : static_cast<size_t>(-1);
            if (off_funcs != static_cast<size_t>(-1) && n_funcs < 100000) {
                std::vector<std::string> names_by_idx(n_funcs);
                if (off_names != static_cast<size_t>(-1) && off_ords != static_cast<size_t>(-1)) {
                    for (uint32_t i = 0; i < n_names && i < 100000; ++i) {
                        if (!ok(off_names + i * 4, 4) || !ok(off_ords + i * 2, 2)) break;
                        const uint32_t nrva = r32(off_names + i * 4);
                        const uint16_t idx = r16(off_ords + i * 2);
                        if (idx < n_funcs) {
                            names_by_idx[idx] = cstr(rva2off(nrva));
                        }
                    }
                }
                for (uint32_t i = 0; i < n_funcs; ++i) {
                    if (!ok(off_funcs + i * 4, 4)) break;
                    const uint32_t frva = r32(off_funcs + i * 4);
                    if (frva == 0 && names_by_idx[i].empty()) continue;
                    PeExport ex{};
                    ex.ordinal = static_cast<uint16_t>(ord_base + i);
                    ex.name = names_by_idx[i];
                    if (frva >= exp_rva && frva < exp_rva + exp_size) {
                        ex.forwarder = cstr(rva2off(frva));
                    } else {
                        ex.rva = frva;
                    }
                    info.exports.push_back(std::move(ex));
                }
            }
        }
    }

    // Import directory = data directory entry #1.
    if (ok(dd_base + 8, 8)) {
        const uint32_t imp_rva = r32(dd_base + 8);
        size_t desc = (imp_rva != 0) ? rva2off(imp_rva) : static_cast<size_t>(-1);
        while (desc != static_cast<size_t>(-1) && ok(desc, 20)) {
            const uint32_t oft = r32(desc + 0);
            const uint32_t name_rva = r32(desc + 12);
            const uint32_t ft = r32(desc + 16);
            if (oft == 0 && name_rva == 0 && ft == 0) {
                break;  // null terminator
            }
            const std::string dll = name_rva ? cstr(rva2off(name_rva)) : "";
            // Names come from OriginalFirstThunk when present (it survives IAT
            // patching); the slot we record for patching is always in FirstThunk.
            const uint32_t thunk_rva = oft ? oft : ft;
            const uint32_t entry = info.is_pe64 ? 8u : 4u;
            size_t t = (thunk_rva != 0) ? rva2off(thunk_rva) : static_cast<size_t>(-1);
            uint32_t slot = 0;  // index of this entry within the DLL's thunk array
            while (t != static_cast<size_t>(-1)) {
                PeImport imp;
                imp.module = dll;
                if (info.is_pe64) {
                    if (!ok(t, 8)) break;
                    const uint64_t e = r64(t);
                    if (e == 0) break;
                    if (e & 0x8000000000000000ULL) {
                        imp.by_ordinal = true;
                        imp.ordinal = static_cast<uint16_t>(e & 0xFFFF);
                    } else {
                        imp.name = cstr(rva2off(static_cast<uint32_t>(e & 0x7FFFFFFF)) + 2);
                    }
                    t += 8;
                } else {
                    if (!ok(t, 4)) break;
                    const uint32_t e = r32(t);
                    if (e == 0) break;
                    if (e & 0x80000000u) {
                        imp.by_ordinal = true;
                        imp.ordinal = static_cast<uint16_t>(e & 0xFFFF);
                    } else {
                        imp.name = cstr(rva2off(e & 0x7FFFFFFF) + 2);
                    }
                    t += 4;
                }
                imp.iat_rva = ft ? (ft + slot * entry) : 0;
                ++slot;
                info.imports.push_back(std::move(imp));
                if (info.imports.size() > 200000) break;  // malformed-file guard
            }
            desc += 20;
            if (info.imports.size() > 200000) break;
        }
    }

    // Base relocation directory = data directory entry #5. Each block: a 4-byte
    // page RVA, a 4-byte block size, then (size-8)/2 entries of (type<<12 | off).
    if (ok(dd_base + 40 + 4, 4)) {
        const uint32_t rel_rva = r32(dd_base + 40);
        const uint32_t rel_size = r32(dd_base + 44);
        size_t p = (rel_rva != 0) ? rva2off(rel_rva) : static_cast<size_t>(-1);
        const size_t p_end = (p != static_cast<size_t>(-1)) ? p + rel_size : p;
        while (p != static_cast<size_t>(-1) && p + 8 <= p_end && ok(p, 8)) {
            const uint32_t page = r32(p + 0);
            const uint32_t block = r32(p + 4);
            if (block < 8 || !ok(p, block)) {
                break;
            }
            const size_t count = (block - 8) / 2;
            for (size_t i = 0; i < count; ++i) {
                const uint16_t ent = r16(p + 8 + i * 2);
                const uint16_t type = ent >> 12;
                const uint16_t off = ent & 0x0FFF;
                if (type == 0) {
                    continue;  // IMAGE_REL_BASED_ABSOLUTE — padding
                }
                info.relocs.push_back(PeReloc{page + off, type});
                if (info.relocs.size() > 5000000) break;
            }
            p += block;
            if (info.relocs.size() > 5000000) break;
        }
    }

    // TLS directory = data directory entry #9. Its callback array (if any) must be
    // invoked before the entry point. AddressOfCallBacks is a VA → convert to RVA.
    if (ok(dd_base + 72 + 4, 4)) {
        const uint32_t tls_rva = r32(dd_base + 72);
        info.tls_dir_rva = tls_rva;
        const size_t t = (tls_rva != 0) ? rva2off(tls_rva) : static_cast<size_t>(-1);
        if (t != static_cast<size_t>(-1)) {
            uint64_t raw_start_va = 0, raw_end_va = 0, idx_va = 0, cb_va = 0;
            uint32_t zero_fill = 0;
            if (info.is_pe64) {
                if (ok(t, 40)) {
                    raw_start_va = r64(t + 0);
                    raw_end_va   = r64(t + 8);
                    idx_va       = r64(t + 16);
                    cb_va        = r64(t + 24);
                    zero_fill    = r32(t + 32);
                }
            } else {
                if (ok(t, 24)) {
                    raw_start_va = r32(t + 0);
                    raw_end_va   = r32(t + 4);
                    idx_va       = r32(t + 8);
                    cb_va        = r32(t + 12);
                    zero_fill    = r32(t + 16);
                }
            }
            if (raw_start_va >= info.image_base && raw_end_va >= raw_start_va &&
                (raw_end_va - info.image_base) <= info.size_of_image) {
                info.tls_raw_start_rva = static_cast<uint32_t>(raw_start_va - info.image_base);
                info.tls_raw_end_rva   = static_cast<uint32_t>(raw_end_va - info.image_base);
            }
            if (idx_va >= info.image_base && (idx_va - info.image_base) + 4 <= info.size_of_image) {
                info.tls_index_rva = static_cast<uint32_t>(idx_va - info.image_base);
            }
            info.tls_zero_fill = zero_fill;
            if (cb_va != 0 && cb_va >= info.image_base) {
                const uint32_t cb_rva = static_cast<uint32_t>(cb_va - info.image_base);
                size_t c = rva2off(cb_rva);
                const uint32_t es = info.is_pe64 ? 8u : 4u;
                while (c != static_cast<size_t>(-1) && ok(c, es)) {
                    const uint64_t fn_va = info.is_pe64 ? r64(c) : r32(c);
                    if (fn_va == 0) break;  // null-terminated array
                    if (fn_va >= info.image_base) {
                        info.tls_callbacks.push_back(
                            static_cast<uint32_t>(fn_va - info.image_base));
                    }
                    c += es;
                    if (info.tls_callbacks.size() > 4096) break;  // malformed guard
                }
            }
        }
    }

    // Exception directory = data directory entry #3: the x64 .pdata table, an array
    // of RUNTIME_FUNCTION (3×uint32 = 12 bytes). The loader passes this to
    // RtlAddFunctionTable so SEH / stack unwinding works for the mapped image.
    if (ok(dd_base + 24 + 4, 4)) {
        info.exception_dir_rva = r32(dd_base + 24);
        info.exception_count = r32(dd_base + 28) / 12;
    }

    *out = std::move(info);
    return true;
}

const PeExport* FindExport(const PeInfo& pe, const std::string& name,
                           uint16_t ordinal, bool by_ordinal) {
    for (const auto& ex : pe.exports) {
        if (by_ordinal) {
            if (ex.ordinal == ordinal) return &ex;
        } else {
            if (!name.empty() && ex.name == name) return &ex;
        }
    }
    return nullptr;
}

} // namespace loader

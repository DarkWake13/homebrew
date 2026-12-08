// shaders/mem_demo.cpp — exercise the lifter's first-slice global-memory path:
// global_load_dword / global_store_dword with a v[A:A+1] address pair and an
// optional `offset:N`. Builds the program directly (no llvm-mc needed), lifts it,
// asserts every instruction was handled, checks the generated HLSL declares the
// u1 ByteAddressBuffer and emits Load/Store, and (if DXC is present) compiles it
// to DXIL. Also confirms a memory-free program does NOT declare the u1 buffer, so
// pso_demo's u0-only root signature is unaffected.
#include "shaders/shader_lifter.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_program.h"
#include "observability/trace.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

shaders::Rdna2Inst I(const std::string& mnem, std::vector<std::string> ops) {
    shaders::Rdna2Inst in;
    in.mnemonic = mnem;
    in.operands = std::move(ops);
    in.text = mnem;
    for (size_t i = 0; i < in.operands.size(); ++i) {
        in.text += (i ? ", " : " ") + in.operands[i];
    }
    return in;
}

bool Contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

} // namespace

int main() {
    obs::Init("mem-logs");

    shaders::Rdna2Program prog;
    prog.insts = {
        // load a dword from the address in v[2:3] into v0
        I("global_load_dword", {"v0", "v[2:3]", "off"}),
        // compute something on it
        I("v_add_nc_u32", {"v1", "v0", "v0"}),
        // load from a second pointer with a byte offset
        I("global_load_dword", {"v6", "v[4:5]", "off offset:16"}),
        I("v_mul_lo_u32", {"v7", "v1", "v6"}),
        // store the result back through the first pointer, with an offset
        I("global_store_dword", {"v[2:3]", "v7", "off offset:4"}),
        // multi-dword: load 2 dwords into v[8:9], load 4 into v[10:13], store 2 back
        I("global_load_dwordx2", {"v[8:9]", "v[2:3]", "off"}),
        I("global_load_dwordx4", {"v[10:13]", "v[4:5]", "off offset:32"}),
        I("global_store_dwordx2", {"v[2:3]", "v[8:9]", "off"}),
        // LDS: write v7 to local memory, read it back (with a byte offset) into v15
        I("ds_write_b32", {"v14", "v7"}),
        I("ds_read_b32", {"v15", "v14 offset:8"}),
        // multi-dword LDS: write pair v[8:9], read 2 dwords back into v[18:19]
        I("ds_write_b64", {"v16", "v[8:9]"}),
        I("ds_read_b64", {"v[18:19]", "v16 offset:16"}),
        // atomics (non-returning): LDS add + max-with-offset, global add + umin
        I("ds_add_u32", {"v14", "v7"}),
        I("ds_max_u32", {"v14", "v1 offset:4"}),
        I("global_atomic_add", {"v[2:3]", "v7", "off"}),
        I("global_atomic_umin", {"v[4:5]", "v6", "off offset:8"}),
        // atomic RETURN forms: old value into a dst reg (_rtn LDS, glc global)
        I("ds_add_rtn_u32", {"v20", "v14", "v7"}),
        I("global_atomic_add", {"v21", "v[2:3]", "v7", "off glc"}),
        // MUBUF buffer load/store through a V# descriptor (s[0:3])
        I("buffer_load_dword", {"v22", "v1", "s[0:3]", "0 offen"}),
        I("buffer_load_dword", {"v23", "off", "s[0:3]", "s6 offset:16"}),
        I("buffer_store_dword", {"v22", "v1", "s[0:3]", "0 offen"}),
        // MUBUF multi-dword: load 2 into v[24:25], load 4 into v[26:29], store 2
        I("buffer_load_dwordx2", {"v[24:25]", "v1", "s[0:3]", "0 offen"}),
        I("buffer_load_dwordx4", {"v[26:29]", "off", "s[0:3]", "s6 offset:48"}),
        I("buffer_store_dwordx2", {"v[24:25]", "v1", "s[0:3]", "0 offen"}),
        I("s_endpgm", {}),
    };
    const size_t n = prog.insts.size();

    const shaders::LiftResult lr = shaders::LiftProgramToHlsl(prog);
    std::printf("lifted %zu instructions: handled=%d unhandled=%d\n",
                n, lr.handled, lr.unhandled);

    int failures = 0;
    auto check = [&](bool cond, const char* what) {
        std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
        if (!cond) ++failures;
    };

    check(lr.ok, "lift succeeded");
    check(lr.unhandled == 0, "every instruction handled (load/store/ALU)");
    check(static_cast<size_t>(lr.handled) == n, "handled count equals instruction count");
    check(Contains(lr.hlsl, "RWByteAddressBuffer _xbsx_mem : register(u1)"),
          "declares the u1 global-memory buffer");
    check(Contains(lr.hlsl, "_xbsx_mem.Load(v2)"), "load uses addr-pair low reg (v2)");
    check(Contains(lr.hlsl, "_xbsx_mem.Load(v4 + 16u)"), "load applies offset:16");
    check(Contains(lr.hlsl, "_xbsx_mem.Store(v2 + 4u, v7)"), "store applies offset:4");
    check(Contains(lr.hlsl, "Load2(v2)") && Contains(lr.hlsl, "v8 =") &&
          Contains(lr.hlsl, "v9 ="), "dwordx2 load spreads across v8,v9");
    check(Contains(lr.hlsl, "Load4(v4 + 32u)") && Contains(lr.hlsl, "v13 ="),
          "dwordx4 load spreads across v10..v13 with offset");
    check(Contains(lr.hlsl, "_xbsx_mem.Store2(v2, uint2(v8, v9))"),
          "dwordx2 store packs v8,v9");
    check(Contains(lr.hlsl, "groupshared uint _xbsx_lds[8192]"), "declares LDS array");
    check(Contains(lr.hlsl, "_xbsx_lds[(v14) >> 2] = v7"), "ds_write_b32 -> LDS store");
    check(Contains(lr.hlsl, "v15 = _xbsx_lds[(v14 + 8u) >> 2]"),
          "ds_read_b32 with offset -> LDS load");
    check(Contains(lr.hlsl, "] = v8;") && Contains(lr.hlsl, "] = v9;"),
          "ds_write_b64 stores both source words");
    check(Contains(lr.hlsl, "v18 = _xbsx_lds[") && Contains(lr.hlsl, "v19 = _xbsx_lds["),
          "ds_read_b64 spreads 2 words across v18,v19");
    check(Contains(lr.hlsl, "InterlockedAdd(_xbsx_lds[(v14) >> 2], v7)"),
          "ds_add_u32 -> groupshared InterlockedAdd");
    check(Contains(lr.hlsl, "InterlockedMax(_xbsx_lds[(v14 + 4u) >> 2], v1)"),
          "ds_max_u32 with offset -> InterlockedMax");
    check(Contains(lr.hlsl, "_xbsx_mem.InterlockedAdd(v2, v7)"),
          "global_atomic_add -> buffer InterlockedAdd");
    check(Contains(lr.hlsl, "_xbsx_mem.InterlockedMin(v4 + 8u, v6)"),
          "global_atomic_umin with offset -> buffer InterlockedMin");
    check(Contains(lr.hlsl, "InterlockedAdd(_xbsx_lds[(v14) >> 2], v7, v20)"),
          "ds_add_rtn_u32 -> 3-arg Interlocked with old-value dst");
    check(Contains(lr.hlsl, "_xbsx_mem.InterlockedAdd(v2, v7, v21)"),
          "global_atomic_add glc -> 3-arg buffer Interlocked with old-value dst");
    check(Contains(lr.hlsl, "v22 = _xbsx_mem.Load(v1)"),
          "buffer_load_dword offen -> Load(vaddr)");
    check(Contains(lr.hlsl, "v23 = _xbsx_mem.Load(s6 + 16u)"),
          "buffer_load_dword off + soffset sgpr + offset:16");
    check(Contains(lr.hlsl, "_xbsx_mem.Store(v1, v22)"),
          "buffer_store_dword -> Store(vaddr, data)");
    check(Contains(lr.hlsl, "_xbsx_mem.Load2(v1)") && Contains(lr.hlsl, "v24 =") &&
          Contains(lr.hlsl, "v25 ="), "buffer_load_dwordx2 -> Load2 spread");
    check(Contains(lr.hlsl, "_xbsx_mem.Load4(s6 + 48u)") && Contains(lr.hlsl, "v29 ="),
          "buffer_load_dwordx4 -> Load4 with soffset+offset");
    check(Contains(lr.hlsl, "_xbsx_mem.Store2(v1, uint2(v24, v25))"),
          "buffer_store_dwordx2 -> Store2 pack");

    if (lr.unhandled != 0) {
        std::printf("    unhandled:");
        for (const auto& u : lr.unhandled_mnemonics) std::printf(" %s", u.c_str());
        std::printf("\n");
    }

    if (shaders::DxcAvailable()) {
        std::vector<uint8_t> dxil;
        std::string err;
        const bool compiled =
            shaders::CompileHlslToDxilViaDxc(lr.hlsl, "main", "cs_6_6", &dxil, &err);
        char msg[160];
        std::snprintf(msg, sizeof(msg), "HLSL with memory ops compiles to DXIL (%zu bytes)%s%s",
                      dxil.size(), compiled ? "" : " — ", compiled ? "" : err.c_str());
        check(compiled, msg);
    } else {
        std::printf("  [skip] DXC not found — HLSL generated but not compiled\n");
    }

    // A memory-free program must NOT declare u1 (keeps pso_demo's root sig intact).
    shaders::Rdna2Program nomem;
    nomem.insts = {I("v_add_nc_u32", {"v0", "v1", "v2"}), I("s_endpgm", {})};
    const shaders::LiftResult nr = shaders::LiftProgramToHlsl(nomem);
    check(!Contains(nr.hlsl, "register(u1)"),
          "memory-free program declares no u1 buffer");

    if (failures == 0) {
        std::printf("PASS: global load/store lift to ByteAddressBuffer, compiles to DXIL\n");
    } else {
        std::printf("FAIL: %d check(s) failed\n", failures);
        std::printf("---- generated HLSL ----\n%s------------------------\n", lr.hlsl.c_str());
    }
    obs::Shutdown();
    return failures == 0 ? 0 : 1;
}

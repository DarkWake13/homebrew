// loader/import_binder.h — write resolved addresses into a mapped image's IAT.
//
// Supports both conservative trap-sentinel binding (BindImports) and full
// execution binding (BindImportsEx) with GameDll lookup + W^X logging stub
// thunks that trace unimplemented API calls and return 0 cleanly.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "loader/image_mapper.h"
#include "loader/pe_image.h"

namespace loader {

struct BindStats {
    size_t total = 0;          // imports seen
    size_t hle = 0;            // satisfied by an HLE reimplementation
    size_t host = 0;           // classified as host-DLL (allowlisted module)
    size_t game = 0;           // game's own DLL
    size_t stub = 0;           // logged stub / unknown
    size_t host_resolved = 0;  // host-DLL imports GetProcAddress actually found
    size_t game_resolved = 0;  // game-DLL imports resolved to mapped guest DLL
    size_t bound = 0;          // IAT slots given a real (non-trap) address
    size_t trapped = 0;        // IAT slots patched with trap or stub thunk
};

// W^X executable page holding 32-byte Win64 stub thunks that log hit + return 0.
struct StubThunkPool {
    uint8_t* code_page = nullptr;
    size_t   capacity_bytes = 0;
    size_t   used_slots = 0;

    void Release();
};

using GameExportFn = uint64_t (*)(void* ctx, const std::string& module,
                                  const std::string& name, uint16_t ordinal,
                                  bool by_ordinal);

// Resolve a host-DLL export to its address: GetModuleHandle (already loaded) or
// LoadLibrary, then GetProcAddress by name or by ordinal. 0 if not found.
uint64_t ResolveHostProc(const std::string& module, const std::string& name,
                         uint16_t ordinal, bool by_ordinal);

// Resolve every import and write its address into the mapped IAT. Slots that
// don't resolve to a real target get `trap_addr`. Returns tallies.
BindStats BindImports(MappedImage& img, const PeInfo& pe, uint64_t trap_addr);

// Extended binder for PE execution: resolves local GameDll exports and emits
// logging stub thunks into `thunks` (or falls back to `trap_addr` if null).
BindStats BindImportsEx(MappedImage& img, const PeInfo& pe, StubThunkPool* thunks,
                        uint64_t trap_addr, GameExportFn game_resolver,
                        void* game_ctx);

} // namespace loader

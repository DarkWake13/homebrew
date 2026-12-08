// loader/import_resolver.h — decide how each console import is satisfied.
// Implements the four-outcome model from ../../research/06-reference-implementations.md §A.
#pragma once

#include <cstdint>
#include <string_view>

namespace loader {

enum class Outcome {
    HleReplacement,  // our reimplemented console lib (platform/hle_registry)
    GameDll,         // the game's own DLL shipped in the game folder
    HostDll,         // the real Windows DLL, where behavior matches
    Stub,            // logged no-op/trap; recorded for the to-do list
};

struct Resolution {
    Outcome     outcome;
    void*       fn;      // resolved function pointer (null for Stub)
    const char* source;  // tag for logs: "hle", "host", "stub:unknown", ...
};

// Decide how to satisfy one import. `module` is the imported DLL name as the PE
// names it (e.g. "xgameruntime.dll"); `name` is the import name, or empty when
// imported by ordinal, in which case `ordinal` is set. `importing_module` is the
// module that referenced it (for diagnostics).
//
// NOTE: imports a shipped game DLL already satisfies (Outcome::GameDll) are
// resolved by the loader's module map BEFORE this is called; Resolve handles the
// remaining HLE / host / stub decision.
Resolution Resolve(std::string_view module,
                   std::string_view name,
                   uint16_t ordinal,
                   std::string_view importing_module);

} // namespace loader

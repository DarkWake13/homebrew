// loader/loader.h — map and launch an unpacked Xbox Series (GameCore) executable.
// Design: ../../research/04-architecture-and-roadmap.md and 06 §A.
#pragma once

#include <string>

namespace loader {

struct LoadOptions {
    std::string game_dir;       // unpacked game folder or direct .exe path
    std::string log_dir;        // observability output directory
    std::string pso_cache_dir;  // persistent DXIL cache directory (default: pso-cache)
    std::string cmdline;        // optional guest command line
};

// Map the executable + its shipped DLLs, wire up TLS/exception tables, resolve
// imports (HLE / host / GameDll / logging stub thunks), and execute on a
// guest worker thread. Returns the guest exit code (>= 0) or negative loader error.
//
// Precondition: game_dir contains already-decrypted, unpacked files. This loader
// performs NO decryption and NO DRM circumvention (see ../../TAINT-POLICY.md).
int LoadAndRun(const LoadOptions& opts);

} // namespace loader

// shaders/dxc_compiler.h — compile HLSL to DXIL via Microsoft's DXC (dxc.exe,
// from the Windows SDK). This is the forward half of the shader pipeline:
//   RDNA2 ISA -> lift -> HLSL -> [DXC] -> DXIL -> NVIDIA driver.
// We shell out to the SDK binary (DXC is MIT-licensed). See ../../SOURCES.md.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace shaders {

// Locate dxc.exe: Windows SDK bin (highest version) first, then PATH.
// Returns "" if none found; fills `from` (when non-null) with how it was found.
// An XBSX_DXC env var overrides.
std::string FindDxc(std::string* from = nullptr);
inline bool DxcAvailable() { return !FindDxc().empty(); }

// Compile HLSL source to a DXIL container blob. `target` is a shader-model
// profile, e.g. "ps_6_6", "vs_6_6", "cs_6_6". Returns false and fills `error`
// on failure (tool missing / compile error). On success `dxil` is the DXBC
// container bytes DXC emits.
bool CompileHlslToDxilViaDxc(const std::string& hlsl, const std::string& entry,
                             const std::string& target,
                             std::vector<uint8_t>* dxil, std::string* error);

} // namespace shaders

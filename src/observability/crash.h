// observability/crash.h — fault capture with recent-history context.
// Design: ../../research/05-observability.md §4.
#pragma once

#include <string_view>

namespace obs {

// Install the process-wide crash handler. On an unhandled fault it writes, under
// `log_dir`:
//   crash-<ts>.dmp   — a minidump (faulting thread, stacks, referenced memory)
//   crash-<ts>.json  — fault code/address + current frame + in-flight asset +
//                      the last N trace entries (obs::SnapshotRing)
// so every crash carries its own recent history, not just a stack.
// Call obs::Init() first so the trace ring is live.
void InstallCrashHandler(std::string_view log_dir);

} // namespace obs

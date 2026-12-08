// observability/trace.h — structured tracing, metrics, and stub-hit tracking.
// Component #0 of the compatibility layer; every other component emits here.
// Design: ../../research/05-observability.md.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace obs {

enum class Severity : uint8_t { Trace, Debug, Info, Warn, Error, Fatal };

// Global frame counter — the graphics layer bumps this once per Present().
extern std::atomic<uint64_t> g_frame;
// In-flight asset id — the asset/streaming layer sets this so a crash knows
// what was loading. 0 == none.
extern std::atomic<uint64_t> g_inflight_asset;

// Open the JSONL sink under `log_dir` (created if missing). Idempotent.
void Init(std::string_view log_dir);

// Flush and stop; writes the end-of-session report (top unimplemented calls).
void Shutdown();

// Core emit. `category` is a short stable tag ("gdk", "d3d12x", "mem", ...).
void Emit(Severity sev, std::string_view category, std::string_view message);

// printf-style convenience.
void Emitf(Severity sev, std::string_view category, const char* fmt, ...);

// Record that an unimplemented/stubbed shim was hit. Dedupes by `api`, counts
// frequency, logs only the first hit. The shutdown report ranks these by count
// — this is the layer's auto-generated to-do list.
void MarkUnimplemented(std::string_view api, std::string_view site);

// Last-N trace entries in chronological order, as JSONL. Used by the crash
// handler to attach recent history to a dump.
std::string SnapshotRing(size_t max_entries = 256);

} // namespace obs

// Convenience macros.
#define OBS_TRACE(cat, ...) ::obs::Emitf(::obs::Severity::Trace, (cat), __VA_ARGS__)
#define OBS_INFO(cat, ...)  ::obs::Emitf(::obs::Severity::Info,  (cat), __VA_ARGS__)
#define OBS_WARN(cat, ...)  ::obs::Emitf(::obs::Severity::Warn,  (cat), __VA_ARGS__)
#define OBS_ERROR(cat, ...) ::obs::Emitf(::obs::Severity::Error, (cat), __VA_ARGS__)
// Mark the enclosing function as an unimplemented shim.
#define OBS_UNIMPLEMENTED(api) ::obs::MarkUnimplemented((api), __FUNCTION__)

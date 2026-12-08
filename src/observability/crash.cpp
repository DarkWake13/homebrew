// observability/crash.cpp — see crash.h and ../../research/05-observability.md §4.
// STATUS: reviewed-for-shape skeleton, NOT yet compiled or run.
#include "observability/crash.h"
#include "observability/trace.h"

#include <windows.h>
#include <dbghelp.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#pragma comment(lib, "Dbghelp.lib")

namespace obs {
namespace {

std::string        g_crash_dir;
std::atomic<bool>  g_in_handler{false};

std::string TimestampMs() {
    auto t = std::chrono::system_clock::now().time_since_epoch();
    return std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(t).count());
}

void WriteMiniDump(EXCEPTION_POINTERS* ep, const std::string& base) {
    std::wstring wpath(base.begin(), base.end());
    wpath += L".dmp";
    HANDLE f = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId          = GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers    = FALSE;
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                      (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory |
                                      MiniDumpWithThreadInfo),
                      &mei, nullptr, nullptr);
    CloseHandle(f);
}

void WriteCrashReport(EXCEPTION_POINTERS* ep, const std::string& base) {
    std::ofstream out(base + ".json", std::ios::trunc);
    if (!out) return;
    const auto* rec = ep ? ep->ExceptionRecord : nullptr;
    out << "{\n";
    out << "  \"exception_code\": " << (rec ? (unsigned long)rec->ExceptionCode : 0UL) << ",\n";
    out << "  \"exception_addr\": " << (rec ? (uint64_t)(uintptr_t)rec->ExceptionAddress : 0ULL) << ",\n";
    out << "  \"frame\": "          << g_frame.load() << ",\n";
    out << "  \"inflight_asset\": " << g_inflight_asset.load() << ",\n";
    // TODO: the graphics layer registers its ID3D12Device so we can dump DRED
    // (auto-breadcrumbs + page-fault VA) here on device-removed — see doc 05 §3.
    //
    // NOTE: recent_trace is newline-delimited JSON objects (JSONL), not a strict
    // JSON array. Pragmatic for now; TODO tighten into a valid array.
    out << "  \"recent_trace_jsonl\": [\n";
    out << SnapshotRing(256);
    out << "  ]\n";
    out << "}\n";
}

LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* ep) {
    if (g_in_handler.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;  // once only
    const std::string base =
        (std::filesystem::path(g_crash_dir) / ("crash-" + TimestampMs())).string();
    Emitf(Severity::Fatal, "crash", "unhandled exception 0x%08lx at %p",
          ep && ep->ExceptionRecord ? (unsigned long)ep->ExceptionRecord->ExceptionCode : 0UL,
          ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr);
    WriteMiniDump(ep, base);
    WriteCrashReport(ep, base);
    return EXCEPTION_CONTINUE_SEARCH;  // hand off to default handler / debugger
}

} // namespace

void InstallCrashHandler(std::string_view log_dir) {
    g_crash_dir.assign(log_dir);
    std::error_code ec;
    std::filesystem::create_directories(g_crash_dir, ec);
    SetUnhandledExceptionFilter(OnUnhandled);
    // TODO: optionally AddVectoredExceptionHandler for first-chance capture of
    // illegal-instruction / access-violation during bring-up (noisy — gate it
    // behind the verbose tier).
}

} // namespace obs

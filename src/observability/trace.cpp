// observability/trace.cpp — see trace.h and ../../research/05-observability.md.
// STATUS: reviewed-for-shape skeleton, NOT yet compiled or run.
#include "observability/trace.h"

#ifndef NOMINMAX
#define NOMINMAX  // keep windows.h from defining min()/max() macros that break std::min
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace obs {

std::atomic<uint64_t> g_frame{0};
std::atomic<uint64_t> g_inflight_asset{0};

namespace {

struct Entry {
    uint64_t    ts_ns;
    uint32_t    tid;
    uint64_t    frame;
    Severity    sev;
    std::string category;
    std::string message;
};

struct StubHit {
    uint64_t    count = 0;
    std::string first_site;
};

constexpr size_t kRingCapacity = 4096;

std::mutex                              g_mu;
std::vector<Entry>                      g_ring;        // circular buffer
size_t                                  g_ring_head = 0;
bool                                    g_ring_full = false;
std::ofstream                           g_sink;        // JSONL sink
bool                                    g_inited = false;
std::unordered_map<std::string, StubHit> g_stub_hits;

const char* SevName(Severity s) {
    switch (s) {
        case Severity::Trace: return "trace";
        case Severity::Debug: return "debug";
        case Severity::Info:  return "info";
        case Severity::Warn:  return "warn";
        case Severity::Error: return "error";
        case Severity::Fatal: return "fatal";
    }
    return "?";
}

uint64_t NowNs() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count();
}

void JsonEscapeInto(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)(unsigned char)c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
}

std::string EntryToJson(const Entry& e) {
    std::string j;
    j.reserve(128 + e.message.size());
    j += "{\"ts\":";      j += std::to_string(e.ts_ns);
    j += ",\"tid\":";     j += std::to_string(e.tid);
    j += ",\"frame\":";   j += std::to_string(e.frame);
    j += ",\"sev\":\"";   j += SevName(e.sev);
    j += "\",\"cat\":\""; JsonEscapeInto(j, e.category);
    j += "\",\"msg\":\""; JsonEscapeInto(j, e.message);
    j += "\"}";
    return j;
}

// Caller must hold g_mu.
void PushRingLocked(Entry&& e) {
    if (g_ring.size() < kRingCapacity) {
        g_ring.push_back(std::move(e));
    } else {
        g_ring[g_ring_head] = std::move(e);
        g_ring_head = (g_ring_head + 1) % kRingCapacity;
        g_ring_full = true;
    }
}

} // namespace

void Init(std::string_view log_dir) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_inited) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(log_dir), ec);
    g_sink.open(std::filesystem::path(log_dir) / "session.jsonl",
                std::ios::out | std::ios::trunc);
    g_ring.reserve(kRingCapacity);
    g_inited = true;
    // NOTE(perf): the disk write currently happens on the calling thread under
    // the lock. TODO: move it to a background flush thread, keeping only the
    // ring push on the hot path (see ../../research/05-observability.md §6).
}

void Emit(Severity sev, std::string_view category, std::string_view message) {
    Entry e;
    e.ts_ns = NowNs();
    e.tid   = (uint32_t)GetCurrentThreadId();
    e.frame = g_frame.load(std::memory_order_relaxed);
    e.sev   = sev;
    e.category.assign(category);
    e.message.assign(message);

    std::lock_guard<std::mutex> lk(g_mu);
    if (g_sink.is_open()) {
        g_sink << EntryToJson(e) << '\n';
        g_sink.flush();
    }
    PushRingLocked(std::move(e));
}

void Emitf(Severity sev, std::string_view category, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    Emit(sev, category,
         std::string_view(buf, std::min<size_t>((size_t)n, sizeof(buf) - 1)));
}

void MarkUnimplemented(std::string_view api, std::string_view site) {
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto& hit = g_stub_hits[std::string(api)];
        if (hit.count == 0) { hit.first_site.assign(site); first = true; }
        ++hit.count;
    }
    if (first) {
        Emitf(Severity::Warn, "stub", "UNIMPLEMENTED %.*s (first hit @ %.*s)",
              (int)api.size(), api.data(), (int)site.size(), site.data());
    }
}

std::string SnapshotRing(size_t max_entries) {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<const Entry*> ordered;
    if (!g_ring_full) {
        for (auto& e : g_ring) ordered.push_back(&e);
    } else {
        for (size_t i = 0; i < kRingCapacity; ++i)
            ordered.push_back(&g_ring[(g_ring_head + i) % kRingCapacity]);
    }
    std::string out;
    size_t take = std::min(max_entries, ordered.size());
    for (size_t i = ordered.size() - take; i < ordered.size(); ++i) {
        out += EntryToJson(*ordered[i]);
        out += '\n';
    }
    return out;
}

void Shutdown() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_inited) return;

    // End-of-session report: unimplemented calls ranked by hit count — the
    // auto-generated to-do list (the highest-leverage output; see doc 05 §2).
    std::vector<std::pair<std::string, StubHit>> stubs(g_stub_hits.begin(),
                                                       g_stub_hits.end());
    std::sort(stubs.begin(), stubs.end(),
              [](const auto& a, const auto& b) { return a.second.count > b.second.count; });

    if (g_sink.is_open()) {
        std::string rep = "{\"report\":\"unimplemented_by_hits\",\"items\":[";
        for (size_t i = 0; i < stubs.size(); ++i) {
            if (i) rep += ',';
            rep += "{\"api\":\"";        JsonEscapeInto(rep, stubs[i].first);
            rep += "\",\"count\":";      rep += std::to_string(stubs[i].second.count);
            rep += ",\"first_site\":\""; JsonEscapeInto(rep, stubs[i].second.first_site);
            rep += "\"}";
        }
        rep += "]}";
        g_sink << rep << '\n';
        g_sink.flush();
        g_sink.close();
    }
    g_inited = false;
}

} // namespace obs

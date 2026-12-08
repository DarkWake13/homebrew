// graphics/pipeline_manager.cpp — see pipeline_manager.h.
#include "graphics/pipeline_manager.h"
#include "observability/trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace gfx {
namespace {

enum class State { Compiling, Ready, Failed };

struct Entry {
    PipelineHandle       handle = 0;
    PipelineKind         kind = PipelineKind::Graphics;
    State                state = State::Compiling;
    std::vector<uint8_t> dxil;
    std::string          error;
    bool                 ready_once = false;
};

std::string HexHash(uint64_t h) {
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

class ThreadedPipelineManager final : public PipelineManager {
public:
    ThreadedPipelineManager(const PipelineConfig& cfg, const std::string& cache_dir)
        : cfg_(cfg), cache_dir_(cache_dir) {
        if (!cache_dir_.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(cache_dir_, ec);
        }
        uint32_t nw = cfg_.worker_threads;
        if (nw == 0) {
            const uint32_t hw = std::thread::hardware_concurrency();
            nw = std::max(2u, std::min(4u, hw ? hw : 2u));
        }
        workers_.reserve(nw);
        for (uint32_t i = 0; i < nw; ++i) {
            workers_.emplace_back([this]() { WorkerLoop(); });
        }
        OBS_INFO("gfx", "pipeline_manager started: workers=%u cache=%s",
                 nw, cache_dir_.empty() ? "(memory)" : cache_dir_.c_str());
    }

    ~ThreadedPipelineManager() override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_work_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
    }

    PipelineHandle Request(uint64_t pso_hash, PipelineKind kind) override {
        return RequestAsync(pso_hash, kind, nullptr);
    }

    PipelineHandle RequestAsync(uint64_t pso_hash, PipelineKind kind, CompileCallback fn) override {
        std::lock_guard<std::mutex> lk(mu_);
        ++stats_.requests;
        if (entries_.count(pso_hash)) {
            return pso_hash;
        }

        auto ent = std::make_shared<Entry>();
        ent->handle = pso_hash;
        ent->kind = kind;

        // Check on-disk DXIL cache first.
        if (!cache_dir_.empty()) {
            const std::filesystem::path p = std::filesystem::path(cache_dir_) / (HexHash(pso_hash) + ".dxil");
            std::ifstream f(p, std::ios::binary | std::ios::ate);
            if (f) {
                const auto sz = f.tellg();
                if (sz > 0) {
                    f.seekg(0);
                    ent->dxil.resize(static_cast<size_t>(sz));
                    if (f.read(reinterpret_cast<char*>(ent->dxil.data()), sz)) {
                        ent->state = State::Ready;
                        ent->ready_once = true;
                        ++stats_.cache_hits;
                        entries_.emplace(pso_hash, ent);
                        OBS_INFO("gfx", "pso cache HIT %s (%zuB)", HexHash(pso_hash).c_str(), ent->dxil.size());
                        return pso_hash;
                    }
                }
            }
        }

        if (!fn) {
            ent->state = State::Ready;
            ent->ready_once = true;
            entries_.emplace(pso_hash, ent);
            return pso_hash;
        }

        ++stats_.cache_misses;
        ent->state = State::Compiling;
        entries_.emplace(pso_hash, ent);
        queue_.push_back({pso_hash, std::move(fn)});
        cv_work_.notify_one();
        return pso_hash;
    }

    BindResult Bind(PipelineHandle h) override {
        std::shared_ptr<Entry> ent;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = entries_.find(h);
            if (it == entries_.end()) return BindResult::Skip;
            ent = it->second;
            if (ent->state == State::Ready) return BindResult::Ready;
            if (ent->state == State::Failed) return BindResult::Skip;
        }

        if (ent->kind == PipelineKind::Compute) {
            std::unique_lock<std::mutex> lk(mu_);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(cfg_.bind_backstop_ms);
            cv_done_.wait_until(lk, deadline, [&]() { return ent->state != State::Compiling; });
            return (ent->state == State::Ready) ? BindResult::Waited : BindResult::Skip;
        }

        // Graphics path: respect per-frame stall budget + present wait cap, else stand-in.
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (frame_stall_ms_ >= cfg_.frame_stall_budget_ms) {
                ++stats_.skips;
                return BindResult::Skip;
            }
            const uint32_t rem = cfg_.frame_stall_budget_ms - frame_stall_ms_;
            const uint32_t slice = std::min({rem, cfg_.present_wait_cap_ms, 5u});
            const auto t0 = std::chrono::steady_clock::now();
            cv_done_.wait_for(lk, std::chrono::milliseconds(slice),
                              [&]() { return ent->state != State::Compiling; });
            const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            frame_stall_ms_ += static_cast<uint32_t>(dt);
            if (ent->state == State::Ready) return BindResult::Ready;
            if (ent->state == State::Failed) return BindResult::Skip;
            ++stats_.standins_issued;
            return BindResult::StandIn;
        }
    }

    void BeginFrame() override {
        std::lock_guard<std::mutex> lk(mu_);
        frame_stall_ms_ = 0;
        obs::g_frame.fetch_add(1, std::memory_order_relaxed);
    }

    bool GetDxil(PipelineHandle h, std::vector<uint8_t>* out_dxil) const override {
        if (!out_dxil) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(h);
        if (it == entries_.end() || it->second->state != State::Ready) return false;
        *out_dxil = it->second->dxil;
        return true;
    }

    PipelineStats Stats() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return stats_;
    }

private:
    struct WorkItem {
        PipelineHandle  handle;
        CompileCallback fn;
    };

    void WorkerLoop() {
        for (;;) {
            WorkItem item{};
            std::shared_ptr<Entry> ent;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_work_.wait(lk, [&]() { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) return;
                item = std::move(queue_.front());
                queue_.pop_front();
                auto it = entries_.find(item.handle);
                if (it == entries_.end()) continue;
                ent = it->second;
            }

            std::vector<uint8_t> dxil;
            std::string err;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = item.fn(&dxil, &err);
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t0).count();

            if (ok && !dxil.empty() && !cache_dir_.empty()) {
                const std::filesystem::path p =
                    std::filesystem::path(cache_dir_) / (HexHash(item.handle) + ".dxil");
                std::ofstream f(p, std::ios::binary | std::ios::trunc);
                if (f) {
                    f.write(reinterpret_cast<const char*>(dxil.data()),
                            static_cast<std::streamsize>(dxil.size()));
                }
            }

            {
                std::lock_guard<std::mutex> lk(mu_);
                stats_.total_compile_ms += ms;
                if (ok && !dxil.empty()) {
                    ent->dxil = std::move(dxil);
                    ent->state = State::Ready;
                    ent->ready_once = true;
                    ++stats_.compiles_done;
                    OBS_INFO("gfx", "pso compiled %s in %.2fms (%zuB)",
                             HexHash(item.handle).c_str(), ms, ent->dxil.size());
                } else {
                    ent->error = err;
                    ent->state = State::Failed;
                    ++stats_.compile_failures;
                    OBS_WARN("gfx", "pso compile FAILED %s: %s",
                             HexHash(item.handle).c_str(), err.c_str());
                }
            }
            cv_done_.notify_all();
        }
    }

    PipelineConfig cfg_;
    std::string cache_dir_;
    mutable std::mutex mu_;
    std::condition_variable cv_work_;
    std::condition_variable cv_done_;
    std::unordered_map<PipelineHandle, std::shared_ptr<Entry>> entries_;
    std::deque<WorkItem> queue_;
    std::vector<std::thread> workers_;
    PipelineStats stats_;
    uint32_t frame_stall_ms_ = 0;
    bool stop_ = false;
};

} // namespace

std::unique_ptr<PipelineManager> CreatePipelineManager(const PipelineConfig& cfg,
                                                       const std::string& cache_dir) {
    return std::make_unique<ThreadedPipelineManager>(cfg, cache_dir);
}

void RunShaderWarmUp(const PipelineConfig& cfg) {
    auto pm = CreatePipelineManager(cfg, "");
    OBS_INFO("gfx", "shader warm-up ready (workers=%u, backstop=%ums)",
             cfg.worker_threads, cfg.bind_backstop_ms);
}

} // namespace gfx

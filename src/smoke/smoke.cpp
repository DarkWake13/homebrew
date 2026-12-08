// smoke/smoke.cpp — minimal end-to-end check of the lower stack.
// Links observability + platform + loader into a runnable exe, exercises the
// trace sink, the HLE registry, and the four-outcome import resolver, then prints
// where the session log landed. A bring-up smoke test, not a real test harness.
#include "observability/trace.h"
#include "loader/import_resolver.h"
#include "platform/hle_registry.h"
#include "graphics/pipeline_manager.h"
#include "shaders/shader_translator.h"
#include "memory/residency.h"
#include "vfs/vfs.h"

#include <cstdint>
#include <cstdio>
#include <string>

int main() {
    const std::string log_dir = "smoke-logs";
    obs::Init(log_dir);
    platform::RegisterHleModules();

    OBS_INFO("smoke", "starting lower-stack smoke test");

    // Exercise the resolver's outcomes:
    //  - known console module, unimplemented export -> Stub (hle-miss), recorded
    auto r1 = loader::Resolve("xgameruntime.dll", "XGameRuntimeInitialize", 0, "game.exe");
    //  - unknown module -> Stub (unknown), recorded
    auto r2 = loader::Resolve("mysterylib.dll", "DoThing", 0, "game.exe");
    //  - host-compatible allowlist is empty for now -> Stub (unknown)
    auto r3 = loader::Resolve("ucrtbase.dll", "memcpy", 0, "game.exe");

    OBS_INFO("smoke", "resolved sources: %s / %s / %s", r1.source, r2.source, r3.source);

    OBS_WARN("smoke", "example warning");
    // Repeat the first miss: should bump its hit count, not re-log.
    loader::Resolve("xgameruntime.dll", "XGameRuntimeInitialize", 0, "game.exe");

    // Exercise the upper-stack compiling stubs (no real work yet).
    gfx::PipelineConfig pcfg;
    gfx::RunShaderWarmUp(pcfg);
    const uint8_t fake_isa[4] = {0, 0, 0, 0};
    shaders::TranslateRequest treq{ shaders::Stage::Pixel, shaders::InputForm::Rdna2Isa,
                                    fake_isa, sizeof(fake_isa), shaders::OutputForm::Dxil };
    auto tr = shaders::Translate(treq);
    OBS_INFO("smoke", "shader translate stub: ok=%d err=%s",
             (int)tr.ok, tr.error ? tr.error : "(none)");

    // Exercise the VFS: base + overlay mounts, then resolve a content path.
    vfs::AddMount({"G:\\", "C:\\games\\unpacked\\", vfs::Mount::ReadOnlyBase});
    vfs::AddMount({"G:\\save\\", "C:\\games\\save\\", vfs::Mount::WritableOverlay});
    std::string host;
    const bool resolved = vfs::Resolve("G:\\data\\startup.pak", &host);
    OBS_INFO("smoke", "vfs resolve ok=%d -> %s", (int)resolved, resolved ? host.c_str() : "(none)");
    vfs::Handle vh = vfs::Open("G:\\save\\profile.sav", vfs::OpenMode::Write);
    vfs::Close(vh);

    // Exercise residency tracking.
    memory::AllocId heap = memory::Allocate({64ull * 1024 * 1024, 65536, true, false, "test-heap"});
    const memory::Budget bud = memory::QueryBudget();
    OBS_INFO("smoke", "mem alloc #%llu vram_used=%llu/%llu",
             (unsigned long long)heap, (unsigned long long)bud.vram_used,
             (unsigned long long)bud.vram_total);
    memory::Free(heap);

    obs::Shutdown();
    std::printf("smoke test done; see %s\\session.jsonl\n", log_dir.c_str());
    return 0;
}

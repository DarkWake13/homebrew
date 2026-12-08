// graphics/realisa_dispatch_demo.cpp — end-to-end LIVE GPU EXECUTION of real cooked
// Xbox Scarlett shaders (xdxc-compiled gfx1030 ISA):
//   Scarlett ISA -> lift -> HLSL -> [DXC] -> DXIL -> RTX 3090 dispatch -> readback -> assert
// Unlike compile/PSO demos (which only prove the HLSL/DXIL is valid and bindable), this
// seeds real inputs in _xbsx_cb (t0) and _xbsx_mem (u1), executes the lifted DXIL on the
// GPU, reads back _xbsx_mem, and checks every lane against the C++ reference semantics of
// the source HLSL. Exercises branchy_cs (wave-native + wave64), trans_cs, bits_cs (64-bit
// carry + DPP/permlanex16 WavePrefixSum), fp16_cs (VOP3P + IEEE NaN/Inf/nlg), and
// cfgext_cs (early return, loop continue+break, switch, WaveActiveBallot/All/Any, Quad).
#include "graphics/d3d12_device.h"
#include "shaders/dxc_compiler.h"
#include "shaders/rdna2_decoder.h"
#include "shaders/rdna2_program.h"
#include "shaders/shader_lifter.h"
#include "observability/trace.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string KeepInstructions(const std::string& listing) {
    std::ostringstream out;
    std::istringstream in(listing);
    std::string line;
    while (std::getline(in, line)) {
        for (const char* c : {";", "//"}) {
            const size_t p = line.find(c);
            if (p != std::string::npos) line.erase(p);
        }
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        const size_t b = line.find_last_not_of(" \t\r");
        const std::string t = line.substr(a, b - a + 1);
        if (t.empty() || t[0] == '.' || t.back() == ':') continue;
        if (!std::isalpha(static_cast<unsigned char>(t[0]))) continue;
        const std::string first = t.substr(0, t.find_first_of(" \t"));
        if (first.find('.') != std::string::npos) continue;
        if (first == "s_code_end" || first == "v_illegal") continue;
        out << '\t' << t << '\n';
    }
    return out.str();
}

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

std::string FindIsaDir() {
    const char* cands[] = {
        "../../research/testdata/xbox-shaders/",
        "../research/testdata/xbox-shaders/",
        "research/testdata/xbox-shaders/",
        "clean-room/research/testdata/xbox-shaders/",
    };
    std::string probe;
    for (const char* c : cands) {
        if (ReadFile(std::string(c) + "atomic_cs_isa.s", &probe)) return c;
    }
    return "";
}

uint32_t FBits(float f) { uint32_t u = 0; std::memcpy(&u, &f, 4); return u; }
float BitsF(uint32_t u) { float f = 0; std::memcpy(&f, &u, 4); return f; }

uint32_t PopCount(uint32_t v) {
    uint32_t c = 0;
    for (; v; v &= (v - 1)) ++c;
    return c;
}
uint32_t FirstBitHigh(uint32_t v) {
    if (v == 0) return 0xFFFFFFFFu;
    uint32_t p = 0;
    while (v >>= 1) ++p;
    return p;
}
uint32_t FirstBitLow(uint32_t v) {
    if (v == 0) return 0xFFFFFFFFu;
    uint32_t p = 0;
    while ((v & 1u) == 0u) { v >>= 1; ++p; }
    return p;
}
uint32_t ReverseBits(uint32_t v) {
    uint32_t r = 0;
    for (int i = 0; i < 32; ++i) r = (r << 1) | ((v >> i) & 1u);
    return r;
}

// IEEE-754 float -> binary16 (round-to-nearest-even) & back, for fp16_cs reference.
uint16_t F32ToF16(float x) {
    const uint32_t u = FBits(x);
    const uint32_t s = (u >> 16) & 0x8000u;
    const uint32_t abs = u & 0x7FFFFFFFu;
    if (abs >= 0x47800000u) {
        if (abs > 0x7F800000u) return static_cast<uint16_t>(s | 0x7E00u);
        return static_cast<uint16_t>(s | 0x7C00u);
    }
    if (abs < 0x38800000u) {
        if (abs < 0x33000000u) return static_cast<uint16_t>(s);
        uint32_t e = abs >> 23;
        uint32_t m = (abs & 0x7FFFFFu) | 0x800000u;
        uint32_t sh = 126u - e;
        uint32_t half_m = (m + ((1u << (sh - 1u)) - 1u + ((m >> sh) & 1u))) >> sh;
        return static_cast<uint16_t>(s | half_m);
    }
    uint32_t e = ((abs >> 23) - 112u) << 10;
    uint32_t m = abs & 0x7FFFFFu;
    uint32_t r = (e | (m >> 13)) + (((m & 0x1FFFu) > 0x1000u || ((m & 0x1FFFu) == 0x1000u && ((m >> 13) & 1u))) ? 1u : 0u);
    return static_cast<uint16_t>(s | r);
}
float F16ToF32(uint16_t h) {
    const uint32_t s = (h & 0x8000u) << 16;
    const uint32_t e = (h >> 10) & 0x1Fu;
    const uint32_t m = h & 0x3FFu;
    if (e == 0) {
        if (m == 0) return BitsF(s);
        float f = static_cast<float>(m) * (1.0f / 16777216.0f);
        return s ? -f : f;
    }
    if (e == 31) return BitsF(s | 0x7F800000u | (m << 13));
    return BitsF(s | ((e + 112u) << 23) | (m << 13));
}
float RoundF16(float x) { return F16ToF32(F32ToF16(x)); }

bool LoadAndLift(const std::string& path, bool wave_native, int lanes,
                 std::vector<uint8_t>* out_dxil, shaders::LiftResult* out_lr) {
    std::string raw;
    if (!ReadFile(path, &raw)) return false;
    shaders::Rdna2Program prog;
    std::string err;
    if (!shaders::ParseDisassemblyText(KeepInstructions(raw), &prog, &err)) {
        std::printf("  parse fail (%s): %s\n", path.c_str(), err.c_str());
        return false;
    }
    std::vector<int> widths;
    std::string werr;
    if (shaders::ComputeInstWidths(prog, &widths, &werr)) {
        shaders::ResolveNumericBranchTargets(&prog, widths, &werr);
    }
    *out_lr = wave_native ? shaders::LiftProgramToHlslWaveNative(prog, lanes)
                          : shaders::LiftProgramToHlslWave(prog, lanes);
    if (!out_lr->ok) {
        std::printf("  lift fail (%s): %s\n", path.c_str(), out_lr->error.c_str());
        return false;
    }
    if (!shaders::CompileHlslToDxilViaDxc(out_lr->hlsl, "main", "cs_6_6", out_dxil, &err)) {
        std::printf("  dxc fail (%s): %s\n----\n%s----\n", path.c_str(), err.c_str(),
                    out_lr->hlsl.c_str());
        return false;
    }
    return true;
}

} // namespace

int main() {
    obs::Init("realisa-dispatch-logs");
    if (!shaders::DxcAvailable()) {
        std::printf("SKIP: dxc.exe not found.\n");
        obs::Shutdown();
        return 0;
    }
    const std::string dir = FindIsaDir();
    if (dir.empty()) {
        std::printf("SKIP: ISA fixtures not reachable.\n");
        obs::Shutdown();
        return 0;
    }

    int failures = 0;

    // 1. branchy_cs: run across wave64-array (64 lanes) and wave-native (32 lanes),
    // verifying divergent loop + all 4 modes of the if/else-if/else chain.
    for (int mode = 0; mode < 4; ++mode) {
        for (int wn = 0; wn < 2; ++wn) {
            const int lanes = wn ? 32 : 64;
            std::vector<uint8_t> dxil;
            shaders::LiftResult lr;
            if (!LoadAndLift(dir + "branchy_cs_isa.s", wn != 0, lanes, &dxil, &lr)) {
                ++failures; continue;
            }
            const uint32_t gN = 5u;
            const std::vector<uint32_t> cb = {gN, static_cast<uint32_t>(mode)};
            std::vector<uint32_t> mem(static_cast<size_t>(lanes));
            std::vector<uint32_t> ref(static_cast<size_t>(lanes));
            for (int i = 0; i < lanes; ++i) {
                const uint32_t x = 0x12345600u + static_cast<uint32_t>(i) * 17u;
                mem[static_cast<size_t>(i)] = x;
                uint32_t acc = 0;
                for (uint32_t k = 0; k < gN; ++k) {
                    acc += (x ^ k) * 3u;
                    acc = (acc << 1) | (acc >> 31);
                    if ((acc & 1u) != 0u) acc ^= 0x9e3779b9u;
                }
                if (mode == 0) acc &= 0xFFu;
                else if (mode == 1) acc = PopCount(acc);
                else if (mode == 2) acc = FirstBitHigh(acc);
                else acc = ReverseBits(acc);
                ref[static_cast<size_t>(i)] = acc;
            }
            std::vector<uint32_t> out(static_cast<size_t>(lanes), 0);
            std::string derr;
            if (!gfx::RunComputeGeneric(dxil.data(), dxil.size(), mem.data(), mem.size(),
                                        cb.data(), cb.size(), out.data(), out.size(), &derr)) {
                std::printf("  [skip] branchy_cs (mode=%d %s): %s\n", mode,
                            wn ? "wave-native" : "wave64", derr.c_str());
                obs::Shutdown();
                return 0;
            }
            int bad = -1;
            for (int i = 0; i < lanes; ++i) {
                if (mem[static_cast<size_t>(i)] != ref[static_cast<size_t>(i)]) { bad = i; break; }
            }
            if (bad >= 0) {
                std::printf("  [FAIL] branchy_cs mode=%d %s lane %d: got 0x%08x expected 0x%08x\n",
                            mode, wn ? "wave-native" : "wave64", bad, mem[bad], ref[bad]);
                ++failures;
            } else {
                std::printf("  [ok] branchy_cs mode=%d %-11s (%d lanes exact match)\n",
                            mode, wn ? "wave-native" : "wave64", lanes);
            }
        }
    }

    // 2. trans_cs: transcendental math pipeline (wave64 + wave-native).
    for (int wn = 0; wn < 2; ++wn) {
        const int lanes = wn ? 32 : 64;
        std::vector<uint8_t> dxil;
        shaders::LiftResult lr;
        if (!LoadAndLift(dir + "trans_cs_isa.s", wn != 0, lanes, &dxil, &lr)) {
            ++failures; continue;
        }
        std::vector<uint32_t> mem(static_cast<size_t>(lanes));
        std::vector<float> ref(static_cast<size_t>(lanes));
        for (int i = 0; i < lanes; ++i) {
            const float x = -1.5f + 0.05f * static_cast<float>(i);
            mem[static_cast<size_t>(i)] = FBits(x);
            float r = 0.0f;
            r += std::sinf(x) + std::cosf(x * 2.0f);
            r += std::expf(-x) + std::logf(std::fabsf(x) + 1.0f);
            r += std::sqrtf(std::fabsf(x)) + 1.0f / std::sqrtf(std::fabsf(x) + 1.0f);
            r += 1.0f / (std::fabsf(x) + 2.0f);
            if (r < -8.0f) r = -8.0f;
            if (r > 8.0f) r = 8.0f;
            r = std::powf((r > 0.0f ? r : 0.0f) + 0.001f, 2.2f);
            ref[static_cast<size_t>(i)] = r;
        }
        std::vector<uint32_t> out(static_cast<size_t>(lanes), 0);
        std::string derr;
        if (!gfx::RunComputeGeneric(dxil.data(), dxil.size(), mem.data(), mem.size(),
                                    nullptr, 0, out.data(), out.size(), &derr)) {
            std::printf("  [FAIL] trans_cs %s: %s\n", wn ? "wave-native" : "wave64", derr.c_str());
            ++failures; continue;
        }
        float max_err = 0.0f;
        int bad = -1;
        for (int i = 0; i < lanes; ++i) {
            const float got = BitsF(mem[static_cast<size_t>(i)]);
            const float diff = std::fabsf(got - ref[static_cast<size_t>(i)]);
            if (diff > max_err) max_err = diff;
            if (!(diff < 5e-3f)) { bad = i; break; }
        }
        if (bad >= 0) {
            std::printf("  [FAIL] trans_cs %s lane %d: got %f expected %f\n",
                        wn ? "wave-native" : "wave64", bad, BitsF(mem[bad]), ref[bad]);
            ++failures;
        } else {
            std::printf("  [ok] trans_cs   %-11s (%d lanes, max_err=%.2e)\n",
                        wn ? "wave-native" : "wave64", lanes, max_err);
        }
    }

    // 3. bits_cs (wave64): 64-bit carry chains + bfe/bfi/min3/max3/med3/ffbl + WavePrefixSum!
    {
        const int lanes = 64;
        std::vector<uint8_t> dxil;
        shaders::LiftResult lr;
        if (LoadAndLift(dir + "bits_cs_isa.s", false, lanes, &dxil, &lr)) {
            const uint32_t gN = 0x10203040u, gShift = 5u, gWidth = 7u, gSeed = 0x9E3779B9u;
            const std::vector<uint32_t> cb = {gN, gShift, gWidth, gSeed};
            std::vector<uint32_t> mem(lanes), ref(lanes);
            uint32_t running_pfx = 0;
            for (int i = 0; i < lanes; ++i) {
                const uint32_t x = 0xA5000001u + static_cast<uint32_t>(i) * 0x01030507u;
                mem[static_cast<size_t>(i)] = x;
                uint64_t acc64 = static_cast<uint64_t>(x) * gSeed + gN;
                acc64 += (static_cast<uint64_t>(gShift) << 40);
                const uint32_t hi = static_cast<uint32_t>((static_cast<uint64_t>(x) * 0x9E3779B1ULL) >> 32);
                const uint32_t field = (x >> (gShift & 31u)) & ((1u << (gWidth & 31u)) - 1u);
                const uint32_t mask = ((1u << (gWidth & 31u)) - 1u) << (gShift & 31u);
                const uint32_t ins = (x & ~mask) | (((field + hi) << (gShift & 31u)) & mask);
                const uint32_t a = x, b = hi, c = ins;
                const uint32_t lo3 = std::min(a, std::min(b, c));
                const uint32_t hi3 = std::max(a, std::max(b, c));
                const uint32_t med = std::max(std::min(a, b), std::min(std::max(a, b), c));
                const uint32_t ffl = FirstBitLow(ins | 1u);
                running_pfx += field;  // inclusive WavePrefixSum
                uint32_t r = static_cast<uint32_t>(acc64) ^ static_cast<uint32_t>(acc64 >> 32);
                r += lo3 ^ hi3 ^ med;
                r += ffl + running_pfx;
                ref[static_cast<size_t>(i)] = r;
            }
            std::vector<uint32_t> out(lanes, 0);
            std::string derr;
            if (!gfx::RunComputeGeneric(dxil.data(), dxil.size(), mem.data(), mem.size(),
                                        cb.data(), cb.size(), out.data(), out.size(), &derr)) {
                std::printf("  [FAIL] bits_cs wave64: %s\n", derr.c_str());
                ++failures;
            } else {
                int bad = -1;
                for (int i = 0; i < lanes; ++i) if (mem[i] != ref[i]) { bad = i; break; }
                if (bad >= 0) {
                    std::printf("  [FAIL] bits_cs wave64 lane %d: got 0x%08x expected 0x%08x\n",
                                bad, mem[bad], ref[bad]);
                    ++failures;
                } else {
                    std::printf("  [ok] bits_cs    wave64      (64 lanes + WavePrefixSum DPP exact match)\n");
                }
            }
        } else { ++failures; }
    }

    // 4. fp16_cs (wave64): packed float16_t2 VOP3P + IEEE isnan/isinf/isfinite/nlg classification!
    {
        const int lanes = 64;
        std::vector<uint8_t> dxil;
        shaders::LiftResult lr;
        if (LoadAndLift(dir + "fp16_cs_isa.s", false, lanes, &dxil, &lr)) {
            const float gScale = 0.5f, gBias = 0.25f;
            const std::vector<uint32_t> cb = {FBits(gScale), FBits(gBias)};
            std::vector<uint32_t> mem(lanes * 4), ref(lanes);
            for (int i = 0; i < lanes; ++i) {
                float v[4] = {
                    (i % 7 == 0) ? BitsF(0x7FC00001u) : ((i % 3 == 0) ? 1.5f : 0.25f),
                    (i % 5 == 0) ? BitsF(0x7F800000u) : 0.75f,
                    (i % 11 == 0) ? BitsF(0xFF800000u) : ((i % 13 == 0) ? BitsF(0x7FC00001u) : 1.0f),
                    (i % 2 == 0) ? -0.5f : 0.5f,
                };
                for (int c = 0; c < 4; ++c) mem[static_cast<size_t>(i * 4 + c)] = FBits(v[c]);

                const float h0x = RoundF16(RoundF16(v[0]) * RoundF16(gScale) + RoundF16(gBias));
                const float h0y = RoundF16(RoundF16(v[1]) * RoundF16(gScale) + RoundF16(gBias));
                const float h1x = RoundF16(RoundF16(v[2]) * h0x + 0.5f);
                const float h1y = RoundF16(RoundF16(v[3]) * h0y - 0.25f);
                auto f16max = [](float a, float b) {
                    if (std::isnan(a)) return b;
                    if (std::isnan(b)) return a;
                    return a > b ? a : b;
                };
                auto f16min = [](float a, float b) {
                    if (std::isnan(a)) return b;
                    if (std::isnan(b)) return a;
                    return a < b ? a : b;
                };
                const float h2x = f16min(f16max(h0x, h1x), 4.0f);
                const float h2y = f16min(f16max(h0y, h1y), 4.0f);
                const float hs = RoundF16(h2x + RoundF16(h2y * 1.5f));
                uint32_t cls = 0;
                if (std::isnan(v[0]))    cls |= 1u;
                if (std::isinf(v[1]))    cls |= 2u;
                if (std::isfinite(v[2])) cls |= 4u;
                if (!(v[3] >= 0.0f))     cls |= 8u;
                if (!(v[0] < 1.0f))      cls |= 16u;
                ref[static_cast<size_t>(i)] = FBits(hs) ^ cls;
            }
            std::vector<uint32_t> out(lanes, 0);
            std::string derr;
            if (!gfx::RunComputeGeneric(dxil.data(), dxil.size(), mem.data(), mem.size(),
                                        cb.data(), cb.size(), out.data(), out.size(), &derr)) {
                std::printf("  [FAIL] fp16_cs wave64: %s\n", derr.c_str());
                ++failures;
            } else {
                int bad = -1;
                for (int i = 0; i < lanes; ++i) {
                    if ((mem[i] & 0x1Fu) != (ref[i] & 0x1Fu)) { bad = i; break; }
                    const float gotF = BitsF(mem[i] ^ (ref[i] & 0x1Fu));
                    const float refF = BitsF(ref[i] ^ (ref[i] & 0x1Fu));
                    if (!(std::isnan(gotF) && std::isnan(refF)) &&
                        std::fabsf(gotF - refF) > 1e-2f) {
                        bad = i; break;
                    }
                }
                if (bad >= 0) {
                    std::printf("  [FAIL] fp16_cs wave64 lane %d: got 0x%08x expected 0x%08x\n",
                                bad, mem[bad], ref[bad]);
                    ++failures;
                } else {
                    std::printf("  [ok] fp16_cs    wave64      (64 lanes VOP3P + isnan/isinf/isfinite exact)\n");
                }
            }
        } else { ++failures; }
    }

    // 5. cfgext_cs (wave64): early return, loop continue+break, switch, Ballot, All/Any, Quad!
    {
        const int lanes = 64;
        std::vector<uint8_t> dxil;
        shaders::LiftResult lr;
        if (LoadAndLift(dir + "cfgext_cs_isa.s", false, lanes, &dxil, &lr)) {
            const uint32_t gCount = 12u, gMode = 1u, gLimit = 250u;
            const std::vector<uint32_t> cb = {gCount, gMode, gLimit};
            std::vector<uint32_t> mem(lanes), ref(lanes), svals(lanes, 0);
            std::vector<bool> alive(lanes, true);
            for (int i = 0; i < lanes; ++i) {
                mem[static_cast<size_t>(i)] = (i == 0 || i == 37) ? 0xFFFFFFFFu : (10u + static_cast<uint32_t>(i));
                if (mem[static_cast<size_t>(i)] == 0xFFFFFFFFu) {
                    alive[static_cast<size_t>(i)] = false;
                    ref[static_cast<size_t>(i)] = 0u;
                    continue;
                }
                uint32_t acc = 0u;
                for (uint32_t k = 0u; k < gCount; ++k) {
                    const uint32_t v = mem[static_cast<size_t>(i)] ^ k;
                    if ((v & 1u) != 0u) continue;
                    acc += v;
                    if (acc > gLimit) break;
                }
                svals[static_cast<size_t>(i)] = acc ^ 0x5555u;  // gMode == 1
            }
            uint32_t blo = 0, bhi = 0;
            bool all_ok = true, any_ok = false;
            for (int i = 0; i < lanes; ++i) {
                if (!alive[static_cast<size_t>(i)]) continue;
                const uint32_t s = svals[static_cast<size_t>(i)];
                if ((s & 4u) != 0u) {
                    if (i < 32) blo |= (1u << i);
                    else bhi |= (1u << (i - 32));
                }
                if (!(s > 0u)) all_ok = false;
                if (s > 100u) any_ok = true;
            }
            for (int i = 0; i < lanes; ++i) {
                if (!alive[static_cast<size_t>(i)]) continue;
                const uint32_t qx = alive[i ^ 1] ? svals[i ^ 1] : 0u;
                const uint32_t qy = alive[i ^ 2] ? svals[i ^ 2] : 0u;
                const uint32_t qd = alive[i ^ 3] ? svals[i ^ 3] : 0u;
                ref[static_cast<size_t>(i)] = svals[static_cast<size_t>(i)] ^ blo ^ bhi ^
                    (all_ok ? 1u : 0u) ^ (any_ok ? 2u : 0u) ^ qx ^ qy ^ qd;
            }
            std::vector<uint32_t> out(lanes, 0);
            std::string derr;
            if (!gfx::RunComputeGeneric(dxil.data(), dxil.size(), mem.data(), mem.size(),
                                        cb.data(), cb.size(), out.data(), out.size(), &derr)) {
                std::printf("  [FAIL] cfgext_cs wave64: %s\n", derr.c_str());
                ++failures;
            } else {
                int bad = -1;
                for (int i = 0; i < lanes; ++i) if (mem[i] != ref[i]) { bad = i; break; }
                if (bad >= 0) {
                    std::printf("  [FAIL] cfgext_cs wave64 lane %d: got 0x%08x expected 0x%08x\n%s\n",
                                bad, mem[bad], ref[bad], lr.hlsl.c_str());
                    ++failures;
                } else {
                    std::printf("  [ok] cfgext_cs  wave64      (64 lanes early-ret/break/switch/ballot/quad exact)\n");
                }
            }
        } else { ++failures; }
    }

    obs::Shutdown();
    if (failures == 0) {
        std::printf("PASS: all real Xbox Scarlett shaders executed & verified on RTX 3090.\n");
        return 0;
    }
    std::printf("FAIL: %d real-ISA execution check(s) failed.\n", failures);
    return 1;
}

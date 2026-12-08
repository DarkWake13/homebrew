// shaders/dxc_compiler.cpp — see dxc_compiler.h. Shells out to dxc.exe.
#define _CRT_SECURE_NO_WARNINGS  // std::getenv
#include "shaders/dxc_compiler.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

namespace shaders {
namespace {

bool FileExists(const std::string& p) {
    std::ifstream f(p);
    return f.good();
}

bool RunCapture(const std::string& cmd, std::string* out) {
    const std::string full = "\"" + cmd + " 2>&1\"";
    FILE* pipe = _popen(full.c_str(), "r");
    if (!pipe) {
        return false;
    }
    std::array<char, 512> buf{};
    std::string acc;
    while (fgets(buf.data(), static_cast<int>(buf.size()), pipe)) {
        acc += buf.data();
    }
    _pclose(pipe);
    if (out) {
        *out = acc;
    }
    return true;
}

std::string TempFile(const char* ext) {
    namespace fs = std::filesystem;
    static int ctr = 0;
    return (fs::temp_directory_path() / ("xbsx_dxc_" + std::to_string(++ctr) + ext)).string();
}

} // namespace

std::string FindDxc(std::string* from) {
    namespace fs = std::filesystem;
    std::error_code ec;

    if (const char* env = std::getenv("XBSX_DXC")) {
        if (FileExists(env)) {
            if (from) *from = "env:XBSX_DXC";
            return env;
        }
    }

    const fs::path kits = "C:\\Program Files (x86)\\Windows Kits\\10\\bin";
    std::string best;
    if (fs::exists(kits, ec)) {
        for (const auto& e : fs::directory_iterator(kits, ec)) {
            if (!e.is_directory()) {
                continue;
            }
            const auto cand = e.path() / "x64" / "dxc.exe";
            if (FileExists(cand.string()) && cand.string() > best) {
                best = cand.string();
            }
        }
    }
    if (!best.empty()) {
        if (from) *from = "windows-sdk";
        return best;
    }

    std::string out;
    if (RunCapture("where dxc", &out)) {
        std::istringstream is(out);
        std::string line;
        if (std::getline(is, line)) {
            while (!line.empty() &&
                   (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            if (!line.empty() && FileExists(line)) {
                if (from) *from = "PATH";
                return line;
            }
        }
    }
    if (from) *from = "";
    return "";
}

bool CompileHlslToDxilViaDxc(const std::string& hlsl, const std::string& entry,
                             const std::string& target,
                             std::vector<uint8_t>* dxil, std::string* error) {
    const std::string dxc = FindDxc();
    if (dxc.empty()) {
        if (error) *error = "dxc.exe not found";
        return false;
    }
    const std::string in = TempFile(".hlsl");
    const std::string out = TempFile(".dxo");
    {
        std::ofstream f(in);
        f << hlsl;
    }
    const std::string cmd =
        "\"" + dxc + "\" -T " + target + " -E " + entry + " -Fo \"" + out + "\" \"" + in + "\"";
    std::string log;
    const bool launched = RunCapture(cmd, &log);

    std::vector<uint8_t> blob;
    const bool okfile = FileExists(out);
    if (okfile) {
        std::ifstream f(out, std::ios::binary);
        blob.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    std::error_code ec;
    std::filesystem::remove(in, ec);
    std::filesystem::remove(out, ec);

    if (!launched) {
        if (error) *error = "failed to launch dxc";
        return false;
    }
    if (!okfile || blob.empty()) {
        if (error) *error = "dxc produced no output: " + log;
        return false;
    }
    // DXIL ships inside a DXBC container (FourCC 'DXBC').
    if (blob.size() < 4 || blob[0] != 'D' || blob[1] != 'X' || blob[2] != 'B' || blob[3] != 'C') {
        if (error) *error = "output is not a DXBC/DXIL container";
        return false;
    }
    if (dxil) *dxil = std::move(blob);
    return true;
}

} // namespace shaders

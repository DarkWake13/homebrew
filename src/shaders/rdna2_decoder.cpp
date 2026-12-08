// shaders/rdna2_decoder.cpp — see rdna2_decoder.h.
// Shells out to llvm-mc. Compiles with or without LLVM present; the functions
// report "llvm-mc not found" until the tool is installed.
#define _CRT_SECURE_NO_WARNINGS  // std::getenv
#include "shaders/rdna2_decoder.h"

#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace shaders {
namespace {

bool FileExists(const std::string& p) {
    std::ifstream f(p);
    return f.good();
}

// Run a command line and capture stdout+stderr. false if the process could not
// be launched. The whole command is wrapped in quotes for cmd.exe (_popen).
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
    const auto p = fs::temp_directory_path() /
                   ("xbsx_rdna2_" + std::to_string(++ctr) + ext);
    return p.string();
}

std::string Hexify(const std::vector<uint8_t>& b) {
    static const char* d = "0123456789abcdef";
    std::ostringstream os;
    for (size_t i = 0; i < b.size(); ++i) {
        if (i) {
            os << ",";
        }
        os << "0x" << d[b[i] >> 4] << d[b[i] & 0xf];
    }
    return os.str();
}

} // namespace

std::string FindLlvmMc(std::string* from) {
    namespace fs = std::filesystem;
    std::error_code ec;

    // 1. Explicit override wins.
    if (const char* env = std::getenv("XBSX_LLVM_MC")) {
        if (FileExists(env)) {
            if (from) *from = "env:XBSX_LLVM_MC";
            return env;
        }
    }

    // 2. AMD ROCm / HIP SDK — this is the build that HAS the AMDGPU backend
    //    (see memory llvm-windows-no-amdgpu). Prefer it; pick the highest version.
    {
        const fs::path rocm = "C:\\Program Files\\AMD\\ROCm";
        std::string best;
        if (fs::exists(rocm, ec)) {
            for (const auto& e : fs::directory_iterator(rocm, ec)) {
                if (!e.is_directory()) {
                    continue;
                }
                const auto cand = e.path() / "bin" / "llvm-mc.exe";
                if (FileExists(cand.string()) && cand.string() > best) {
                    best = cand.string();
                }
            }
        }
        if (!best.empty()) {
            if (from) *from = "rocm";
            return best;
        }
    }

    // 3. Stock LLVM.org install — WARNING: the Windows release lacks AMDGPU, so
    //    this is a last resort that will fail on gfx1030 (kept for completeness).
    const std::string dflt = "C:\\Program Files\\LLVM\\bin\\llvm-mc.exe";
    if (FileExists(dflt)) {
        if (from) *from = "llvm-default-dir(may lack amdgpu)";
        return dflt;
    }

    // 4. PATH.
    std::string out;
    if (RunCapture("where llvm-mc", &out)) {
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

bool DisassembleGfx1030(const std::vector<uint8_t>& bytes,
                        std::string* out_asm, std::string* error) {
    const std::string mc = FindLlvmMc();
    if (mc.empty()) {
        if (error) *error = "llvm-mc not found";
        return false;
    }
    const std::string in = TempFile(".txt");
    {
        std::ofstream f(in);
        f << Hexify(bytes) << "\n";
    }
    std::string out;
    const std::string cmd =
        "\"" + mc + "\" --disassemble -triple=amdgcn -mcpu=gfx1030 \"" + in + "\"";
    const bool launched = RunCapture(cmd, &out);
    std::error_code ec;
    std::filesystem::remove(in, ec);
    if (!launched) {
        if (error) *error = "failed to launch llvm-mc";
        return false;
    }
    if (out_asm) *out_asm = out;
    return true;
}

bool EncodeGfx1030(const std::string& asm_line,
                   std::vector<uint8_t>* out_bytes, std::string* error) {
    const std::string mc = FindLlvmMc();
    if (mc.empty()) {
        if (error) *error = "llvm-mc not found";
        return false;
    }
    const std::string in = TempFile(".s");
    {
        std::ofstream f(in);
        f << asm_line << "\n";
    }
    std::string out;
    const std::string cmd =
        "\"" + mc + "\" -triple=amdgcn -mcpu=gfx1030 --show-encoding \"" + in + "\"";
    const bool launched = RunCapture(cmd, &out);
    std::error_code ec;
    std::filesystem::remove(in, ec);
    if (!launched) {
        if (error) *error = "failed to launch llvm-mc";
        return false;
    }
    // Parse the "encoding: [0x..,0x..,...]" comment llvm-mc appends.
    const std::string marker = "encoding: [";
    const auto pos = out.find(marker);
    if (pos == std::string::npos) {
        if (error) *error = "no encoding in llvm-mc output: " + out;
        return false;
    }
    const auto start = pos + marker.size();
    const auto end = out.find(']', start);
    if (end == std::string::npos) {
        if (error) *error = "malformed encoding";
        return false;
    }
    const std::string body = out.substr(start, end - start);
    std::vector<uint8_t> parsed;
    std::istringstream is(body);
    std::string tok;
    while (std::getline(is, tok, ',')) {
        const auto h = tok.find("0x");
        if (h == std::string::npos) {
            continue;
        }
        parsed.push_back(static_cast<uint8_t>(std::stoul(tok.substr(h + 2, 2), nullptr, 16)));
    }
    if (parsed.empty()) {
        if (error) *error = "no bytes parsed from: " + body;
        return false;
    }
    if (out_bytes) *out_bytes = parsed;
    return true;
}

namespace {

std::string Trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) {
        return "";
    }
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

} // namespace

bool IsBranchMnemonic(const std::string& m) {
    return m == "s_branch" || m.rfind("s_cbranch_", 0) == 0;
}

bool ParseDisassemblyText(const std::string& text, Rdna2Program* out,
                          std::string* error) {
    Rdna2Program prog;
    std::istringstream is(text);
    std::string line;
    std::string pending_label;  // a label line applies to the NEXT instruction
    while (std::getline(is, line)) {
        std::string t = Trim(line);
        if (t.empty() || t[0] == '.' || t[0] == ';') {
            continue;  // blank / assembler directive / comment
        }
        if (t.back() == ':') {
            pending_label = Trim(t.substr(0, t.size() - 1));  // "foo:" -> "foo"
            continue;
        }
        // Drop any trailing "; ..." comment (e.g. --show-encoding leftovers).
        const auto cpos = t.find(" ;");
        if (cpos != std::string::npos) {
            t = Trim(t.substr(0, cpos));
        }
        if (t.empty()) {
            continue;
        }
        Rdna2Inst inst;
        inst.text = t;
        const auto sp = t.find_first_of(" \t");
        if (sp == std::string::npos) {
            inst.mnemonic = t;  // operand-less (e.g. s_endpgm)
        } else {
            inst.mnemonic = t.substr(0, sp);
            std::istringstream os(t.substr(sp + 1));
            std::string tok;
            while (std::getline(os, tok, ',')) {
                const std::string op = Trim(tok);
                if (!op.empty()) {
                    inst.operands.push_back(op);
                }
            }
        }
        // Attach any pending label, and record branch structure.
        inst.label = pending_label;
        pending_label.clear();
        if (IsBranchMnemonic(inst.mnemonic) && !inst.operands.empty()) {
            inst.is_branch = true;
            // The target label is the last operand's first token (s_cbranch_scc0
            // takes only the label; s_branch likewise — strip any trailing modifier).
            const std::string& last = inst.operands.back();
            const auto sp2 = last.find_first_of(" \t");
            inst.branch_target = (sp2 == std::string::npos) ? last : last.substr(0, sp2);
        }
        prog.insts.push_back(std::move(inst));
    }
    if (prog.insts.empty()) {
        if (error) *error = "no instructions parsed from disassembly";
        return false;
    }
    if (out) {
        *out = std::move(prog);
    }
    return true;
}

bool DisassembleToProgram(const std::vector<uint8_t>& bytes,
                          Rdna2Program* out, std::string* error) {
    std::string text;
    if (!DisassembleGfx1030(bytes, &text, error)) {
        return false;
    }
    return ParseDisassemblyText(text, out, error);
}

bool AssembleProgramGfx1030(const std::string& asm_text,
                            std::vector<uint8_t>* out_bytes, std::string* error) {
    const std::string mc = FindLlvmMc();
    if (mc.empty()) {
        if (error) *error = "llvm-mc not found";
        return false;
    }
    const std::string in = TempFile(".s");
    {
        std::ofstream f(in);
        f << asm_text << "\n";
    }
    std::string out;
    const std::string cmd =
        "\"" + mc + "\" -triple=amdgcn -mcpu=gfx1030 --show-encoding \"" + in + "\"";
    const bool launched = RunCapture(cmd, &out);
    std::error_code ec;
    std::filesystem::remove(in, ec);
    if (!launched) {
        if (error) *error = "failed to launch llvm-mc";
        return false;
    }
    // Concatenate the bytes of every `encoding: [0x..,...]` comment, in order.
    std::vector<uint8_t> bytes;
    const std::string marker = "encoding: [";
    size_t pos = 0;
    while ((pos = out.find(marker, pos)) != std::string::npos) {
        const auto start = pos + marker.size();
        const auto end = out.find(']', start);
        if (end == std::string::npos) break;
        const std::string body = out.substr(start, end - start);
        std::istringstream is(body);
        std::string tok;
        while (std::getline(is, tok, ',')) {
            const auto h = tok.find("0x");
            if (h != std::string::npos) {
                bytes.push_back(static_cast<uint8_t>(std::stoul(tok.substr(h + 2, 2), nullptr, 16)));
            }
        }
        pos = end + 1;
    }
    if (bytes.empty()) {
        if (error) *error = "no encoding bytes assembled (llvm-mc said: " + out + ")";
        return false;
    }
    if (out_bytes) *out_bytes = std::move(bytes);
    return true;
}

bool DisassembleToProgramWithCfg(const std::vector<uint8_t>& bytes, Rdna2Program* out,
                                 std::string* error, int* unresolved) {
    Rdna2Program prog;
    if (!DisassembleToProgram(bytes, &prog, error)) {
        return false;  // disassembly failure is fatal
    }
    // Resolve numeric branch targets to labels so the structurizer can consume them.
    // A failure to recover widths (e.g. no llvm-mc) is non-fatal: return the program
    // with branches left numeric rather than refusing the whole decode.
    std::vector<int> widths;
    std::string werr;
    if (ComputeInstWidths(prog, &widths, &werr)) {
        const int u = ResolveNumericBranchTargets(&prog, widths, &werr);
        if (unresolved) *unresolved = u;
    } else if (unresolved) {
        *unresolved = -1;
    }
    if (out) *out = std::move(prog);
    return true;
}

bool ComputeInstWidths(const Rdna2Program& prog, std::vector<int>* out_widths,
                       std::string* error) {
    if (prog.insts.empty()) {
        if (error) *error = "empty program";
        return false;
    }
    const std::string mc = FindLlvmMc();
    if (mc.empty()) {
        if (error) *error = "llvm-mc not found";
        return false;
    }
    // Re-assemble every instruction line and read back its encoding bytes.
    const std::string in = TempFile(".s");
    {
        std::ofstream f(in);
        for (const auto& inst : prog.insts) {
            f << inst.text << "\n";
        }
    }
    std::string out;
    const std::string cmd =
        "\"" + mc + "\" -triple=amdgcn -mcpu=gfx1030 --show-encoding \"" + in + "\"";
    const bool launched = RunCapture(cmd, &out);
    std::error_code ec;
    std::filesystem::remove(in, ec);
    if (!launched) {
        if (error) *error = "failed to launch llvm-mc";
        return false;
    }
    // Each instruction emits one `encoding: [0x..,0x..,...]` — the byte count is
    // the width. Walk them in order; the Nth marker is insts[N].
    std::vector<int> widths;
    const std::string marker = "encoding: [";
    size_t pos = 0;
    while ((pos = out.find(marker, pos)) != std::string::npos) {
        const auto start = pos + marker.size();
        const auto end = out.find(']', start);
        if (end == std::string::npos) {
            break;
        }
        const std::string body = out.substr(start, end - start);
        int nbytes = 0;
        std::istringstream is(body);
        std::string tok;
        while (std::getline(is, tok, ',')) {
            if (tok.find("0x") != std::string::npos) ++nbytes;
        }
        widths.push_back(nbytes);
        pos = end + 1;
    }
    if (widths.size() != prog.insts.size()) {
        // An individual assembly line error (e.g. an unprintable container-header
        // artifact) suppresses that line's `encoding: [...]` without halting llvm-mc.
        // Recover 1:1 alignment by checking `<file>:<line>:<col>: error:` lines and
        // substituting a conservative RDNA2 encoding width for the skipped lines.
        std::vector<bool> errored(prog.insts.size(), false);
        size_t err_count = 0;
        std::istringstream es(out);
        std::string eline;
        while (std::getline(es, eline)) {
            const auto ep = eline.find(": error:");
            if (ep == std::string::npos) continue;
            const auto col2 = eline.rfind(':', ep - 1);
            if (col2 == std::string::npos || col2 == 0) continue;
            const auto col1 = eline.rfind(':', col2 - 1);
            if (col1 == std::string::npos) continue;
            const long ln = std::strtol(eline.c_str() + col1 + 1, nullptr, 10);
            if (ln >= 1 && static_cast<size_t>(ln) <= prog.insts.size()) {
                const size_t idx = static_cast<size_t>(ln - 1);
                if (!errored[idx]) {
                    errored[idx] = true;
                    ++err_count;
                }
            }
        }
        if (widths.size() + err_count == prog.insts.size()) {
            std::vector<int> aligned(prog.insts.size(), 4);
            size_t wi = 0;
            for (size_t i = 0; i < prog.insts.size(); ++i) {
                if (errored[i]) {
                    const std::string& t = prog.insts[i].text;
                    const bool is8 = (t.find("_e64") != std::string::npos ||
                                      t.find("_sdwa") != std::string::npos ||
                                      t.find("_dpp") != std::string::npos ||
                                      t.find("s_load") != std::string::npos ||
                                      t.find("s_buffer_load") != std::string::npos ||
                                      t.find("buffer_") != std::string::npos ||
                                      t.find("global_") != std::string::npos ||
                                      t.find("flat_") != std::string::npos ||
                                      t.find("image_") != std::string::npos ||
                                      t.find("ds_") != std::string::npos);
                    aligned[i] = is8 ? 8 : 4;
                } else {
                    aligned[i] = widths[wi++];
                }
            }
            if (out_widths) *out_widths = std::move(aligned);
            return true;
        }
        if (error) {
            *error = "width/instruction count mismatch: " + std::to_string(widths.size()) +
                     " encodings vs " + std::to_string(prog.insts.size()) + " instructions";
        }
        return false;
    }
    if (out_widths) *out_widths = std::move(widths);
    return true;
}

int ResolveNumericBranchTargets(Rdna2Program* prog, const std::vector<int>& widths,
                                std::string* error) {
    if (!prog) {
        if (error) *error = "null program";
        return -1;
    }
    if (widths.size() != prog->insts.size()) {
        if (error) *error = "widths size does not match instruction count";
        return -1;
    }
    auto& insts = prog->insts;
    const size_t n = insts.size();
    // Byte PC of each instruction (prefix-sum of widths).
    std::vector<long long> pc(n);
    long long acc = 0;
    for (size_t i = 0; i < n; ++i) {
        pc[i] = acc;
        acc += widths[i];
    }
    // Byte offset -> instruction index.
    std::unordered_map<long long, size_t> at;
    at.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        at[pc[i]] = i;
    }
    auto is_decimal = [](const std::string& s) {
        if (s.empty()) return false;
        for (char c : s) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        }
        return true;
    };
    int unresolved = 0;
    for (size_t i = 0; i < n; ++i) {
        Rdna2Inst& in = insts[i];
        if (!in.is_branch || !is_decimal(in.branch_target)) {
            continue;  // straight-line, or an already-label target
        }
        long simm = std::strtol(in.branch_target.c_str(), nullptr, 10) & 0xffff;
        if (simm >= 0x8000) simm -= 0x10000;  // sign-extend the 16-bit distance
        const long long target = pc[i] + widths[i] + static_cast<long long>(simm) * 4;
        const auto it = at.find(target);
        if (it == at.end()) {
            ++unresolved;  // lands mid-instruction or outside the program; leave as-is
            continue;
        }
        const size_t j = it->second;
        if (insts[j].label.empty()) {
            insts[j].label = "_bb" + std::to_string(j);
        }
        in.branch_target = insts[j].label;
    }
    return unresolved;
}

} // namespace shaders

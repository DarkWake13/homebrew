// shaders/shader_lifter.cpp — see shader_lifter.h. FIRST SLICE lift.
// Conservative rule: an instruction is only translated when every operand can be
// rendered to VALID HLSL (registers, or integer literals where an int is legal).
// Anything else becomes `// UNHANDLED` and bumps the counter — never emit HLSL
// that won't compile.
#include "shaders/shader_lifter.h"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>

namespace shaders {
namespace {

bool IsReg(const std::string& t) {
    if (t.size() < 2 || (t[0] != 'v' && t[0] != 's')) {
        return false;
    }
    for (size_t i = 1; i < t.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) {
            return false;
        }
    }
    return true;
}

bool IsVgpr(const std::string& t) { return IsReg(t) && t[0] == 'v'; }
bool IsSgpr(const std::string& t) { return IsReg(t) && t[0] == 's'; }

bool IsIntLit(const std::string& t) {
    if (t.empty()) {
        return false;
    }
    size_t i = 0;
    if (t[i] == '-' || t[i] == '+') {
        ++i;
    }
    if (t.compare(i, 2, "0x") == 0 || t.compare(i, 2, "0X") == 0) {
        if (i + 2 >= t.size()) {
            return false;
        }
        for (size_t k = i + 2; k < t.size(); ++k) {
            if (!std::isxdigit(static_cast<unsigned char>(t[k]))) {
                return false;
            }
        }
        return true;
    }
    if (i >= t.size()) {
        return false;
    }
    for (size_t k = i; k < t.size(); ++k) {
        if (!std::isdigit(static_cast<unsigned char>(t[k]))) {
            return false;
        }
    }
    return true;
}

// Decimal float inline-constant as llvm-mc prints it: optional sign, digits, a '.',
// digits, optional exponent (e.g. "1.0", "-0.5", "0.15915494", "1.5e-01"). Hex/int
// bit-pattern literals are IsIntLit; this covers the decimal-float form IsIntLit rejects.
bool IsFloatLit(const std::string& t) {
    if (t.empty()) return false;
    size_t i = 0;
    if (t[i] == '-' || t[i] == '+') ++i;
    bool dot = false, digit = false;
    for (; i < t.size(); ++i) {
        const char c = t[i];
        if (std::isdigit(static_cast<unsigned char>(c))) { digit = true; }
        else if (c == '.') { if (dot) return false; dot = true; }
        else if (c == 'e' || c == 'E') {                       // exponent tail
            if (!digit) return false;
            ++i; if (i < t.size() && (t[i] == '-' || t[i] == '+')) ++i;
            bool edig = false;
            for (; i < t.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
                edig = true;
            }
            return edig && dot;
        } else return false;
    }
    return dot && digit;
}

// A float source operand: a register (holds an asuint bit-pattern), a hex/int
// bit-pattern literal, or a decimal float inline constant. asfloat() does the right
// thing for all three (reinterpret for the first two; identity for a decimal float).
bool IsFloatSrc(const std::string& t) { return IsReg(t) || IsIntLit(t) || IsFloatLit(t); }

bool IsRegOrInt(const std::string& t) { return IsReg(t) || IsIntLit(t); }

// VOP3 output modifiers (`clamp`, `mul:2`, `div:2`) are printed by llvm-mc space-separated
// after the last operand, so a comma-split leaves them glued to the final operand token
// (e.g. "v14 clamp"). Return the bare operand and, via *clamp, whether `clamp` was present.
std::string BaseOperand(const std::string& tok, bool* clamp) {
    const size_t sp = tok.find_first_of(" \t");
    if (sp == std::string::npos) return tok;
    if (clamp && tok.find("clamp", sp) != std::string::npos) *clamp = true;
    return tok.substr(0, sp);
}

// A float source with optional RDNA source modifiers: a leading '-' (negate) and/or
// '|...|' (abs), e.g. "-v12", "|s4|", "-|v3|". Returns the HLSL float expression (already
// asfloat'd, with modifiers applied), or "" if the base is not a usable float source.
// `rend` maps a bare register/literal token (e.g. `v1` -> `v1[L]` in array-sim wave mode).
template <typename RendFn>
std::string FloatModWith(const std::string& tok, RendFn rend) {
    std::string t = tok;
    bool neg = false, abs = false;
    // llvm-mc prints modifiers either as a '-' prefix / '|..|' or as function-style
    // wrappers neg(...) / abs(...), possibly nested (e.g. "neg(0xc1000000)").
    for (bool changed = true; changed;) {
        changed = false;
        if (t.rfind("neg(", 0) == 0 && !t.empty() && t.back() == ')') {
            neg = !neg; t = t.substr(4, t.size() - 5); changed = true;
        } else if (t.rfind("abs(", 0) == 0 && !t.empty() && t.back() == ')') {
            abs = true; t = t.substr(4, t.size() - 5); changed = true;
        }
    }
    if (!t.empty() && t[0] == '-') { neg = !neg; t.erase(0, 1); }
    if (t.size() >= 2 && t.front() == '|' && t.back() == '|') { abs = true; t = t.substr(1, t.size() - 2); }
    if (!IsFloatSrc(t)) return "";
    std::string e = IsFloatLit(t) ? t : ("asfloat(" + rend(t) + ")");
    if (abs) e = "abs(" + e + ")";
    if (neg) e = "-" + e;
    return e;
}

std::string FloatMod(const std::string& tok) {
    return FloatModWith(tok, [](const std::string& t) { return t; });
}

// Parse a 16-bit half-float source with optional - / |..| / neg(...) / abs(...) modifiers.
template <typename RendFn>
std::string HalfModWith(const std::string& tok, int hi_sel, RendFn rend) {
    std::string t = tok;
    bool neg = false, abs = false;
    for (bool changed = true; changed;) {
        changed = false;
        if (t.rfind("neg(", 0) == 0 && !t.empty() && t.back() == ')') {
            neg = !neg; t = t.substr(4, t.size() - 5); changed = true;
        } else if (t.rfind("abs(", 0) == 0 && !t.empty() && t.back() == ')') {
            abs = true; t = t.substr(4, t.size() - 5); changed = true;
        }
    }
    if (!t.empty() && t[0] == '-') { neg = !neg; t.erase(0, 1); }
    if (t.size() >= 2 && t.front() == '|' && t.back() == '|') { abs = true; t = t.substr(1, t.size() - 2); }
    std::string e;
    if (IsFloatLit(t)) e = t;
    else if (IsRegOrInt(t)) {
        const std::string r = rend(t);
        e = hi_sel ? ("f16tof32((" + r + ") >> 16)") : ("f16tof32((" + r + ") & 0xFFFFu)");
    } else return "";
    if (abs) e = "abs(" + e + ")";
    if (neg) e = "-" + e;
    return e;
}

// Expand a 32-bit RDNA2 integer literal/inline constant to 64 bits ({lo, hi}).
// Negative inline constants (-16..-1) sign-extend to 64 bits; positive inline
// constants and 32-bit hex literals zero-extend for bitwise _b64 operations.
void ParseImm64(const std::string& tok, uint32_t* lo, uint32_t* hi) {
    uint64_t v = 0;
    if (!tok.empty() && tok[0] == '-') {
        v = static_cast<uint64_t>(std::strtoll(tok.c_str(), nullptr, 0));
    } else {
        v = static_cast<uint64_t>(std::strtoull(tok.c_str(), nullptr, 0));
    }
    *lo = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
    *hi = static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL);
}

// Strip the VOP encoding-size suffix llvm-mc prints (`_e32` / `_e64`) so a single
// table entry covers both encodings of the same operation.
std::string BaseMnemonic(const std::string& m) {
    for (const char* suf : {"_e32", "_e64"}) {
        const size_t n = std::strlen(suf);
        if (m.size() > n && m.compare(m.size() - n, n, suf) == 0) {
            return m.substr(0, m.size() - n);
        }
    }
    return m;
}

// Opcode tables (gfx10/RDNA2 base mnemonics, after BaseMnemonic normalization).
const std::set<std::string> kCopy2 = {"v_mov_b32", "s_mov_b32"};
const std::set<std::string> kNoOps = {"s_waitcnt",    "s_nop",         "s_clause",
                                      "s_delay_alu",  "s_waitcnt_vscnt", "s_sendmsg",
                                      "s_barrier",    "s_inst_prefetch"};
// dst = a OP b, as uint.
const std::unordered_map<std::string, const char*> kIntBin = {
    {"v_add_nc_u32", "+"}, {"v_sub_nc_u32", "-"}, {"v_mul_lo_u32", "*"},
    {"v_and_b32", "&"},    {"v_or_b32", "|"},     {"v_xor_b32", "^"},
    {"s_add_u32", "+"},    {"s_sub_u32", "-"},    {"s_mul_i32", "*"},
    {"s_add_i32", "+"},    {"s_sub_i32", "-"},
    {"s_and_b32", "&"},    {"s_or_b32", "|"},     {"s_xor_b32", "^"},
};
// dst = asuint(asfloat(a) OP asfloat(b)).
const std::unordered_map<std::string, const char*> kFloatBin = {
    {"v_add_f32", "+"}, {"v_mul_f32", "*"}, {"v_sub_f32", "-"},
};
// "rev" shifts: dst = src1 OP (src0 & 31).
const std::unordered_map<std::string, const char*> kShiftRev = {
    {"v_lshlrev_b32", "<<"}, {"v_lshrrev_b32", ">>"},
};
// dst = FN(a, b), unsigned integer min/max.
const std::unordered_map<std::string, const char*> kMinMaxU = {
    {"v_min_u32", "min"}, {"v_max_u32", "max"},
    {"s_min_u32", "min"}, {"s_max_u32", "max"},
};
// dst = asuint(FN(asint(a), asint(b))), signed integer min/max.
const std::unordered_map<std::string, const char*> kMinMaxS = {
    {"v_min_i32", "min"}, {"v_max_i32", "max"},
    {"s_min_i32", "min"}, {"s_max_i32", "max"},
};
// dst = asuint(FN(asfloat(a))), single-operand float intrinsics.
// Note: RDNA2 v_sin_f32 / v_cos_f32 take input in normalized cycles (radians = 2*pi*src).
const std::unordered_map<std::string, const char*> kFloatUnary = {
    {"v_rcp_f32", "rcp"},     {"v_sqrt_f32", "sqrt"},   {"v_rsq_f32", "rsqrt"},
    {"v_floor_f32", "floor"}, {"v_ceil_f32", "ceil"},   {"v_trunc_f32", "trunc"},
    {"v_fract_f32", "frac"},  {"v_sin_f32", "sin"},     {"v_cos_f32", "cos"},
    {"v_exp_f32", "exp2"},    {"v_log_f32", "log2"},    {"v_rndne_f32", "round"},
};
std::string BuildFloatUnaryRhs(const std::string& nm, const char* fn,
                               const std::string& a, bool clamp) {
    const std::string arg = (nm == "v_sin_f32" || nm == "v_cos_f32")
                                ? ("6.2831853f * (" + a + ")")
                                : a;
    std::string rhs = std::string(fn) + "(" + arg + ")";
    if (clamp) rhs = "saturate(" + rhs + ")";
    return rhs;
}
// dst = asuint(asfloat(a) * asfloat(b) + asfloat(c)), fused multiply-add.
const std::set<std::string> kFloatFma = {"v_fma_f32", "v_mad_f32"};
// dst = FN(a), single-operand integer bit intrinsics.
// Note: RDNA2 v_ffbh_u32 / s_flbit_i32_b32 count leading zeros from MSB (31 - firstbithigh,
// or 0xFFFFFFFF if 0), NOT SM6 firstbithigh's LSB bit index!
const std::unordered_map<std::string, const char*> kIntUnaryFn = {
    {"v_ffbh_u32", "clz"},          {"v_ffbl_b32", "firstbitlow"},
    {"s_ff1_i32_b32", "firstbitlow"}, {"s_flbit_i32_b32", "clz"},
    {"s_bcnt1_i32_b32", "countbits"}, {"v_bfrev_b32", "reversebits"},
};
std::string BuildIntUnaryExpr(const char* fn, const std::string& src) {
    if (std::strcmp(fn, "clz") == 0) {
        return "((" + src + ") == 0u ? 0xFFFFFFFFu : (31u - firstbithigh(" + src + ")))";
    }
    return std::string(fn) + "(" + src + ")";
}
// 3-input min/max/median, by domain (unsigned / signed / float).
const std::unordered_map<std::string, const char*> k3U = {
    {"v_min3_u32", "min"}, {"v_max3_u32", "max"}, {"v_med3_u32", "med"},
};
const std::unordered_map<std::string, const char*> k3I = {
    {"v_min3_i32", "min"}, {"v_max3_i32", "max"}, {"v_med3_i32", "med"},
};
const std::unordered_map<std::string, const char*> k3F = {
    {"v_min3_f32", "min"}, {"v_max3_f32", "max"}, {"v_med3_f32", "med"},
};
// 2-input float min/max: dst = asuint(FN(asfloat(a), asfloat(b))).
const std::unordered_map<std::string, const char*> kFloatMinMax = {
    {"v_min_f32", "min"}, {"v_max_f32", "max"},
};

// Build the HLSL for a 3-input min/max/median over already-cast operands.
std::string Ternary(const std::string& kind, const std::string& a,
                    const std::string& b, const std::string& c) {
    if (kind == std::string("min")) return "min(min(" + a + ", " + b + "), " + c + ")";
    if (kind == std::string("max")) return "max(max(" + a + ", " + b + "), " + c + ")";
    // median of three: max(min(a,b), min(max(a,b), c))
    return "max(min(" + a + ", " + b + "), min(max(" + a + ", " + b + "), " + c + "))";
}

// Plain (non-rev) logical scalar shifts: dst = src OP (amt & 31).
const std::unordered_map<std::string, const char*> kShift = {
    {"s_lshl_b32", "<<"}, {"s_lshr_b32", ">>"},
};
// 3-input integer combine ops: dst = f(a, b, c).
const std::unordered_map<std::string, const char*> k3Bit = {
    {"v_or3_b32", "or3"},        {"v_xor3_b32", "xor3"},   {"v_and_or_b32", "and_or"},
    {"v_lshl_or_b32", "lshl_or"}, {"v_add3_u32", "add3"},  {"v_lshl_add_u32", "lshl_add"},
    {"v_add_lshl_u32", "add_lshl"},
};

std::string ThreeBit(const std::string& k, const std::string& a, const std::string& b,
                     const std::string& c) {
    if (k == std::string("or3"))      return a + " | " + b + " | " + c;
    if (k == std::string("xor3"))     return a + " ^ " + b + " ^ " + c;
    if (k == std::string("and_or"))   return "(" + a + " & " + b + ") | " + c;
    if (k == std::string("add3"))     return a + " + " + b + " + " + c;
    if (k == std::string("lshl_or"))  return "(" + a + " << (" + b + " & 31u)) | " + c;
    if (k == std::string("add_lshl")) return "((" + a + " + " + b + ") << (" + c + " & 31u))";
    /* lshl_add */                    return "(" + a + " << (" + b + " & 31u)) + " + c;
}

// Non-returning LDS atomics -> HLSL groupshared Interlocked* intrinsic. (The
// _rtn forms that return the old value are intentionally excluded here — they
// need an extra out-param and are future work.)
const std::unordered_map<std::string, const char*> kDsAtomic = {
    {"ds_add_u32", "InterlockedAdd"}, {"ds_and_b32", "InterlockedAnd"},
    {"ds_or_b32", "InterlockedOr"},   {"ds_xor_b32", "InterlockedXor"},
    {"ds_min_u32", "InterlockedMin"}, {"ds_max_u32", "InterlockedMax"},
};
// Non-returning global-memory atomics -> RWByteAddressBuffer Interlocked* method.
const std::unordered_map<std::string, const char*> kGlobalAtomic = {
    {"global_atomic_add", "InterlockedAdd"},  {"global_atomic_and", "InterlockedAnd"},
    {"global_atomic_or", "InterlockedOr"},    {"global_atomic_xor", "InterlockedXor"},
    {"global_atomic_umin", "InterlockedMin"}, {"global_atomic_umax", "InterlockedMax"},
};
// MUBUF (buffer-descriptor-addressed) atomics -> RWByteAddressBuffer Interlocked*.
// The unsigned min/max map to InterlockedMin/Max (ByteAddressBuffer atomics are
// uint-typed); signed smin/smax have no direct byte-address form and are omitted.
const std::unordered_map<std::string, const char*> kBufferAtomic = {
    {"buffer_atomic_add", "InterlockedAdd"},  {"buffer_atomic_and", "InterlockedAnd"},
    {"buffer_atomic_or", "InterlockedOr"},    {"buffer_atomic_xor", "InterlockedXor"},
    {"buffer_atomic_umin", "InterlockedMin"}, {"buffer_atomic_umax", "InterlockedMax"},
};

// Condition registers. gfx1030 is wave32, so VCC is 32-bit (vcc == vcc_lo). In
// the current single-invocation model (numthreads 1,1,1) a condition is a single
// bool, so vcc/vcc_lo/vcc_hi all model to one uint 0/1 named "vcc".
bool IsCondReg(const std::string& t) {
    return t == "vcc" || t == "vcc_lo" || t == "vcc_hi";
}
std::string NormCondReg(const std::string&) { return "vcc"; }

// EXEC mask registers (wave32: exec == exec_lo).
bool IsExecReg(const std::string& t) {
    return t == "exec" || t == "exec_lo" || t == "exec_hi";
}

bool IsSrcScc(const std::string& t) { return t == "src_scc"; }

// A token usable as a value operand: VGPR/SGPR, integer literal, cond reg, or src_scc.
bool IsValueOperand(const std::string& t) {
    return IsReg(t) || IsIntLit(t) || IsCondReg(t) || IsSrcScc(t);
}
// A token usable as an assignment destination: VGPR/SGPR or cond reg.
bool IsDest(const std::string& t) { return IsReg(t) || IsCondReg(t); }
// Render an operand for HLSL (cond regs normalize to "vcc", src_scc to "scc").
std::string Rend(const std::string& t) {
    if (IsCondReg(t)) return NormCondReg(t);
    if (IsSrcScc(t)) return "scc";
    return t;
}

// Parse a v_cmp_<cond>_<type> base mnemonic into an HLSL operator + domain
// ('u' unsigned, 'i' signed, 'f' float, 'h' f16) and optional outer negation
// (for IEEE unordered float compares like neq/nlg/nlt/ngt/nle/nge).
bool ParseVCmp(const std::string& nm, std::string* op, char* domain, bool* neg_out = nullptr) {
    if (neg_out) *neg_out = false;
    if (nm.rfind("v_cmp_", 0) != 0) return false;
    std::string rest = nm.substr(6);
    auto ends = [&](const char* s) {
        const size_t n = std::strlen(s);
        return rest.size() > n && rest.compare(rest.size() - n, n, s) == 0;
    };
    if (ends("_u32"))      { *domain = 'u'; rest.resize(rest.size() - 4); }
    else if (ends("_i32")) { *domain = 'i'; rest.resize(rest.size() - 4); }
    else if (ends("_f32")) { *domain = 'f'; rest.resize(rest.size() - 4); }
    else if (ends("_f16")) { *domain = 'h'; rest.resize(rest.size() - 4); }
    else return false;
    static const std::unordered_map<std::string, const char*> kCond = {
        {"lt", "<"}, {"le", "<="}, {"gt", ">"}, {"ge", ">="},
        {"eq", "=="}, {"ne", "!="},
    };
    if (auto it = kCond.find(rest); it != kCond.end()) {
        *op = it->second;
        return true;
    }
    if (rest == "lg") {
        *op = (*domain == 'f' || *domain == 'h') ? "lg" : "!=";
        return true;
    }
    static const std::unordered_map<std::string, const char*> kNegFloat = {
        {"nlt", "<"}, {"nle", "<="}, {"ngt", ">"}, {"nge", ">="},
        {"neq", "=="}, {"nlg", "lg"}, {"neu", "=="},
    };
    if (auto it = kNegFloat.find(rest); it != kNegFloat.end()) {
        *op = it->second;
        if (neg_out) *neg_out = true;
        return true;
    }
    if (rest == "u" || rest == "o" || rest == "tru" || rest == "f") {
        *op = rest;
        return true;
    }
    return false;
}

std::string FormatCmp(const std::string& op, char dom, bool neg,
                      const std::string& a, const std::string& b) {
    std::string e;
    if (op == "tru")      e = "true";
    else if (op == "f")   e = "false";
    else if (op == "u")   e = "(isnan(" + a + ") || isnan(" + b + "))";
    else if (op == "o")   e = "(!isnan(" + a + ") && !isnan(" + b + "))";
    else if (op == "lg")  e = "((" + a + " < " + b + ") || (" + a + " > " + b + "))";
    else if (dom == 'u')  e = "(" + a + " " + op + " " + b + ")";
    else if (dom == 'i')  e = "(asint(" + a + ") " + op + " asint(" + b + "))";
    else                  e = "(" + a + " " + op + " " + b + ")";
    return neg ? ("!" + e) : e;
}

// A GPR *pair* operand as llvm-mc prints it: "v[2:3]" / "s[4:5]". RDNA2 flat/
// global memory ops carry the address in such a pair. LowRegOfPair returns the
// low register ("v2"); HighRegOfPair the high ("v3"); "" when not a pair.
std::string LowRegOfPair(const std::string& t) {
    if (t.size() < 5 || (t[0] != 'v' && t[0] != 's') || t[1] != '[') return "";
    const auto colon = t.find(':');
    const auto close = t.find(']');
    if (colon == std::string::npos || close == std::string::npos || colon < 3) return "";
    const std::string lo = t.substr(2, colon - 2);
    for (char c : lo) if (!std::isdigit(static_cast<unsigned char>(c))) return "";
    return std::string(1, t[0]) + lo;
}
std::string HighRegOfPair(const std::string& t) {
    if (t.size() < 5 || (t[0] != 'v' && t[0] != 's') || t[1] != '[') return "";
    const auto colon = t.find(':');
    const auto close = t.find(']');
    if (colon == std::string::npos || close == std::string::npos || close < colon + 2) return "";
    const std::string hi = t.substr(colon + 1, close - colon - 1);
    for (char c : hi) if (!std::isdigit(static_cast<unsigned char>(c))) return "";
    return std::string(1, t[0]) + hi;
}

// Parse a flat/global "offset:N" immediate out of the trailing operands into an
// HLSL additive suffix (" + Nu"), or "" when there is none.
std::string FlatOffsetSuffix(const std::vector<std::string>& ops, size_t from) {
    for (size_t i = from; i < ops.size(); ++i) {
        const auto p = ops[i].find("offset:");
        if (p == std::string::npos) continue;
        std::string num;
        for (size_t k = p + 7; k < ops[i].size() &&
             std::isdigit(static_cast<unsigned char>(ops[i][k])); ++k) {
            num += ops[i][k];
        }
        if (!num.empty()) return " + " + num + "u";
    }
    return "";
}

// The leading whitespace-delimited word of an operand token. llvm-mc attaches
// modifiers like "offset:4" to the last operand field ("v1 offset:4"); this pulls
// the register out of such a field.
std::string FirstToken(const std::string& t) {
    const auto sp = t.find(' ');
    return sp == std::string::npos ? t : t.substr(0, sp);
}

// Parse a pixel-shader interpolant operand "attrN.c" (c in x/y/z/w) into the param
// index N and component char. These name a vertex-stage `exp paramN` output, read in
// the pixel stage through the rasterizer. false if the token isn't a well-formed attr.
bool ParseAttr(const std::string& t, int* idx, char* comp) {
    if (t.rfind("attr", 0) != 0) return false;
    const auto dot = t.find('.');
    if (dot == std::string::npos || dot <= 4 || dot + 1 >= t.size()) return false;
    for (size_t i = 4; i < dot; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
    }
    const char c = t[dot + 1];
    if (c != 'x' && c != 'y' && c != 'z' && c != 'w') return false;
    *idx = std::atoi(t.c_str() + 4);
    *comp = c;
    return true;
}

// Remove the first occurrence of `infix` from `s` (e.g. drop "_rtn" to recover the
// base atomic mnemonic: ds_add_rtn_u32 -> ds_add_u32). Returns s unchanged if absent.
std::string StripInfix(const std::string& s, const std::string& infix) {
    const auto p = s.find(infix);
    if (p == std::string::npos) return s;
    return s.substr(0, p) + s.substr(p + infix.size());
}

// Decode a GPR pair/range operand "v[A:B]" into prefix + low/high indices.
bool PairRange(const std::string& t, char* pfx, int* lo, int* hi) {
    const std::string l = LowRegOfPair(t), h = HighRegOfPair(t);
    if (l.empty() || h.empty()) return false;
    *pfx = t[0];
    *lo = std::atoi(l.c_str() + 1);
    *hi = std::atoi(h.c_str() + 1);
    return *hi >= *lo;
}

// Declare every register a pair/range operand spans (v[0:3] -> v0,v1,v2,v3), so
// multi-dword load destinations don't reference an undeclared middle register.
void AddPairRegs(const std::string& t, std::set<std::string>& regs) {
    char p = 0;
    int lo = 0, hi = 0;
    if (!PairRange(t, &p, &lo, &hi)) return;
    for (int i = lo; i <= hi && (i - lo) < 16; ++i) {
        regs.insert(std::string(1, p) + std::to_string(i));
    }
}

// Build the byte-address expression for a buffer (MUBUF) op from its vaddr and
// soffset operands plus the inst `offset:N`. First-slice model: the V# descriptor
// (srsrc) is treated as the buffer base, so the address is vaddr + soffset + N
// (vaddr dropped when "off"; soffset dropped when the literal 0).
std::string BufAddr(const std::vector<std::string>& o, size_t vaddr_i, size_t soff_i) {
    std::vector<std::string> terms;
    if (o.size() > vaddr_i) {
        const std::string va = FirstToken(o[vaddr_i]);
        if (IsVgpr(va)) terms.push_back(va);
    }
    if (o.size() > soff_i) {
        const std::string so = FirstToken(o[soff_i]);
        if (IsSgpr(so)) terms.push_back(so);
        else if (IsIntLit(so) && so != "0") terms.push_back(so + "u");
    }
    std::string expr;
    for (size_t i = 0; i < terms.size(); ++i) expr += (i ? " + " : "") + terms[i];
    if (expr.empty()) expr = "0u";
    return expr + FlatOffsetSuffix(o, 0);  // append " + Nu" when an inst offset exists
}

// Per-lane MUBUF byte address for the wave model: same terms as BufAddr, but the
// per-lane vaddr VGPR is indexed (`va[L]`) while the uniform soffset is not.
std::string BufAddrWave(const std::vector<std::string>& o, size_t vaddr_i, size_t soff_i) {
    std::vector<std::string> terms;
    if (o.size() > vaddr_i) {
        const std::string va = FirstToken(o[vaddr_i]);
        if (IsVgpr(va)) terms.push_back(va + "[L]");
    }
    if (o.size() > soff_i) {
        const std::string so = FirstToken(o[soff_i]);
        if (IsSgpr(so)) terms.push_back(so);
        else if (IsIntLit(so) && so != "0") terms.push_back(so + "u");
    }
    std::string expr;
    for (size_t i = 0; i < terms.size(); ++i) expr += (i ? " + " : "") + terms[i];
    if (expr.empty()) expr = "0u";
    return expr + FlatOffsetSuffix(o, 0);
}

// Choose which register to expose as the shader's single output value. Among `regs`,
// return the numerically-highest one whose name starts with `prefix` ('v' or 's') —
// numeric, so v10 > v2 (lexicographic rbegin got this backwards) — skipping
// condition/mask registers (vcc/exec), which are never a program "result". Returns
// "" when no matching register exists.
std::string HighestNumbered(const std::set<std::string>& regs, char prefix) {
    auto suffix_num = [](const std::string& r) -> long {
        if (r.size() < 2) return -1;
        long v = 0;
        for (size_t i = 1; i < r.size(); ++i) {
            if (r[i] < '0' || r[i] > '9') return -1;  // not a plain vN/sN name
            v = v * 10 + (r[i] - '0');
        }
        return v;
    };
    std::string best;
    long best_n = -1;
    for (const auto& r : regs) {
        if (r.empty() || r[0] != prefix) continue;
        if (IsCondReg(r) || IsExecReg(r)) continue;  // vcc/exec aren't results
        const long n = suffix_num(r);
        if (n > best_n) { best_n = n; best = r; }
    }
    return best;
}

// Compute label->index map, loop headers, and max back-edge index per loop header.
void ComputeCfgMeta(const Rdna2Program& prog,
                    std::unordered_map<std::string, size_t>* label_index,
                    std::set<std::string>* loop_headers,
                    std::unordered_map<std::string, size_t>* loop_end = nullptr) {
    for (size_t ii = 0; ii < prog.insts.size(); ++ii) {
        if (!prog.insts[ii].label.empty()) {
            label_index->emplace(prog.insts[ii].label, ii);
        }
    }
    for (size_t ii = 0; ii < prog.insts.size(); ++ii) {
        const Rdna2Inst& b = prog.insts[ii];
        if (b.is_branch && !b.branch_target.empty() && label_index->count(b.branch_target) &&
            (*label_index)[b.branch_target] <= ii) {
            loop_headers->insert(b.branch_target);
            if (loop_end) {
                auto it = loop_end->find(b.branch_target);
                if (it == loop_end->end() || ii > it->second) (*loop_end)[b.branch_target] = ii;
            }
        }
    }
}

enum class TexDim { D2 = 0, D2Array = 1, D3 = 2, Cube = 3 };

TexDim ParseTexDim(const std::string& text) {
    if (text.find("IMG_2D_ARRAY") != std::string::npos) return TexDim::D2Array;
    if (text.find("IMG_3D") != std::string::npos) return TexDim::D3;
    if (text.find("IMG_CUBE") != std::string::npos) return TexDim::Cube;
    return TexDim::D2;
}

const char* TexTypeForDim(TexDim d) {
    switch (d) {
        case TexDim::D2Array: return "Texture2DArray";
        case TexDim::D3:      return "Texture3D";
        case TexDim::Cube:    return "TextureCube";
        default:              return "Texture2D";
    }
}

// Parse image coordinates from either a register range `v[A:B]` or NSA bracketed
// operands `[vA, vB, ...]` starting at `o[1]`. Returns trailing srsrc/ssamp indices.
bool ParseImageCoords(const std::vector<std::string>& o, std::vector<std::string>* coords,
                      size_t* srsrc_idx, size_t* ssamp_idx) {
    coords->clear();
    if (o.size() < 3) return false;
    if (!o[1].empty() && o[1][0] == '[') {
        size_t idx = 1;
        bool closed = false;
        while (idx < o.size()) {
            std::string tok = o[idx];
            if (!tok.empty() && tok[0] == '[') tok.erase(0, 1);
            const size_t rb = tok.find(']');
            if (rb != std::string::npos) {
                tok.erase(rb);
                closed = true;
            }
            const size_t a = tok.find_first_not_of(" \t");
            if (a != std::string::npos) {
                const std::string reg = FirstToken(tok.substr(a));
                if (!IsVgpr(reg)) return false;
                coords->push_back(reg);
            }
            ++idx;
            if (closed) break;
        }
        if (!closed || coords->empty() || idx >= o.size()) return false;
        *srsrc_idx = idx;
        *ssamp_idx = idx + 1;
        return true;
    }
    char ap = 0; int alo = 0, ahi = 0;
    if (PairRange(o[1], &ap, &alo, &ahi) && ap == 'v') {
        for (int r = alo; r <= ahi; ++r) coords->push_back("v" + std::to_string(r));
        *srsrc_idx = 2;
        *ssamp_idx = 3;
        return true;
    }
    if (IsVgpr(o[1])) {
        coords->push_back(o[1]);
        *srsrc_idx = 2;
        *ssamp_idx = 3;
        return true;
    }
    return false;
}

// Parse `[b0, b1, b2, ...]` bit-array modifier from instruction text (`op_sel`, `op_sel_hi`, etc.).
void ParseBracketBits(const std::string& text, const char* key, int out[4], int def) {
    for (int i = 0; i < 4; ++i) out[i] = def;
    const size_t p = text.find(key);
    if (p == std::string::npos) return;
    const size_t lb = text.find('[', p);
    const size_t rb = (lb == std::string::npos) ? lb : text.find(']', lb);
    if (lb == std::string::npos || rb == std::string::npos) return;
    std::stringstream bs(text.substr(lb + 1, rb - lb - 1));
    std::string tok;
    for (int i = 0; i < 4 && std::getline(bs, tok, ','); ++i) {
        out[i] = std::atoi(tok.c_str());
    }
}

// Helper for 16-bit packed VOP3P instructions (`v_pk_{fma,add,mul,min,max}_f16`).
template <typename RendFn>
std::string BuildVop3pPkF16Stmt(const Rdna2Inst& in, const std::string& nm,
                                 const std::vector<std::string>& o, RendFn rend) {
    const bool isFma = (nm == "v_pk_fma_f16");
    const size_t nsrc = isFma ? 3 : 2;
    if (o.size() < 1 + nsrc || !IsVgpr(o[0])) return "";
    int osel[4], oselhi[4], neglo[4], neghi[4];
    ParseBracketBits(in.text, "op_sel:", osel, 0);
    ParseBracketBits(in.text, "op_sel_hi:", oselhi, 1);
    ParseBracketBits(in.text, "neg_lo:", neglo, 0);
    ParseBracketBits(in.text, "neg_hi:", neghi, 0);
    const bool clamp = in.text.find(" clamp") != std::string::npos;

    auto pkSrc = [&](const std::string& tokRaw, int idx, std::string* loE, std::string* hiE) {
        const std::string tok = FirstToken(tokRaw);
        std::string uexpr;
        if (IsFloatLit(tok)) uexpr = "f32tof16(" + tok + ")";
        else if (IsRegOrInt(tok)) uexpr = rend(tok);
        else return false;
        auto halfExpr = [&](int sel, int neg) {
            std::string h = sel ? ("f16tof32((" + uexpr + ") >> 16)")
                                : ("f16tof32((" + uexpr + ") & 0xFFFFu)");
            return neg ? ("-" + h) : h;
        };
        *loE = halfExpr(osel[idx], neglo[idx]);
        *hiE = halfExpr(oselhi[idx], neghi[idx]);
        return true;
    };
    std::string lo[3], hi[3];
    for (size_t i = 0; i < nsrc; ++i) {
        if (!pkSrc(o[1 + i], static_cast<int>(i), &lo[i], &hi[i])) return "";
    }
    auto combine = [&](const std::string* s) {
        std::string e;
        if (nm == "v_pk_fma_f16")      e = "(" + s[0] + " * " + s[1] + " + " + s[2] + ")";
        else if (nm == "v_pk_add_f16") e = "(" + s[0] + " + " + s[1] + ")";
        else if (nm == "v_pk_mul_f16") e = "(" + s[0] + " * " + s[1] + ")";
        else if (nm == "v_pk_min_f16") e = "min(" + s[0] + ", " + s[1] + ")";
        else                           e = "max(" + s[0] + ", " + s[1] + ")";
        return clamp ? ("saturate(" + e + ")") : e;
    };
    return rend(o[0]) + " = (f32tof16(" + combine(lo) + ") & 0xFFFFu) | (f32tof16(" +
           combine(hi) + ") << 16);";
}

// Helper for scalar-width FP16 `v_fma_f16` (and 2-op `v_{add,sub,mul,min,max}_f16`).
template <typename RendFn>
std::string BuildScalarF16Stmt(const Rdna2Inst& in, const std::string& nm,
                               const std::vector<std::string>& o, RendFn rend) {
    const bool isFma = (nm == "v_fma_f16");
    const size_t nsrc = isFma ? 3 : 2;
    if (o.size() < 1 + nsrc || !IsVgpr(o[0])) return "";
    int osel[4];
    ParseBracketBits(in.text, "op_sel:", osel, 0);
    const bool clamp = in.text.find(" clamp") != std::string::npos;

    std::string s[3];
    for (size_t i = 0; i < nsrc; ++i) {
        s[i] = HalfModWith(FirstToken(o[1 + i]), osel[static_cast<int>(i)], rend);
        if (s[i].empty()) return "";
    }
    std::string res;
    if (nm == "v_fma_f16")      res = "(" + s[0] + " * " + s[1] + " + " + s[2] + ")";
    else if (nm == "v_add_f16") res = "(" + s[0] + " + " + s[1] + ")";
    else if (nm == "v_sub_f16") res = "(" + s[0] + " - " + s[1] + ")";
    else if (nm == "v_mul_f16") res = "(" + s[0] + " * " + s[1] + ")";
    else if (nm == "v_min_f16") res = "min(" + s[0] + ", " + s[1] + ")";
    else                        res = "max(" + s[0] + ", " + s[1] + ")";
    if (clamp) res = "saturate(" + res + ")";
    const std::string dst = rend(o[0]);
    const int dstHi = osel[static_cast<int>(nsrc)];
    return dstHi ? (dst + " = (" + dst + " & 0x0000FFFFu) | (f32tof16(" + res + ") << 16);")
                 : (dst + " = (" + dst + " & 0xFFFF0000u) | (f32tof16(" + res + ") & 0xFFFFu);");
}

// Negate a simple comparison expression ("lhs == rhs" <-> "lhs != rhs", or "!" <-> "").
std::string NegateBranchTaken(const std::string& taken) {
    if (taken.empty()) return "";
    if (taken[0] == '!') return taken.substr(1);
    const size_t sp = taken.find(' ');
    if (sp == std::string::npos) return "!" + taken;
    const std::string lhs = taken.substr(0, sp);
    const std::string op = taken.substr(sp + 1, taken.find(' ', sp + 1) - sp - 1);
    const std::string rhs = taken.substr(taken.rfind(' ') + 1);
    return lhs + (op == "==" ? " != " : " == ") + rhs;
}

// Parse DPP modifier text (`quad_perm:[...]`, `row_half_mirror`, `row_mirror`,
// `row_shr:N`, `row_shl:N`, `row_ror:N`) into either a lane expression in terms of `_ln`
// (`WaveGetLaneIndex()` / array loop index) or a guarded row-shift (`shiftDir != 0`).
void ParseDppCtrl(const std::string& t, std::string* laneExpr, int* shiftDir, int* shiftN) {
    *shiftDir = 0;
    *shiftN = 0;
    const size_t qp = t.find("quad_perm:[");
    if (qp != std::string::npos) {
        const size_t lb = qp + 11, rb = t.find(']', lb);
        if (rb != std::string::npos) {
            int p[4] = {-1, -1, -1, -1};
            int np = 0;
            std::stringstream qs(t.substr(lb, rb - lb));
            std::string tok;
            while (np < 4 && std::getline(qs, tok, ',')) {
                const size_t a = tok.find_first_not_of(" \t");
                if (a != std::string::npos) p[np++] = std::atoi(tok.c_str() + a);
            }
            if (np == 4) {
                if (p[0] == 1 && p[1] == 0 && p[2] == 3 && p[3] == 2)
                    *laneExpr = "(_ln ^ 1u)";
                else if (p[0] == 2 && p[1] == 3 && p[2] == 0 && p[3] == 1)
                    *laneExpr = "(_ln ^ 2u)";
                else if (p[0] == 0 && p[1] == 1 && p[2] == 2 && p[3] == 3)
                    *laneExpr = "_ln";
                else
                    *laneExpr = "((_ln & ~3u) | ((_ln & 3u) == 0u ? " +
                                std::to_string(p[0]) + "u : (_ln & 3u) == 1u ? " +
                                std::to_string(p[1]) + "u : (_ln & 3u) == 2u ? " +
                                std::to_string(p[2]) + "u : " +
                                std::to_string(p[3]) + "u))";
            }
        }
    } else if (t.find("row_half_mirror") != std::string::npos) {
        *laneExpr = "(_ln ^ 7u)";
    } else if (t.find("row_mirror") != std::string::npos) {
        *laneExpr = "(_ln ^ 15u)";
    }
    if (laneExpr->empty()) {
        for (int d = 0; d < 3; ++d) {
            const char* kw = (d == 0) ? "row_shr:" : (d == 1) ? "row_shl:" : "row_ror:";
            const size_t p = t.find(kw);
            if (p != std::string::npos) {
                *shiftN = std::atoi(t.c_str() + p + 8) & 15;
                *shiftDir = (d == 0) ? -1 : (d == 1) ? 1 : 2;
                break;
            }
        }
        if (*shiftDir == 2 && *shiftN > 0) {
            *laneExpr = "((_ln & ~15u) | (((_ln & 15u) + " +
                        std::to_string(16 - *shiftN) + "u) & 15u))";
            *shiftDir = 0;
        }
    }
}

// Build an SDWA assignment statement for dst = f(src0, src1), parameterized by `rend`
// and `condRend` (how a condition register token renders to a boolean expression).
// Returns "" if unsupported; sets *used_vcc if a condition register was referenced.
template <typename RendFn, typename CondFn>
std::string BuildSdwaAssign(const Rdna2Inst& in, const std::string& base,
                            const std::vector<std::string>& o, RendFn rend,
                            CondFn condRend, bool* used_vcc) {
    const std::string& t = in.text;
    auto selOf = [&](const char* key) -> std::string {
        const size_t p = t.find(key);
        if (p == std::string::npos) return "DWORD";
        const size_t s = p + std::strlen(key);
        const size_t e = t.find_first_of(" \t", s);
        return t.substr(s, (e == std::string::npos ? t.size() : e) - s);
    };
    auto rdSel = [&](const std::string& x, const std::string& sel) -> std::string {
        if (sel == "WORD_0") return "(" + x + " & 0xFFFFu)";
        if (sel == "WORD_1") return "(" + x + " >> 16)";
        if (sel == "BYTE_0") return "(" + x + " & 0xFFu)";
        if (sel == "BYTE_1") return "((" + x + " >> 8) & 0xFFu)";
        if (sel == "BYTE_2") return "((" + x + " >> 16) & 0xFFu)";
        if (sel == "BYTE_3") return "(" + x + " >> 24)";
        return x;
    };
    const std::string dsel = selOf("dst_sel:");
    const std::string dun = selOf("dst_unused:");
    if (dun == "UNUSED_SEXT") return "";
    const auto ib = kIntBin.find(base);
    const bool isMov = (base == "v_mov_b32");
    const std::string s0 = o.size() > 1 ? FirstToken(o[1]) : "";
    const std::string s1 = o.size() > 2 ? FirstToken(o[2]) : "";
    const std::string s2 = o.size() > 3 ? FirstToken(o[3]) : "";
    if (o.empty() || !IsVgpr(o[0])) return "";
    std::string resExpr;
    if (isMov && o.size() >= 2 && IsRegOrInt(s0)) {
        resExpr = rdSel(rend(s0), selOf("src0_sel:"));
    } else if (base == "v_cvt_f16_f32" && o.size() >= 2) {
        const std::string f = FloatModWith(s0, rend);
        if (f.empty()) return "";
        resExpr = "(f32tof16(" + f + ") & 0xFFFFu)";
    } else if (ib != kIntBin.end() && o.size() >= 3 && IsRegOrInt(s0) && IsRegOrInt(s1)) {
        resExpr = rdSel(rend(s0), selOf("src0_sel:")) + " " + ib->second + " " +
                  rdSel(rend(s1), selOf("src1_sel:"));
    } else if (base == "v_cndmask_b32" && o.size() >= 4 && IsValueOperand(s0) &&
               IsValueOperand(s1) && IsCondReg(s2)) {
        if (used_vcc) *used_vcc = true;
        resExpr = "(" + condRend(s2) + " ? " +
                  rdSel(rend(s1), selOf("src1_sel:")) + " : " +
                  rdSel(rend(s0), selOf("src0_sel:")) + ")";
    } else {
        return "";
    }
    const std::string dst = rend(o[0]);
    if (dsel == "DWORD") return dst + " = (" + resExpr + ");";
    std::string lowMask, shift, sliceMask;
    if (dsel == "WORD_0")      { lowMask = "0xFFFFu"; shift = "0";  sliceMask = "0x0000FFFFu"; }
    else if (dsel == "WORD_1") { lowMask = "0xFFFFu"; shift = "16"; sliceMask = "0xFFFF0000u"; }
    else if (dsel == "BYTE_0") { lowMask = "0xFFu";   shift = "0";  sliceMask = "0x000000FFu"; }
    else if (dsel == "BYTE_1") { lowMask = "0xFFu";   shift = "8";  sliceMask = "0x0000FF00u"; }
    else if (dsel == "BYTE_2") { lowMask = "0xFFu";   shift = "16"; sliceMask = "0x00FF0000u"; }
    else                       { lowMask = "0xFFu";   shift = "24"; sliceMask = "0xFF000000u"; }
    const std::string placed = "(((" + resExpr + ") & " + lowMask + ") << " + shift + ")";
    if (dun == "UNUSED_PRESERVE") {
        return dst + " = (" + dst + " & ~" + sliceMask + ") | " + placed + ";";
    }
    return dst + " = " + placed + ";";
}

// Build `s_buffer_load_dword*` / `s_load_dword*` statement (SGPRs are always scalar).
std::string BuildScalarLoadStmt(const std::string& nm, const std::vector<std::string>& o,
                                size_t* mem_tmp, bool* uses_cb) {
    int w = 1;
    {
        const size_t p = nm.rfind("dwordx");
        if (p != std::string::npos) {
            w = 0;
            for (size_t k = p + 6; k < nm.size() && std::isdigit((unsigned char)nm[k]); ++k)
                w = w * 10 + (nm[k] - '0');
        }
    }
    const std::string soff =
        (o.size() > 2) ? (o[2] == "null" ? std::string("0") : Rend(o[2])) : "";
    if (soff.empty() || o.size() < 3) return "";
    if (w == 1) {
        if (!IsSgpr(o[0])) return "";
        *uses_cb = true;
        return o[0] + " = _xbsx_cb.Load(" + soff + ");";
    }
    char dp = 0; int dlo = 0, dhi = 0;
    if (!PairRange(o[0], &dp, &dlo, &dhi) || dp != 's' || (dhi - dlo + 1) != w) return "";
    *uses_cb = true;
    const char* comp = "xyzw";
    std::string code = "{";
    for (int base = 0; base < w; base += 4) {
        const int n = (w - base) >= 4 ? 4 : (w - base);
        const std::string tmp = "_c" + std::to_string((*mem_tmp)++);
        const std::string off =
            base ? ("(" + soff + " + " + std::to_string(base * 4) + ")") : soff;
        const std::string ldn = (n == 1) ? "Load" : "Load" + std::to_string(n);
        const std::string uty = (n == 1) ? "uint" : "uint" + std::to_string(n);
        code += " " + uty + " " + tmp + " = _xbsx_cb." + ldn + "(" + off + ");";
        for (int i = 0; i < n; ++i) {
            code += " s" + std::to_string(dlo + base + i) + " = " + tmp;
            if (n > 1) code += std::string(".") + comp[i];
            code += ";";
        }
    }
    code += " }";
    return code;
}

// Build `v_fma_mix_{f32,mixlo_f16,mixhi_f16}` statement, parameterized by `rend`.
template <typename RendFn>
std::string BuildFmaMixStmt(const Rdna2Inst& in, const std::string& nm,
                            const std::vector<std::string>& o, RendFn rend) {
    auto bits3 = [&](const char* key, int out[3]) {
        out[0] = out[1] = out[2] = 0;
        const size_t p = in.text.find(key);
        if (p == std::string::npos) return;
        const size_t lb = in.text.find('[', p);
        const size_t rb = (lb == std::string::npos) ? lb : in.text.find(']', lb);
        if (lb == std::string::npos || rb == std::string::npos) return;
        std::stringstream bs(in.text.substr(lb + 1, rb - lb - 1));
        std::string tok;
        for (int i = 0; i < 3 && std::getline(bs, tok, ','); ++i)
            out[i] = std::atoi(tok.c_str());
    };
    int osel[3], oselhi[3];
    bits3("op_sel:", osel);
    bits3("op_sel_hi:", oselhi);
    auto mixSrc = [&](const std::string& tokRaw, int idx) -> std::string {
        const std::string tok = FirstToken(tokRaw);
        if (!oselhi[idx]) return FloatModWith(tok, rend);
        if (!IsReg(tok)) return "";
        const std::string r = rend(tok);
        return osel[idx] ? ("f16tof32(" + r + " >> 16)")
                         : ("f16tof32(" + r + " & 0xFFFFu)");
    };
    const std::string a = o.size() > 1 ? mixSrc(o[1], 0) : "";
    const std::string b = o.size() > 2 ? mixSrc(o[2], 1) : "";
    const std::string c = o.size() > 3 ? mixSrc(o[3], 2) : "";
    if (o.size() < 4 || !IsReg(o[0]) || a.empty() || b.empty() || c.empty()) return "";
    const std::string dst = rend(o[0]);
    const std::string prod = "(" + a + " * " + b + " + " + c + ")";
    if (nm == "v_fma_mix_f32") return dst + " = asuint(" + prod + ");";
    if (nm == "v_fma_mixlo_f16") {
        return dst + " = (" + dst + " & 0xFFFF0000u) | (f32tof16(" + prod + ") & 0xFFFFu);";
    }
    return dst + " = (" + dst + " & 0x0000FFFFu) | (f32tof16(" + prod + ") << 16);";
}

// Compute the source-lane offset expression (0..15 within the opposite 16-lane half)
// for `v_permlanex16_b32`, returning "" if operands are invalid.
std::string Permlanex16Stmt(const std::vector<std::string>& o, bool wave64_wrap,
                            const std::string& dst_expr, const std::string& read_fn_prefix,
                            const std::string& read_fn_suffix) {
    const std::string s0 = o.size() > 2 ? o[2] : "";
    const std::string s1 = o.size() > 3 ? FirstToken(o[3]) : "";
    if (o.size() < 4 || !IsVgpr(o[0]) || !IsVgpr(o[1]) || !IsRegOrInt(s0) || !IsRegOrInt(s1)) {
        return "";
    }
    const std::string halfBase = wave64_wrap ? "((_ln & ~31u) | ((_ln & 16u) ^ 16u))"
                                             : "((_ln & 16u) ^ 16u)";
    if (s0 == "0" && s1 == "0") {
        return dst_expr + " = " + read_fn_prefix + halfBase + read_fn_suffix + ";";
    }
    if (s0 == "-1" && s1 == "-1") {
        return dst_expr + " = " + read_fn_prefix + "(" + halfBase + " | 15u)" +
               read_fn_suffix + ";";
    }
    uint32_t m0 = 0, m1 = 0, hi_unused = 0;
    std::string e0 = s0, e1 = s1;
    if (IsIntLit(s0)) { ParseImm64(s0, &m0, &hi_unused); e0 = std::to_string(m0) + "u"; }
    if (IsIntLit(s1)) { ParseImm64(s1, &m1, &hi_unused); e1 = std::to_string(m1) + "u"; }
    return "uint _sel = ((_ln & 8u) != 0u) ? " + e1 + " : " + e0 +
           "; uint _off = (_sel >> ((_ln & 7u) * 4u)) & 15u; " +
           dst_expr + " = " + read_fn_prefix + "(" + halfBase + " | _off)" +
           read_fn_suffix + ";";
}

// Emit IEEE float-classification helpers (`_xbsx_fclass32` / `_xbsx_fclass16`), matching
// RDNA2's 10-bit class mask (bit 0=SNaN .. bit 9=+Inf). Used by v_cmp_class_f{32,16}.
void EmitFclassHelpers(std::ostringstream& out) {
    out << "bool _xbsx_fclass32(uint b, uint m) {\n"
        << "    uint e = (b >> 23) & 0xFFu, f = b & 0x7FFFFFu, s = b >> 31;\n"
        << "    uint c = (e == 0xFFu) ? ((f != 0u) ? (((f & 0x400000u) != 0u) ? 2u : 1u) : (s != 0u ? 4u : 512u))\n"
        << "           : (e == 0u)    ? ((f == 0u) ? (s != 0u ? 32u : 64u) : (s != 0u ? 16u : 128u))\n"
        << "                          : (s != 0u ? 8u : 256u);\n"
        << "    return (c & m) != 0u;\n"
        << "}\n"
        << "bool _xbsx_fclass16(uint b, uint m) {\n"
        << "    uint h = b & 0xFFFFu, e = (h >> 10) & 0x1Fu, f = h & 0x3FFu, s = h >> 15;\n"
        << "    uint c = (e == 0x1Fu) ? ((f != 0u) ? (((f & 0x200u) != 0u) ? 2u : 1u) : (s != 0u ? 4u : 512u))\n"
        << "           : (e == 0u)    ? ((f == 0u) ? (s != 0u ? 32u : 64u) : (s != 0u ? 16u : 128u))\n"
        << "                          : (s != 0u ? 8u : 256u);\n"
        << "    return (c & m) != 0u;\n"
        << "}\n";
}

// Build sub-dword MUBUF load/store statement (`buffer_load_{ubyte,sbyte,ushort,sshort}`,
// `buffer_store_{byte,short}`), aligned to 4-byte dwords on `_xbsx_mem`.
template <typename RendFn>
std::string BuildSubDwordMubufStmt(const std::string& nm, const std::vector<std::string>& o,
                                   const std::string& addr, size_t* tmp_ctr, RendFn rend,
                                   bool* uses_mem) {
    if (o.size() < 4 || !IsVgpr(o[0]) || LowRegOfPair(o[2]).empty()) return "";
    const std::string dst = rend(o[0]);
    if (nm == "buffer_load_ubyte" || nm == "buffer_load_sbyte" ||
        nm == "buffer_load_ushort" || nm == "buffer_load_sshort") {
        *uses_mem = true;
        const bool is16 = (nm.find("short") != std::string::npos);
        const bool isSigned = (nm.find("_s") != std::string::npos);
        const std::string a = "_sa" + std::to_string((*tmp_ctr)++);
        const std::string w = "_sw" + std::to_string((*tmp_ctr)++);
        const std::string sh = "_sh" + std::to_string((*tmp_ctr)++);
        const std::string mask = is16 ? "0xFFFFu" : "0xFFu";
        std::string v = "((" + w + " >> " + sh + ") & " + mask + ")";
        if (isSigned) {
            const std::string sbits = is16 ? "16" : "24";
            v = "asuint((asint(" + v + ") << " + sbits + ") >> " + sbits + ")";
        }
        return "{ uint " + a + " = " + addr + "; uint " + w + " = _xbsx_mem.Load(" + a +
               " & ~3u); uint " + sh + " = (" + a + " & 3u) * 8u; " + dst + " = " + v + "; }";
    }
    if (nm == "buffer_store_byte" || nm == "buffer_store_short") {
        *uses_mem = true;
        const bool is16 = (nm == "buffer_store_short");
        const std::string a = "_sa" + std::to_string((*tmp_ctr)++);
        const std::string sh = "_sh" + std::to_string((*tmp_ctr)++);
        const std::string orig = "_so" + std::to_string((*tmp_ctr)++);
        const std::string mask = is16 ? "0xFFFFu" : "0xFFu";
        return "{ uint " + a + " = (" + addr + ") & ~3u; uint " + sh + " = ((" + addr +
               ") & 3u) * 8u; uint " + orig + "; _xbsx_mem.InterlockedAnd(" + a + ", ~(" +
               mask + " << " + sh + "), " + orig + "); _xbsx_mem.InterlockedOr(" + a + ", (" +
               dst + " & " + mask + ") << " + sh + ", " + orig + "); }";
    }
    return "";
}

// Build formatted MUBUF load/store (`buffer_load_format_*`, `buffer_store_format_*`).
template <typename RendFn>
std::string BuildFmtMubufStmt(const std::string& nm, const std::vector<std::string>& o,
                              size_t* tmp_ctr, RendFn rend, bool* uses_fbuf,
                              bool* uses_rwfbuf) {
    const bool isLoad = (nm.rfind("buffer_load_format_", 0) == 0);
    const bool isStore = (nm.rfind("buffer_store_format_", 0) == 0);
    if (!isLoad && !isStore) return "";
    if (o.size() < 4 || LowRegOfPair(o[2]).empty()) return "";
    const std::string va = FirstToken(o[1]);
    const std::string idx = IsVgpr(va) ? rend(va) : std::string("0u");
    int dlo = 0, dhi = 0; char dp = 0;
    if (PairRange(o[0], &dp, &dlo, &dhi) && dp == 'v') {}
    else if (IsVgpr(o[0])) { dlo = dhi = std::atoi(o[0].c_str() + 1); }
    else return "";
    const int w = dhi - dlo + 1;
    if (w < 1 || w > 4) return "";
    const char* comp = "xyzw";
    if (isLoad) {
        *uses_fbuf = true;
        const std::string tmp = "_fb" + std::to_string((*tmp_ctr)++);
        std::string code = "{ float4 " + tmp + " = _xbsx_fbuf[" + idx + "];";
        for (int i = 0; i < w; ++i) {
            code += " " + rend("v" + std::to_string(dlo + i)) + " = asuint(" + tmp + "." +
                    std::string(1, comp[i]) + ");";
        }
        code += " }";
        return code;
    }
    *uses_rwfbuf = true;
    std::string comps[4];
    for (int i = 0; i < 4; ++i) {
        comps[i] = (i < w) ? ("asfloat(" + rend("v" + std::to_string(dlo + i)) + ")") : "0.0";
    }
    return "_xbsx_rwfbuf[" + idx + "] = float4(" + comps[0] + ", " + comps[1] + ", " +
           comps[2] + ", " + comps[3] + ");";
}

// Texture/sampler binding table pre-scanned across the entire program so loaded-then-
// sampled (or vice versa) descriptors get consistent float4/dim/SamplerComparisonState types.
struct ImageTable {
    std::unordered_map<std::string, int> tex_ids;
    std::vector<char> tex_is_sampled;
    std::vector<TexDim> tex_dims;
    std::unordered_map<std::string, int> samp_ids;
    std::vector<char> samp_is_cmp;

    int texId(const std::string& desc, bool sampled, TexDim dim) {
        auto it = tex_ids.find(desc);
        if (it != tex_ids.end()) {
            const size_t idx = static_cast<size_t>(it->second);
            if (sampled) tex_is_sampled[idx] = 1;
            if (tex_dims[idx] == TexDim::D2 && dim != TexDim::D2) tex_dims[idx] = dim;
            return it->second;
        }
        const int id = static_cast<int>(tex_ids.size());
        tex_ids.emplace(desc, id);
        tex_is_sampled.push_back(sampled ? 1 : 0);
        tex_dims.push_back(dim);
        return id;
    }
    int sampId(const std::string& desc, bool cmp) {
        auto it = samp_ids.find(desc);
        if (it != samp_ids.end()) {
            if (cmp) samp_is_cmp[static_cast<size_t>(it->second)] = 1;
            return it->second;
        }
        const int id = static_cast<int>(samp_ids.size());
        samp_ids.emplace(desc, id);
        samp_is_cmp.push_back(cmp ? 1 : 0);
        return id;
    }
};

void ScanImageMeta(const Rdna2Program& prog, ImageTable* tbl) {
    for (const auto& in : prog.insts) {
        const std::string nm = BaseMnemonic(in.mnemonic);
        const bool isLoad = (nm.rfind("image_load", 0) == 0);
        const bool isSamp = (nm.rfind("image_sample", 0) == 0);
        const bool isGath = (nm.rfind("image_gather4", 0) == 0);
        if (!isLoad && !isSamp && !isGath) continue;
        std::vector<std::string> coords;
        size_t sr = 0, ss = 0;
        if (!ParseImageCoords(in.operands, &coords, &sr, &ss)) continue;
        const std::string td =
            (sr < in.operands.size()) ? FirstToken(in.operands[sr]) : "T#";
        const TexDim dim = ParseTexDim(in.text);
        tbl->texId(td, isSamp || isGath, dim);
        if (isSamp || isGath) {
            const std::string sd =
                (ss < in.operands.size()) ? FirstToken(in.operands[ss]) : "S#";
            const bool cmp = (nm.rfind("image_sample_c", 0) == 0) ||
                             (nm.rfind("image_gather4_c", 0) == 0);
            tbl->sampId(sd, cmp);
        }
    }
}

bool ParseVRegRangeOrSingle(const std::string& tok, int* lo, int* hi) {
    char dp = 0;
    if (PairRange(tok, &dp, lo, hi)) return dp == 'v';
    if (IsVgpr(tok)) {
        *lo = *hi = std::atoi(tok.c_str() + 1);
        return true;
    }
    return false;
}

int ParseDmask(const std::string& text) {
    const size_t dm = text.find("dmask:");
    if (dm == std::string::npos) return 0xf;
    return static_cast<int>(std::strtol(text.c_str() + dm + 6, nullptr, 0));
}

// Lower `image_load*`, `image_sample*`, `image_gather4*`, `image_store*` parameterized by `rend`.
template <typename RendFn>
std::string BuildImageOpStmt(const Rdna2Inst& in, const std::string& nm,
                             const std::vector<std::string>& o, Stage stage,
                             ImageTable* tbl, size_t* tmp_ctr, RendFn rend,
                             bool* uses_img) {
    const bool isLoad = (nm.rfind("image_load", 0) == 0);
    const bool isStore = (nm.rfind("image_store", 0) == 0);
    const bool isSample = (nm.rfind("image_sample", 0) == 0);
    const bool isGather = (nm.rfind("image_gather4", 0) == 0);
    if (!isLoad && !isStore && !isSample && !isGather) return "";

    int dlo = 0, dhi = 0;
    if (o.empty() || !ParseVRegRangeOrSingle(o[0], &dlo, &dhi)) return "";
    std::vector<std::string> coords;
    size_t sr = 0, ss = 0;
    if (!ParseImageCoords(o, &coords, &sr, &ss)) return "";
    const int dmask = ParseDmask(in.text);
    const int w = dhi - dlo + 1;
    const char* comp = "xyzw";

    if (isStore) {
        const TexDim dim = ParseTexDim(in.text);
        if (dim != TexDim::D2 || coords.size() < 2) return "";
        *uses_img = true;
        int di = dlo;
        std::string comps[4];
        for (int i = 0; i < 4; ++i) {
            if ((dmask & (1 << i)) && di <= dhi)
                comps[i] = "asfloat(" + rend("v" + std::to_string(di++)) + ")";
            else
                comps[i] = "0.0";
        }
        return "_xbsx_img[uint2(" + rend(coords[0]) + ", " + rend(coords[1]) +
               ")] = float4(" + comps[0] + ", " + comps[1] + ", " + comps[2] +
               ", " + comps[3] + ");";
    }

    const std::string td = (sr < o.size()) ? FirstToken(o[sr]) : "T#";
    const TexDim dim = ParseTexDim(in.text);
    const int tid = tbl->texId(td, isSample || isGather, dim);
    const std::string tex = "_xbsx_tex" + std::to_string(tid);
    const TexDim declDim = tbl->tex_dims[static_cast<size_t>(tid)];

    auto emitSpread4 = [&](const std::string& ty, const std::string& rhs, bool wrap_asuint,
                           bool honour_dmask) {
        const std::string tmp = "_t" + std::to_string((*tmp_ctr)++);
        std::string code = "{ " + ty + " " + tmp + " = " + rhs + ";";
        int reg = dlo;
        for (int i = 0; i < 4 && reg <= dhi; ++i) {
            if (honour_dmask && !(dmask & (1 << i))) continue;
            const std::string val =
                wrap_asuint ? ("asuint(" + tmp + "." + comp[i] + ")") : (tmp + "." + comp[i]);
            code += " " + rend("v" + std::to_string(reg++)) + " = " + val + ";";
        }
        code += " }";
        return code;
    };

    if (isLoad) {
        const bool hasMip = (nm.find("_mip") != std::string::npos);
        const bool sampled = tbl->tex_is_sampled[static_cast<size_t>(tid)] != 0;
        std::string coordExpr;
        if (declDim == TexDim::D2) {
            if (coords.size() < 2) return "";
            const std::string mip = (hasMip && coords.size() >= 3) ? rend(coords[2]) : "0";
            coordExpr = "int3(" + rend(coords[0]) + ", " + rend(coords[1]) + ", " + mip + ")";
        } else if (declDim == TexDim::D2Array || declDim == TexDim::D3) {
            if (coords.size() < 3) return "";
            const std::string mip = (hasMip && coords.size() >= 4) ? rend(coords[3]) : "0";
            coordExpr = "int4(" + rend(coords[0]) + ", " + rend(coords[1]) + ", " +
                        rend(coords[2]) + ", " + mip + ")";
        } else {
            return "";
        }
        return emitSpread4(sampled ? "float4" : "uint4",
                           tex + ".Load(" + coordExpr + ")", sampled, true);
    }

    const std::string sd = (ss < o.size()) ? FirstToken(o[ss]) : "S#";
    const bool isCmp = (nm.rfind("image_sample_c", 0) == 0) ||
                       (nm.rfind("image_gather4_c", 0) == 0);
    const int sid = tbl->sampId(sd, isCmp);
    const std::string smp = "_xbsx_samp" + std::to_string(sid);
    auto fc = [&](size_t idx) { return "asfloat(" + rend(coords[idx]) + ")"; };

    if (isGather) {
        const size_t need = (declDim == TexDim::D2) ? 2 : 3;
        if (coords.size() < need) return "";
        const std::string uv = (need == 2)
            ? ("float2(" + fc(0) + ", " + fc(1) + ")")
            : ("float3(" + fc(0) + ", " + fc(1) + ", " + fc(2) + ")");
        const char* gfn = "GatherRed";
        if (dmask == 2) gfn = "GatherGreen";
        else if (dmask == 4) gfn = "GatherBlue";
        else if (dmask == 8) gfn = "GatherAlpha";
        if (isCmp) {
            if (coords.size() < need + 1) return "";
            return emitSpread4("float4",
                               tex + ".GatherCmp(" + smp + ", " + uv + ", " + fc(need) + ")",
                               true, false);
        }
        return emitSpread4("float4", tex + "." + gfn + "(" + smp + ", " + uv + ")", true, false);
    }

    // image_sample*
    const bool isLz = (nm.find("_lz") != std::string::npos);
    const bool isL = !isLz && (nm.find("_l") != std::string::npos);
    const size_t cOff = isCmp ? 1 : 0;
    const size_t uvN = (declDim == TexDim::D2) ? 2 : 3;
    if (coords.size() < cOff + uvN) return "";
    const std::string uv = (uvN == 2)
        ? ("float2(" + fc(cOff) + ", " + fc(cOff + 1) + ")")
        : ("float3(" + fc(cOff) + ", " + fc(cOff + 1) + ", " + fc(cOff + 2) + ")");
    if (isCmp) {
        const std::string call = (stage == Stage::Pixel && !isLz && !isL)
            ? (tex + ".SampleCmp(" + smp + ", " + uv + ", " + fc(0) + ")")
            : (tex + ".SampleCmpLevelZero(" + smp + ", " + uv + ", " + fc(0) + ")");
        const std::string tmp = "_t" + std::to_string((*tmp_ctr)++);
        std::string code = "{ float " + tmp + " = " + call + ";";
        for (int i = 0; i < w; ++i)
            code += " " + rend("v" + std::to_string(dlo + i)) + " = asuint(" + tmp + ");";
        code += " }";
        return code;
    }
    const std::string lod = (isL && coords.size() > cOff + uvN) ? fc(cOff + uvN) : "0.0";
    const std::string call = (stage == Stage::Pixel && !isLz && !isL)
        ? (tex + ".Sample(" + smp + ", " + uv + ")")
        : (tex + ".SampleLevel(" + smp + ", " + uv + ", " + lod + ")");
    return emitSpread4("float4", call, true, true);
}

// Build `s_bfe_u32` / `s_bfe_i32` statement (extracts width=(src1>>16)&0x7F bits at offset=src1&31).
template <typename RendFn>
std::string BuildScalarBfeStmt(bool is_signed, const std::vector<std::string>& o,
                               RendFn rend, bool* uses_scc) {
    if (o.size() != 3 || !IsSgpr(o[0]) || !IsValueOperand(o[1]) || !IsValueOperand(o[2])) return "";
    *uses_scc = true;
    const std::string dst = rend(o[0]), s0 = rend(o[1]), s1 = rend(o[2]);
    if (!is_signed) {
        return "{ uint _o = " + s1 + " & 31u; uint _w = (" + s1 +
               " >> 16) & 0x7Fu; uint _m = (_w == 0u) ? 0u : ((_w >= 32u) ? 0xFFFFFFFFu : ((1u << _w) - 1u)); uint _v = (" +
               s0 + " >> _o) & _m; " + dst + " = _v; scc = (_v != 0u) ? 1u : 0u; }";
    }
    return "{ uint _o = " + s1 + " & 31u; uint _w = (" + s1 +
           " >> 16) & 0x7Fu; int _v = (_w == 0u) ? 0 : ((_w >= 32u) ? (asint(" + s0 +
           ") >> _o) : (((asint(" + s0 + ") >> _o) << (32u - _w)) >> (32u - _w))); " +
           dst + " = asuint(_v); scc = (_v != 0) ? 1u : 0u; }";
}

bool ReadMask64Scalar(const std::string& tok, std::string* lo, std::string* hi, bool* uses_exec) {
    if (IsExecReg(tok)) {
        *uses_exec = true;
        *lo = *hi = "(exec != 0u ? 0xFFFFFFFFu : 0u)";
        return true;
    }
    if (IsCondReg(tok)) {
        *lo = *hi = "(vcc != 0u ? 0xFFFFFFFFu : 0u)";
        return true;
    }
    if (IsIntLit(tok)) {
        uint32_t vlo = 0, vhi = 0;
        ParseImm64(tok, &vlo, &vhi);
        *lo = std::to_string(vlo) + "u";
        *hi = std::to_string(vhi) + "u";
        return true;
    }
    char p = 0; int rlo = 0, rhi = 0;
    if (PairRange(tok, &p, &rlo, &rhi) && p == 's' && (rhi - rlo) == 1) {
        *lo = "s" + std::to_string(rlo);
        *hi = "s" + std::to_string(rhi);
        return true;
    }
    return false;
}

std::string WriteMask64Scalar(const std::string& dst, const std::string& lo,
                              const std::string& hi, bool* uses_exec) {
    if (IsExecReg(dst)) {
        *uses_exec = true;
        return "exec = (((" + lo + ") | (" + hi + ")) != 0u) ? 1u : 0u;";
    }
    if (IsCondReg(dst)) {
        return "vcc = (((" + lo + ") | (" + hi + ")) != 0u) ? 1u : 0u;";
    }
    char p = 0; int dlo = 0, dhi = 0;
    if (PairRange(dst, &p, &dlo, &dhi) && p == 's' && (dhi - dlo) == 1) {
        return "s" + std::to_string(dlo) + " = " + lo + "; s" + std::to_string(dhi) +
               " = " + hi + ";";
    }
    return "";
}

std::string BuildMask64ScalarStmt(const std::string& nm, const std::vector<std::string>& o,
                                  bool* uses_scc, bool* uses_exec) {
    if (o.empty()) return "";
    if (nm == "s_mov_b64") {
        std::string slo, shi;
        if (o.size() != 2 || !ReadMask64Scalar(o[1], &slo, &shi, uses_exec)) return "";
        return WriteMask64Scalar(o[0], slo, shi, uses_exec);
    }
    if (nm == "s_cselect_b64") {
        std::string alo, ahi, blo, bhi;
        if (o.size() != 3 || !ReadMask64Scalar(o[1], &alo, &ahi, uses_exec) ||
            !ReadMask64Scalar(o[2], &blo, &bhi, uses_exec)) {
            return "";
        }
        const std::string w = WriteMask64Scalar(o[0], "_lo", "_hi", uses_exec);
        if (w.empty()) return "";
        *uses_scc = true;
        return "{ uint _t = scc != 0u; uint _lo = _t ? " + alo + " : " + blo +
               "; uint _hi = _t ? " + ahi + " : " + bhi + "; " + w + " }";
    }
    if (nm == "s_and_saveexec_b64" || nm == "s_or_saveexec_b64") {
        std::string slo, shi;
        if (o.size() != 2 || !ReadMask64Scalar(o[1], &slo, &shi, uses_exec)) return "";
        const std::string save = WriteMask64Scalar(o[0], "_old", "_old", uses_exec);
        if (save.empty()) return "";
        *uses_exec = true;
        *uses_scc = true;
        const bool isAnd = (nm == "s_and_saveexec_b64");
        const std::string comb = isAnd
            ? ("((exec != 0u) && (((" + slo + ") | (" + shi + ")) != 0u)) ? 1u : 0u")
            : ("((exec != 0u) || (((" + slo + ") | (" + shi + ")) != 0u)) ? 1u : 0u");
        return "{ uint _nx = " + comb + "; uint _old = (exec != 0u ? 0xFFFFFFFFu : 0u); " +
               save + " exec = _nx; scc = exec; }";
    }
    if (nm == "s_and_b64" || nm == "s_or_b64" || nm == "s_xor_b64" || nm == "s_andn2_b64") {
        std::string alo, ahi, blo, bhi;
        if (o.size() != 3 || !ReadMask64Scalar(o[1], &alo, &ahi, uses_exec) ||
            !ReadMask64Scalar(o[2], &blo, &bhi, uses_exec)) {
            return "";
        }
        const std::string w = WriteMask64Scalar(o[0], "_lo", "_hi", uses_exec);
        if (w.empty()) return "";
        *uses_scc = true;
        std::string elo, ehi;
        if (nm == "s_and_b64") {
            elo = "(" + alo + ") & (" + blo + ")"; ehi = "(" + ahi + ") & (" + bhi + ")";
        } else if (nm == "s_or_b64") {
            elo = "(" + alo + ") | (" + blo + ")"; ehi = "(" + ahi + ") | (" + bhi + ")";
        } else if (nm == "s_xor_b64") {
            elo = "(" + alo + ") ^ (" + blo + ")"; ehi = "(" + ahi + ") ^ (" + bhi + ")";
        } else {
            elo = "(" + alo + ") & ~(" + blo + ")"; ehi = "(" + ahi + ") & ~(" + bhi + ")";
        }
        return "{ uint _lo = " + elo + "; uint _hi = " + ehi + "; " + w +
               " scc = ((_lo | _hi) != 0u) ? 1u : 0u; }";
    }
    return "";
}

} // namespace

LiftResult LiftProgramToHlsl(const Rdna2Program& prog, const LiftOptions& opts) {
    LiftResult r;

    bool uses_mem = false;   // did any handled op touch the global-memory buffer?
    bool uses_lds = false;   // did any handled op touch the groupshared LDS array?
    bool uses_scc = false;   // did any op read/write the scalar condition code?
    bool uses_exec = false;  // did any op read/write the EXEC mask (single-lane bool)?
    bool uses_xlane = false; // native wave: cross-lane op lowered via groupshared (Wave64)
    bool uses_cb = false;    // did any op read a constant buffer (s_buffer_load -> t0 SRV)?
    bool uses_fbuf = false;  // formatted buffer load -> Buffer<float4>
    bool uses_rwfbuf = false; // formatted buffer store -> RWBuffer<float4>
    bool uses_fclass = false; // v_cmp_class_f{32,16} helpers?

    std::set<std::string> regs;
    for (const auto& in : prog.insts) {
        for (std::string op : in.operands) {
            if (!op.empty() && op.front() == '[') op.erase(0, 1);
            const size_t rb = op.find(']');
            if (rb != std::string::npos && op.find(':') == std::string::npos) op.erase(rb);
            const size_t a = op.find_first_not_of(" \t");
            if (a != std::string::npos && a > 0) op.erase(0, a);
            if (IsSrcScc(op)) { uses_scc = true; continue; }
            if (IsReg(op)) {
                regs.insert(op);
            } else if (IsCondReg(op)) {
                regs.insert(NormCondReg(op));
            } else {
                // Pair/range operands (v[A:B]) declare every register they span.
                AddPairRegs(op, regs);
                // "vN offset:K" / "vcc_lo dst_sel:..." fields carry a leading register too.
                const std::string head = FirstToken(op);
                if (head != op) {
                    if (IsSrcScc(head)) uses_scc = true;
                    else if (IsReg(head)) regs.insert(head);
                    else if (IsCondReg(head)) regs.insert(NormCondReg(head));
                }
            }
        }
    }
    // Graphics stage outputs, recorded as `exp` exports are lowered (see the exp
    // handler). Vertex: whether SV_Position was written (exp pos0) and which
    // interpolant indices (exp paramN). Pixel: which render-target indices (exp mrtN)
    // and whether depth (exp mrtz). They drive the output struct + entry signature.
    bool          exp_pos = false;
    std::set<int> exp_params;
    std::set<int> exp_mrts;
    bool          exp_depth = false;
    // Pixel-stage interpolants actually read (via v_interp): each becomes a field of
    // the pixel input struct, matched by TEXCOORD semantic to the vertex param output.
    std::set<int> ps_in_params;
    // Vertex fetch: in a vertex stage, a MUBUF `buffer_load_*` (the way RDNA2 reads a
    // vertex attribute from the vertex-buffer binding, indexed by the vertex id in a
    // VGPR) reads a read-only vertex SRV `_xbsx_vtx` instead of the u1 UAV `_xbsx_mem`.
    bool uses_vtx = false;
    bool uses_img = false;   // did any op write a typed 2D image (image_store -> RWTexture2D)?
    const bool vtx_fetch = (opts.stage == Stage::Vertex);
    ImageTable img_tbl;
    ScanImageMeta(prog, &img_tbl);
    size_t mem_tmp = 0;      // unique temp counter for multi-dword loads
    // Logical lane count: 1 in scalar mode, else the native-wave group width. Known up
    // front so cross-lane ops can pick wave intrinsics (==32, native HW wave) vs. a
    // groupshared path (>32, spans multiple HW waves).
    const int lanes = opts.wave_native ? (opts.lanes > 0 ? opts.lanes : 32) : 1;

    // Label -> instruction index, for classifying branches as forward (if-skip) or
    // backward (loop), and the set of labels that a backward branch targets (loop
    // headers: a `do { } while` opens when control first reaches them).
    std::unordered_map<std::string, size_t> label_index;
    std::set<std::string> loop_headers;
    std::unordered_map<std::string, size_t> loop_end;
    ComputeCfgMeta(prog, &label_index, &loop_headers, &loop_end);
    struct Region { bool is_loop; std::string label; };  // label = if-end / loop-header
    std::vector<Region> region_stack;

    std::ostringstream body;
    for (size_t ii = 0; ii < prog.insts.size(); ++ii) {
        const Rdna2Inst& in = prog.insts[ii];
        const std::string& m = in.mnemonic;
        const std::string nm = BaseMnemonic(m);
        const std::string nm_base = StripInfix(nm, "_rtn");  // atomic return form
        const bool has_rtn = (nm_base != nm);
        const std::vector<std::string>& o = in.operands;
        auto unhandled = [&]() {
            r.unhandled++;
            r.unhandled_mnemonics.push_back(m);
            body << "    // UNHANDLED: " << in.text << "\n";
        };
        auto line = [&](const std::string& code) {
            body << "    " << code << "  // " << in.text << "\n";
            r.handled++;
        };

        // Close any structured-if region whose end label lands on this instruction
        // (the label marks the first instruction *after* the skipped block). Loop
        // regions do NOT close on a label — they close at their backward branch.
        while (!in.label.empty() && !region_stack.empty() &&
               !region_stack.back().is_loop && region_stack.back().label == in.label) {
            region_stack.pop_back();
            body << "    }\n";
        }

        // Open a loop region when control first reaches a loop-header label (a label
        // that some backward branch targets). The body up to that branch becomes the
        // `do { }` block; the backward branch emits the `while (cond)`.
        if (!in.label.empty() && loop_headers.count(in.label) &&
            (region_stack.empty() ||
             !(region_stack.back().is_loop && region_stack.back().label == in.label))) {
            body << "    [loop] do {  // loop " << in.label << "\n";
            region_stack.push_back({true, in.label});
        }

        // Structured control flow: a forward s_cbranch_vcc{z,nz}/scc{0,1} that skips
        // to a later label is an `if` (block runs when the branch is NOT taken, so the
        // guard is the negation of the branch-taken condition); a conditional backward
        // branch to an open loop header closes a `do { } while (cond)` (cond = the
        // branch-taken/repeat condition). s_branch over an else arm becomes `else`.
        if (in.is_branch) {
            const bool forward = !in.branch_target.empty() &&
                                 label_index.count(in.branch_target) &&
                                 label_index[in.branch_target] > ii;
            const bool backward = !in.branch_target.empty() &&
                                  label_index.count(in.branch_target) &&
                                  label_index[in.branch_target] <= ii;
            // The branch-TAKEN condition (true => jump). For a loop's backward edge
            // this is the repeat condition; for a forward skip its negation is the
            // if-guard above.
            std::string taken;
            if (nm == "s_cbranch_vccz")        taken = "vcc == 0u";
            else if (nm == "s_cbranch_vccnz")  taken = "vcc != 0u";
            else if (nm == "s_cbranch_scc0")   taken = "scc == 0u";
            else if (nm == "s_cbranch_scc1")   taken = "scc != 0u";
            else if (nm == "s_cbranch_execz")  taken = "exec == 0u";
            else if (nm == "s_cbranch_execnz") taken = "exec != 0u";
            // Forward if-guard = block entered when the branch is NOT taken = negation
            // of `taken` (swap the comparison operator).
            std::string guard = NegateBranchTaken(taken);
            auto markCondUsed = [&](const std::string& e) {
                if (e.compare(0, 3, "scc") == 0) uses_scc = true;
                if (e.compare(0, 4, "exec") == 0) uses_exec = true;
            };
            const size_t tgt_idx = forward ? label_index[in.branch_target] : 0;
            bool is_loop_break = false;
            if (forward && (nm == "s_branch" || !taken.empty())) {
                for (size_t ri = region_stack.size(); ri-- > 0;) {
                    if (region_stack[ri].is_loop) {
                        auto le = loop_end.find(region_stack[ri].label);
                        if (le != loop_end.end() && tgt_idx > le->second) {
                            bool inner_ok = true;
                            for (size_t rk = ri + 1; rk < region_stack.size(); ++rk) {
                                auto ile = label_index.find(region_stack[rk].label);
                                if (ile == label_index.end() || ile->second > tgt_idx) {
                                    inner_ok = false;
                                    break;
                                }
                            }
                            if (inner_ok) is_loop_break = true;
                        }
                        break;
                    }
                }
            }
            if (backward && !taken.empty() && !region_stack.empty() &&
                region_stack.back().is_loop && region_stack.back().label == in.branch_target) {
                // Close the open loop with its repeat condition.
                markCondUsed(taken);
                body << "    } while (" << taken << ");  // " << in.text << "\n";
                region_stack.pop_back();
                r.handled++;
            } else if (forward && nm == "s_branch" && !region_stack.empty() &&
                       !region_stack.back().is_loop &&
                       ii + 1 < prog.insts.size() &&
                       prog.insts[ii + 1].label == region_stack.back().label) {
                // if/else diamond: an unconditional jump at the end of the then-block,
                // landing just before the current if's end label (the else arm), is
                // the `else`. The region now closes at the join label (branch target).
                body << "    } else {  // " << in.text << "\n";
                region_stack.back().label = in.branch_target;
                r.handled++;
            } else if (is_loop_break) {
                if (nm == "s_branch") {
                    line("break;");
                } else {
                    markCondUsed(taken);
                    line("if (" + taken + ") break;");
                }
            } else if (forward && !guard.empty()) {
                markCondUsed(guard);
                body << "    if (" << guard << ") {  // " << in.text << "\n";
                region_stack.push_back({false, in.branch_target});
                r.handled++;
            } else {
                unhandled();
            }
            continue;
        }

        if (m.size() > 5 && m.compare(m.size() - 5, 5, "_sdwa") == 0) {
            // SDWA (Sub-Dword Addressing): slice sources to byte/word and merge/pad dst.
            const std::string base = BaseMnemonic(m.substr(0, m.size() - 5));
            const std::string stmt = BuildSdwaAssign(
                in, base, o, [](const std::string& t) { return Rend(t); },
                [](const std::string& c) { return "(" + Rend(c) + " != 0u)"; }, nullptr);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (m.size() > 4 && m.compare(m.size() - 4, 4, "_dpp") == 0) {
            // DPP (Data Parallel Primitives): handled in wave_native (lanes<=32) via
            // WaveReadLaneAt; meaningless in single-invocation scalar mode.
            const std::string base = BaseMnemonic(m.substr(0, m.size() - 4));
            std::string laneExpr;
            int shiftN = 0, shiftDir = 0;
            ParseDppCtrl(in.text, &laneExpr, &shiftDir, &shiftN);
            const bool isMov = (base == "v_mov_b32");
            const std::string src0 = o.size() > 1 ? FirstToken(o[1]) : "";
            const std::string src1 = o.size() > 2 ? FirstToken(o[2]) : "";
            const auto ib = kIntBin.find(base);
            const auto mm = kMinMaxU.find(base);
            const bool okCommon = opts.wave_native && lanes <= 32 && !o.empty() &&
                                  IsVgpr(o[0]) && IsVgpr(src0) &&
                                  ((isMov && o.size() >= 2) ||
                                   (o.size() >= 3 && IsVgpr(src1) &&
                                    (ib != kIntBin.end() || mm != kMinMaxU.end())));
            auto applyOp = [&](const std::string& rd) {
                if (isMov) return rd;
                return (ib != kIntBin.end()) ? rd + " " + ib->second + " " + src1
                                             : std::string(mm->second) + "(" + rd + ", " + src1 + ")";
            };
            if (okCommon && !laneExpr.empty()) {
                const std::string rd = "WaveReadLaneAt(" + src0 + ", " + laneExpr + ")";
                line("{ uint _ln = WaveGetLaneIndex(); " + o[0] + " = " + applyOp(rd) + "; }");
            } else if (okCommon && shiftDir != 0 && shiftN > 0) {
                const std::string N = std::to_string(shiftN) + "u";
                const std::string cond = (shiftDir < 0) ? ("_d >= " + N)
                                                        : ("_d + " + N + " <= 15u");
                const std::string inRow = (shiftDir < 0) ? ("_d - " + N) : ("_d + " + N);
                line("{ uint _ln = WaveGetLaneIndex(); uint _d = _ln & 15u; "
                     "uint _sl = (_ln & ~15u) | ((" + cond + ") ? (" + inRow + ") : _d); "
                     "uint _rv = WaveReadLaneAt(" + src0 + ", _sl); "
                     "uint _v = (" + cond + ") ? _rv : 0u; " + o[0] + " = " + applyOp("_v") + "; }");
            } else {
                unhandled();
            }
        } else if (nm == "s_endpgm") {
            body << "    // program end (s_endpgm)\n";
            r.handled++;
        } else if (kNoOps.count(nm)) {
            body << "    // no-op in straight-line model: " << in.text << "\n";
            r.handled++;
        } else if (kCopy2.count(nm)) {
            if (o.size() == 2 && IsReg(o[0]) && IsValueOperand(o[1])) {
                if (IsSrcScc(o[1])) uses_scc = true;
                line(o[0] + " = " + Rend(o[1]) + ";");
            } else if (o.size() == 2 && IsReg(o[0]) && IsFloatLit(o[1])) {
                line(o[0] + " = asuint(" + o[1] + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_xad_u32") {
            // Fused xor-add: dst = (src0 ^ src1) + src2 (RDNA2 bit-manip helper).
            if (o.size() == 4 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2]) &&
                IsValueOperand(o[3])) {
                line(o[0] + " = (" + Rend(o[1]) + " ^ " + Rend(o[2]) + ") + " + Rend(o[3]) + ";");
            } else {
                unhandled();
            }
        } else if (nm == "v_add_co_u32") {
            if (o.size() == 4 && IsReg(o[0]) && IsDest(o[1]) && IsValueOperand(o[2]) &&
                IsValueOperand(o[3])) {
                const std::string a = Rend(o[2]), b = Rend(o[3]), c = Rend(o[1]);
                line("{ uint _a = " + a + "; uint _s = _a + " + b + "; " + o[0] +
                     " = _s; " + c + " = (_s < _a) ? 1u : 0u; }");
            } else {
                unhandled();
            }
        } else if (nm == "v_sub_co_u32" || nm == "v_subrev_co_u32") {
            if (o.size() == 4 && IsReg(o[0]) && IsDest(o[1]) && IsValueOperand(o[2]) &&
                IsValueOperand(o[3])) {
                const bool rev = (nm == "v_subrev_co_u32");
                const std::string a = Rend(o[rev ? 3 : 2]), b = Rend(o[rev ? 2 : 3]), c = Rend(o[1]);
                line("{ uint _a = " + a + "; uint _b = " + b + "; " + o[0] +
                     " = _a - _b; " + c + " = (_a < _b) ? 1u : 0u; }");
            } else {
                unhandled();
            }
        } else if (nm == "v_subrev_nc_u32") {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = " + Rend(o[2]) + " - " + Rend(o[1]) + ";");
            } else {
                unhandled();
            }
        } else if (nm == "v_add_co_ci_u32") {
            if (o.size() == 5 && IsReg(o[0]) && IsDest(o[1]) && IsValueOperand(o[2]) &&
                IsValueOperand(o[3]) && IsValueOperand(o[4])) {
                const std::string a = Rend(o[2]), b = Rend(o[3]);
                const std::string co = Rend(o[1]), ci = Rend(o[4]);
                line("{ uint _ci = " + ci + " & 1u; uint _a = " + a + "; uint _s = _a + " + b +
                     "; uint _c1 = (_s < _a) ? 1u : 0u; uint _s2 = _s + _ci; " + o[0] +
                     " = _s2; " + co + " = _c1 | ((_s2 < _s) ? 1u : 0u); }");
            } else {
                unhandled();
            }
        } else if (nm == "s_bfm_b32") {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = ((1u << (" + Rend(o[1]) + " & 31u)) - 1u) << (" +
                     Rend(o[2]) + " & 31u);");
            } else {
                unhandled();
            }
        } else if (nm == "s_abs_i32") {
            if (o.size() == 2 && IsSgpr(o[0]) && IsValueOperand(o[1])) {
                uses_scc = true;
                line("{ int _v = abs(asint(" + Rend(o[1]) + ")); " + o[0] +
                     " = asuint(_v); scc = (_v != 0) ? 1u : 0u; }");
            } else {
                unhandled();
            }
        } else if (nm == "s_absdiff_i32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                uses_scc = true;
                line("{ int _v = abs(asint(" + Rend(o[1]) + ") - asint(" + Rend(o[2]) + ")); " +
                     o[0] + " = asuint(_v); scc = (_v != 0) ? 1u : 0u; }");
            } else {
                unhandled();
            }
        } else if (nm == "s_lshl1_add_u32" || nm == "s_lshl2_add_u32" ||
                   nm == "s_lshl3_add_u32" || nm == "s_lshl4_add_u32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                const char sh = nm[6];  // '1'..'4'
                line(o[0] + " = (" + Rend(o[1]) + " << " + std::string(1, sh) + "u) + " +
                     Rend(o[2]) + ";");
            } else {
                unhandled();
            }
        } else if (nm == "s_bfe_u32" || nm == "s_bfe_i32") {
            const std::string stmt = BuildScalarBfeStmt(
                nm == "s_bfe_i32", o, [](const std::string& t) { return Rend(t); }, &uses_scc);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (auto iti = kIntBin.find(nm); iti != kIntBin.end()) {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = " + Rend(o[1]) + " " + iti->second + " " + Rend(o[2]) + ";");
            } else {
                unhandled();
            }
        } else if (nm == "v_ldexp_f32") {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string b = (o.size() > 2) ? BaseOperand(o[2], &clamp) : "";
            if (o.size() == 3 && IsVgpr(o[0]) && !a.empty() && IsValueOperand(b)) {
                std::string rhs = "ldexp(" + a + ", (float)asint(" + Rend(b) + "))";
                if (clamp) rhs = "saturate(" + rhs + ")";
                line(o[0] + " = asuint(" + rhs + ");");
            } else {
                unhandled();
            }
        } else if (auto itf = kFloatBin.find(nm); itf != kFloatBin.end()) {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string b = (o.size() > 2) ? FloatMod(BaseOperand(o[2], &clamp)) : "";
            if (o.size() == 3 && IsReg(o[0]) && !a.empty() && !b.empty()) {
                std::string rhs = a + " " + itf->second + " " + b;
                if (clamp) rhs = "saturate(" + rhs + ")";
                line(o[0] + " = asuint(" + rhs + ");");
            } else {
                unhandled();
            }
        } else if (auto fmm = kFloatMinMax.find(nm); fmm != kFloatMinMax.end()) {
            // 2-input float min/max with source modifiers and optional clamp.
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string b = (o.size() > 2) ? FloatMod(BaseOperand(o[2], &clamp)) : "";
            if (o.size() == 3 && IsReg(o[0]) && !a.empty() && !b.empty()) {
                std::string rhs = std::string(fmm->second) + "(" + a + ", " + b + ")";
                if (clamp) rhs = "saturate(" + rhs + ")";
                line(o[0] + " = asuint(" + rhs + ");");
            } else {
                unhandled();
            }
        } else if (auto its = kShiftRev.find(nm); its != kShiftRev.end()) {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = " + Rend(o[2]) + " " + its->second + " (" + Rend(o[1]) + " & 31u);");
            } else {
                unhandled();
            }
        } else if (nm == "v_ashrrev_i32") {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = asuint(asint(" + Rend(o[2]) + ") >> (" + Rend(o[1]) + " & 31u));");
            } else {
                unhandled();
            }
        } else if (auto sh = kShift.find(nm); sh != kShift.end()) {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = " + Rend(o[1]) + " " + sh->second + " (" + Rend(o[2]) + " & 31u);");
            } else {
                unhandled();
            }
        } else if (nm == "s_ashr_i32") {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = asuint(asint(" + Rend(o[1]) + ") >> (" + Rend(o[2]) + " & 31u));");
            } else {
                unhandled();
            }
        } else if (auto tb = k3Bit.find(nm); tb != k3Bit.end()) {
            if (o.size() == 4 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2]) &&
                IsValueOperand(o[3])) {
                line(o[0] + " = " + ThreeBit(tb->second, Rend(o[1]), Rend(o[2]), Rend(o[3])) + ";");
            } else {
                unhandled();
            }
        } else if (auto mmu = kMinMaxU.find(nm); mmu != kMinMaxU.end()) {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = " + mmu->second + "(" + Rend(o[1]) + ", " + Rend(o[2]) + ");");
            } else {
                unhandled();
            }
        } else if (auto mms = kMinMaxS.find(nm); mms != kMinMaxS.end()) {
            if (o.size() == 3 && IsReg(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                line(o[0] + " = asuint(" + mms->second + "(asint(" + Rend(o[1]) +
                     "), asint(" + Rend(o[2]) + ")));");
            } else {
                unhandled();
            }
        } else if (auto fu = kFloatUnary.find(nm); fu != kFloatUnary.end()) {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatMod(BaseOperand(o[1], &clamp)) : "";
            if (o.size() == 2 && IsReg(o[0]) && !a.empty()) {
                line(o[0] + " = asuint(" + BuildFloatUnaryRhs(nm, fu->second, a, clamp) + ");");
            } else {
                unhandled();
            }
        } else if (kFloatFma.count(nm)) {
            // dst = s0*s1 + s2, with RDNA source modifiers (-/abs) and optional `clamp`.
            bool clamp = false;
            const std::string s0 = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string s1 = (o.size() > 2) ? FloatMod(o[2]) : "";
            const std::string s2 = (o.size() > 3) ? FloatMod(BaseOperand(o[3], &clamp)) : "";
            if (o.size() == 4 && IsReg(o[0]) && !s0.empty() && !s1.empty() && !s2.empty()) {
                std::string rhs = s0 + " * " + s1 + " + " + s2;
                if (clamp) rhs = "saturate(" + rhs + ")";
                line(o[0] + " = asuint(" + rhs + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_fmac_f32" || nm == "v_mac_f32") {
            // fused multiply-ACCUMULATE: dst += src0 * src1 (dst is also a source), with
            // source modifiers and optional `clamp`.
            bool clamp = false;
            const std::string s0 = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string s1 = (o.size() > 2) ? FloatMod(BaseOperand(o[2], &clamp)) : "";
            if (o.size() == 3 && IsReg(o[0]) && !s0.empty() && !s1.empty()) {
                std::string rhs = "asfloat(" + o[0] + ") + " + s0 + " * " + s1;
                if (clamp) rhs = "saturate(" + rhs + ")";
                line(o[0] + " = asuint(" + rhs + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_fmamk_f32") {
            // fma with inline literal K in the MIDDLE: dst = src0 * K + src1.
            const std::string s0 = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string k = (o.size() > 2) ? FloatMod(o[2]) : "";
            const std::string s1 = (o.size() > 3) ? FloatMod(o[3]) : "";
            if (o.size() == 4 && IsReg(o[0]) && !s0.empty() && !k.empty() && !s1.empty()) {
                line(o[0] + " = asuint(" + s0 + " * " + k + " + " + s1 + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_fmaak_f32") {
            // fma with inline literal K LAST: dst = src0 * src1 + K.
            const std::string s0 = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string s1 = (o.size() > 2) ? FloatMod(o[2]) : "";
            const std::string k = (o.size() > 3) ? FloatMod(o[3]) : "";
            if (o.size() == 4 && IsReg(o[0]) && !s0.empty() && !s1.empty() && !k.empty()) {
                line(o[0] + " = asuint(" + s0 + " * " + s1 + " + " + k + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_mul_i32_i24") {
            // 24-bit signed multiply: sign-extend the low 24 bits of each source, multiply.
            if (o.size() == 3 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                line(o[0] + " = asuint((asint(" + o[1] + ") << 8 >> 8) * (asint(" + o[2] +
                     ") << 8 >> 8));");
            } else {
                unhandled();
            }
        } else if (nm == "v_bcnt_u32_b32") {
            // population count with accumulate: dst = countbits(src0) + src1.
            if (o.size() == 3 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                line(o[0] + " = countbits(" + o[1] + ") + " + o[2] + ";");
            } else {
                unhandled();
            }
        } else if (nm == "s_mov_b64" || nm == "s_and_b64" || nm == "s_or_b64" ||
                   nm == "s_xor_b64" || nm == "s_andn2_b64" ||
                   nm == "s_and_saveexec_b64" || nm == "s_or_saveexec_b64") {
            const std::string stmt = BuildMask64ScalarStmt(nm, o, &uses_scc, &uses_exec);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm == "s_lshl_b64" || nm == "v_lshrrev_b64") {
            // 64-bit shift over a register pair, modelled as two 32-bit halves (the lifter
            // keeps each dword in its own uint). HLSL masks a uint shift count to 5 bits,
            // so a >=32 shift must be handled explicitly, not as `x << 32`. s_lshl_b64 is a
            // LEFT shift `dst = src << n` (operands: dst, src, n); v_lshrrev_b64 is the REV
            // RIGHT shift `dst = src >> n` with the count FIRST (operands: dst, n, src).
            const bool left = (nm == "s_lshl_b64");
            const char want = left ? 's' : 'v';
            const int si = left ? 1 : 2;   // src pair operand index
            const int ni = left ? 2 : 1;   // shift-count operand index
            char dp = 0, sp = 0; int dlo = 0, dhi = 0, slo = 0, shi = 0;
            const bool dok = o.size() == 3 && PairRange(o[0], &dp, &dlo, &dhi) &&
                             dp == want && (dhi - dlo) == 1;
            const bool sok = o.size() == 3 && PairRange(o[si], &sp, &slo, &shi) &&
                             sp == want && (shi - slo) == 1;
            if (dok && sok && IsRegOrInt(o[ni])) {
                const std::string P(1, want);
                const std::string dL = P + std::to_string(dlo), dH = P + std::to_string(dhi);
                const std::string sL = P + std::to_string(slo), sH = P + std::to_string(shi);
                std::string branch;
                if (left) {
                    branch = "if (_n < 32u) { _rlo = _lo << _n; _rhi = (_hi << _n) | "
                             "(_n == 0u ? 0u : (_lo >> (32u - _n))); } "
                             "else { _rlo = 0u; _rhi = _lo << (_n - 32u); }";
                } else {
                    branch = "if (_n < 32u) { _rlo = (_lo >> _n) | "
                             "(_n == 0u ? 0u : (_hi << (32u - _n))); _rhi = _hi >> _n; } "
                             "else { _rlo = _hi >> (_n - 32u); _rhi = 0u; }";
                }
                line("{ uint _n = (" + Rend(o[ni]) + ") & 63u; uint _lo = " + sL +
                     "; uint _hi = " + sH + "; uint _rlo, _rhi; " + branch + " " + dL +
                     " = _rlo; " + dH + " = _rhi; }");
            } else {
                unhandled();
            }
        } else if (nm == "v_not_b32") {
            if (o.size() == 2 && IsReg(o[0]) && IsRegOrInt(o[1])) {
                line(o[0] + " = ~" + o[1] + ";");
            } else {
                unhandled();
            }
        } else if (auto iu = kIntUnaryFn.find(nm); iu != kIntUnaryFn.end()) {
            if (o.size() == 2 && IsReg(o[0]) && IsValueOperand(o[1])) {
                line(o[0] + " = " + BuildIntUnaryExpr(iu->second, Rend(o[1])) + ";");
            } else {
                unhandled();
            }
        } else if (auto t3u = k3U.find(nm); t3u != k3U.end()) {
            if (o.size() == 4 && IsReg(o[0]) && IsReg(o[1]) && IsReg(o[2]) && IsReg(o[3])) {
                line(o[0] + " = " + Ternary(t3u->second, o[1], o[2], o[3]) + ";");
            } else {
                unhandled();
            }
        } else if (auto t3i = k3I.find(nm); t3i != k3I.end()) {
            if (o.size() == 4 && IsReg(o[0]) && IsReg(o[1]) && IsReg(o[2]) && IsReg(o[3])) {
                line(o[0] + " = asuint(" +
                     Ternary(t3i->second, "asint(" + o[1] + ")", "asint(" + o[2] + ")",
                             "asint(" + o[3] + ")") + ");");
            } else {
                unhandled();
            }
        } else if (auto t3f = k3F.find(nm); t3f != k3F.end()) {
            // 3-input float min/max/median, with source modifiers and optional clamp
            // (clamp(x,lo,hi) lowers to v_med3_f32 with float-literal operands).
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatMod(o[1]) : "";
            const std::string b = (o.size() > 2) ? FloatMod(o[2]) : "";
            const std::string c = (o.size() > 3) ? FloatMod(BaseOperand(o[3], &clamp)) : "";
            if (o.size() == 4 && IsReg(o[0]) && !a.empty() && !b.empty() && !c.empty()) {
                std::string rhs = Ternary(t3f->second, a, b, c);
                if (clamp) rhs = "saturate(" + rhs + ")";
                line(o[0] + " = asuint(" + rhs + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_f32_u32") {
            if (o.size() == 2 && IsReg(o[0]) && IsReg(o[1])) {
                line(o[0] + " = asuint((float)" + o[1] + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_u32_f32") {
            if (o.size() == 2 && IsReg(o[0]) && IsReg(o[1])) {
                line(o[0] + " = (uint)asfloat(" + o[1] + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_f32_i32") {
            if (o.size() == 2 && IsReg(o[0]) && IsReg(o[1])) {
                line(o[0] + " = asuint((float)asint(" + o[1] + "));");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_i32_f32") {
            if (o.size() == 2 && IsReg(o[0]) && IsReg(o[1])) {
                line(o[0] + " = asuint((int)asfloat(" + o[1] + "));");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_f32_f16") {
            // Unpack a half (the low 16 bits) to a full f32, stored as raw bits.
            if (o.size() == 2 && IsReg(o[0]) && IsValueOperand(o[1])) {
                line(o[0] + " = asuint(f16tof32(" + Rend(o[1]) + " & 0xFFFFu));");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_f16_f32") {
            const std::string a = o.size() == 2 ? FloatMod(FirstToken(o[1])) : "";
            if (o.size() == 2 && IsVgpr(o[0]) && !a.empty()) {
                line(o[0] + " = (f32tof16(" + a + ") & 0xFFFFu);");
            } else {
                unhandled();
            }
        } else if (nm == "v_cvt_f32_ubyte0" || nm == "v_cvt_f32_ubyte1" ||
                   nm == "v_cvt_f32_ubyte2" || nm == "v_cvt_f32_ubyte3") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsValueOperand(o[1])) {
                const int b = nm.back() - '0';
                const std::string src = Rend(o[1]);
                const std::string sh_expr = b ? ("((" + src + " >> " + std::to_string(b * 8) + "u) & 0xFFu)")
                                              : ("(" + src + " & 0xFFu)");
                line(o[0] + " = asuint((float)" + sh_expr + ");");
            } else {
                unhandled();
            }
        } else if (nm == "v_pk_fma_f16" || nm == "v_pk_add_f16" || nm == "v_pk_mul_f16" ||
                   nm == "v_pk_min_f16" || nm == "v_pk_max_f16") {
            const std::string stmt =
                BuildVop3pPkF16Stmt(in, nm, o, [](const std::string& t) { return Rend(t); });
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm == "v_fma_f16" || nm == "v_add_f16" || nm == "v_sub_f16" ||
                   nm == "v_mul_f16" || nm == "v_min_f16" || nm == "v_max_f16") {
            const std::string stmt =
                BuildScalarF16Stmt(in, nm, o, [](const std::string& t) { return Rend(t); });
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm == "v_cvt_pkrtz_f16_f32") {
            // Pack two f32 into two f16 (round-toward-zero): dst low/high halves =
            // half(src0) / half(src1). f32tof16 is round-to-nearest, close enough for a
            // faithful lowering (the rtz vs rne difference is a 1-ulp tie-break). Sources
            // may be regs, inline/bit-pattern constants, or carry neg/abs modifiers (the
            // e64 form), so route each through FloatMod rather than asserting IsReg.
            const std::string a = o.size() == 3 ? FloatMod(o[1]) : "";
            const std::string b = o.size() == 3 ? FloatMod(o[2]) : "";
            if (o.size() == 3 && IsReg(o[0]) && !a.empty() && !b.empty()) {
                line(o[0] + " = (f32tof16(" + a + ") & 0xFFFFu) | (f32tof16(" + b + ") << 16);");
            } else {
                unhandled();
            }
        } else if (nm == "v_mul_u32_u24") {
            // 24-bit unsigned multiply: product of the low 24 bits of each operand.
            if (o.size() == 3 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                line(o[0] + " = (" + o[1] + " & 0xFFFFFFu) * (" + o[2] + " & 0xFFFFFFu);");
            } else {
                unhandled();
            }
        } else if (nm == "v_fma_mix_f32" || nm == "v_fma_mixlo_f16" ||
                   nm == "v_fma_mixhi_f16") {
            const std::string stmt =
                BuildFmaMixStmt(in, nm, o, [](const std::string& t) { return t; });
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm == "v_mul_hi_u32" || nm == "s_mul_hi_u32") {
            // high 32 bits of the unsigned 32x32 product.
            if (o.size() == 3 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                line(o[0] + " = (uint)(((uint64_t)" + o[1] + " * (uint64_t)" + o[2] +
                     ") >> 32);");
            } else {
                unhandled();
            }
        } else if (nm == "v_mul_hi_i32" || nm == "s_mul_hi_i32") {
            // high 32 bits of the signed 32x32 product.
            if (o.size() == 3 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                line(o[0] + " = (uint)(int)(((int64_t)asint(" + o[1] +
                     ") * (int64_t)asint(" + o[2] + ")) >> 32);");
            } else {
                unhandled();
            }
        } else if (nm == "v_bfe_u32") {
            // bitfield extract (unsigned): width bits of src starting at offset.
            if (o.size() == 4 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2]) &&
                IsRegOrInt(o[3])) {
                line(o[0] + " = ((" + o[1] + " >> (" + o[2] + " & 31u)) & ((1u << (" +
                     o[3] + " & 31u)) - 1u));");
            } else {
                unhandled();
            }
        } else if (nm == "v_bfi_b32") {
            // bitfield insert: dst = (mask & a) | (~mask & b).
            if (o.size() == 4 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2]) &&
                IsRegOrInt(o[3])) {
                line(o[0] + " = ((" + o[1] + " & " + o[2] + ") | (~" + o[1] + " & " +
                     o[3] + "));");
            } else {
                unhandled();
            }
        } else if (nm == "v_alignbit_b32") {
            // funnel shift right: dst = low 32 of ({hi:lo} >> (shift & 31)).
            if (o.size() == 4 && IsReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2]) &&
                IsRegOrInt(o[3])) {
                line(o[0] + " = (uint)(((((uint64_t)" + o[1] + ") << 32) | (uint64_t)" +
                     o[2] + ") >> (" + o[3] + " & 31u));");
            } else {
                unhandled();
            }
        } else if (nm == "global_load_dword" || nm == "flat_load_dword") {
            // dst = mem[addr_lo + offset]. First-slice flat model: the 64-bit
            // address pair's low dword is a byte offset into the global buffer.
            const std::string lo = (o.size() > 1) ? LowRegOfPair(o[1]) : "";
            if (o.size() >= 2 && IsVgpr(o[0]) && !lo.empty()) {
                uses_mem = true;
                line(o[0] + " = _xbsx_mem.Load(" + lo + FlatOffsetSuffix(o, 2) + ");");
            } else {
                unhandled();
            }
        } else if (nm == "global_store_dword" || nm == "flat_store_dword") {
            // mem[addr_lo + offset] = data.
            const std::string lo = o.empty() ? "" : LowRegOfPair(o[0]);
            if (o.size() >= 2 && !lo.empty() && IsVgpr(o[1])) {
                uses_mem = true;
                line("_xbsx_mem.Store(" + lo + FlatOffsetSuffix(o, 2) + ", " + o[1] + ");");
            } else {
                unhandled();
            }
        } else if (nm == "global_load_dwordx2" || nm == "global_load_dwordx4" ||
                   nm == "flat_load_dwordx2" || nm == "flat_load_dwordx4") {
            // dst pair = Load2/Load4; spread the vector components across regs.
            const int w = (nm.back() == '2') ? 2 : 4;
            const std::string alo = (o.size() > 1) ? LowRegOfPair(o[1]) : "";
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dstok = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) &&
                               dp == 'v' && (dhi - dlo + 1) == w;
            if (o.size() >= 2 && dstok && !alo.empty()) {
                uses_mem = true;
                const std::string tmp = "_m" + std::to_string(mem_tmp++);
                const char* comp = "xyzw";
                std::string code = "{ uint" + std::to_string(w) + " " + tmp +
                                   " = _xbsx_mem.Load" + std::to_string(w) + "(" + alo +
                                   FlatOffsetSuffix(o, 2) + ");";
                for (int i = 0; i < w; ++i) {
                    code += " v" + std::to_string(dlo + i) + " = " + tmp + "." +
                            std::string(1, comp[i]) + ";";
                }
                code += " }";
                line(code);
            } else {
                unhandled();
            }
        } else if (nm == "global_store_dwordx2" || nm == "global_store_dwordx4" ||
                   nm == "flat_store_dwordx2" || nm == "flat_store_dwordx4") {
            // mem[addr_lo + offset] = uintN(data regs).
            const int w = (nm.back() == '2') ? 2 : 4;
            const std::string alo = o.empty() ? "" : LowRegOfPair(o[0]);
            char sp = 0; int slo = 0, shi = 0;
            const bool srcok = o.size() > 1 && PairRange(o[1], &sp, &slo, &shi) &&
                               sp == 'v' && (shi - slo + 1) == w;
            if (o.size() >= 2 && !alo.empty() && srcok) {
                uses_mem = true;
                std::string vec = "uint" + std::to_string(w) + "(";
                for (int i = 0; i < w; ++i) {
                    vec += (i ? ", " : "") + ("v" + std::to_string(slo + i));
                }
                vec += ")";
                line("_xbsx_mem.Store" + std::to_string(w) + "(" + alo +
                     FlatOffsetSuffix(o, 2) + ", " + vec + ");");
            } else {
                unhandled();
            }
        } else if (nm == "ds_read_b32") {
            // dst = LDS[(addr + offset) >> 2]  (byte address -> dword index).
            const std::string a = (o.size() > 1) ? FirstToken(o[1]) : "";
            if (o.size() >= 2 && IsVgpr(o[0]) && IsVgpr(a)) {
                uses_lds = true;
                line(o[0] + " = _xbsx_lds[(" + a + FlatOffsetSuffix(o, 0) + ") >> 2];");
            } else {
                unhandled();
            }
        } else if (nm == "ds_write_b32") {
            // LDS[(addr + offset) >> 2] = data.
            const std::string a = o.empty() ? "" : FirstToken(o[0]);
            const std::string d = (o.size() > 1) ? FirstToken(o[1]) : "";
            if (o.size() >= 2 && IsVgpr(a) && IsVgpr(d)) {
                uses_lds = true;
                line("_xbsx_lds[(" + a + FlatOffsetSuffix(o, 0) + ") >> 2] = " + d + ";");
            } else {
                unhandled();
            }
        } else if (nm == "ds_read_b64" || nm == "ds_read_b128") {
            // multi-dword LDS read: compute the dword index once, spread consecutive
            // words across the destination register range.
            const int w = (nm.find("b128") != std::string::npos) ? 4 : 2;
            const std::string a = (o.size() > 1) ? FirstToken(o[1]) : "";
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dstok = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) &&
                               dp == 'v' && (dhi - dlo + 1) == w;
            if (o.size() >= 2 && dstok && IsVgpr(a)) {
                uses_lds = true;
                const std::string idx = "_l" + std::to_string(mem_tmp++);
                std::string code = "{ uint " + idx + " = (" + a + FlatOffsetSuffix(o, 0) +
                                   ") >> 2;";
                for (int i = 0; i < w; ++i) {
                    code += " v" + std::to_string(dlo + i) + " = _xbsx_lds[" + idx +
                            (i ? " + " + std::to_string(i) : "") + "];";
                }
                code += " }";
                line(code);
            } else {
                unhandled();
            }
        } else if (nm == "ds_write_b64" || nm == "ds_write_b128") {
            // multi-dword LDS write: index once, store consecutive source words.
            const int w = (nm.find("b128") != std::string::npos) ? 4 : 2;
            const std::string a = o.empty() ? "" : FirstToken(o[0]);
            char sp = 0; int slo = 0, shi = 0;
            const bool srcok = o.size() > 1 && PairRange(FirstToken(o[1]), &sp, &slo, &shi) &&
                               sp == 'v' && (shi - slo + 1) == w;
            if (o.size() >= 2 && IsVgpr(a) && srcok) {
                uses_lds = true;
                const std::string idx = "_l" + std::to_string(mem_tmp++);
                std::string code = "{ uint " + idx + " = (" + a + FlatOffsetSuffix(o, 0) +
                                   ") >> 2;";
                for (int i = 0; i < w; ++i) {
                    code += " _xbsx_lds[" + idx + (i ? " + " + std::to_string(i) : "") +
                            "] = v" + std::to_string(slo + i) + ";";
                }
                code += " }";
                line(code);
            } else {
                unhandled();
            }
        } else if (auto da = kDsAtomic.find(nm_base); da != kDsAtomic.end()) {
            // LDS atomic. No-return: Interlocked*(lds[idx], data). Return (_rtn):
            // Interlocked*(lds[idx], data, dst) — the 3-arg form writes the old value.
            const size_t base = has_rtn ? 1 : 0;  // _rtn shifts in a leading dst reg
            const std::string dst = has_rtn && !o.empty() ? FirstToken(o[0]) : "";
            const std::string a = o.size() > base ? FirstToken(o[base]) : "";
            const std::string d = o.size() > base + 1 ? FirstToken(o[base + 1]) : "";
            if (o.size() >= base + 2 && IsVgpr(a) && IsVgpr(d) && (!has_rtn || IsVgpr(dst))) {
                uses_lds = true;
                const std::string idx = "_xbsx_lds[(" + a + FlatOffsetSuffix(o, 0) + ") >> 2]";
                line(std::string(da->second) + "(" + idx + ", " + d +
                     (has_rtn ? ", " + dst : "") + ");");
            } else {
                unhandled();
            }
        } else if (auto ga = kGlobalAtomic.find(nm); ga != kGlobalAtomic.end()) {
            // Global atomic. No-return: operands are [addr_pair, data, off]. Return
            // (glc): [dst, addr_pair, data, off glc] — the 3-arg method returns old.
            const bool ret = !o.empty() && LowRegOfPair(o[0]).empty();  // dst-first form
            const size_t ai = ret ? 1 : 0;                              // addr-pair index
            const std::string dst = ret && !o.empty() ? FirstToken(o[0]) : "";
            const std::string alo = o.size() > ai ? LowRegOfPair(o[ai]) : "";
            const std::string d = o.size() > ai + 1 ? FirstToken(o[ai + 1]) : "";
            if (o.size() >= ai + 2 && !alo.empty() && IsVgpr(d) && (!ret || IsVgpr(dst))) {
                uses_mem = true;
                line("_xbsx_mem." + std::string(ga->second) + "(" + alo +
                     FlatOffsetSuffix(o, ai + 1) + ", " + d + (ret ? ", " + dst : "") + ");");
            } else {
                unhandled();
            }
        } else if (nm.rfind("s_buffer_load_dword", 0) == 0 || nm.rfind("s_load_dword", 0) == 0) {
            const std::string stmt = BuildScalarLoadStmt(nm, o, &mem_tmp, &uses_cb);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm.rfind("image_load", 0) == 0 || nm.rfind("image_store", 0) == 0 ||
                   nm.rfind("image_sample", 0) == 0 || nm.rfind("image_gather4", 0) == 0) {
            const std::string stmt = BuildImageOpStmt(
                in, nm, o, opts.stage, &img_tbl, &mem_tmp,
                [](const std::string& t) { return Rend(t); }, &uses_img);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (auto ba = kBufferAtomic.find(nm); ba != kBufferAtomic.end()) {
            // MUBUF atomic: [data, vaddr|off, srsrc(pair), soffset [+offset:N]], no-return.
            // With `glc` the data VGPR also receives the old value (3-arg Interlocked* form).
            // Modeled on the _xbsx_mem RWByteAddressBuffer, like global_atomic / buffer_store.
            bool glc = false;
            for (const std::string& t : o) if (t == "glc" || t.find(" glc") != std::string::npos) glc = true;
            if (o.size() >= 4 && IsVgpr(FirstToken(o[0])) && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                const std::string data = FirstToken(o[0]);
                const std::string addr = BufAddr(o, 1, 3);
                line("_xbsx_mem." + std::string(ba->second) + "(" + addr + ", " + data +
                     (glc ? ", " + data : "") + ");");
            } else {
                unhandled();
            }
        } else if (nm == "buffer_atomic_cmpswap") {
            // MUBUF compare-and-swap. VDATA is a dword PAIR {swap, cmp}: DATA0 = the new
            // value to store, DATA1 = the compare value; memory becomes swap iff memory ==
            // cmp. With `glc` the pre-op memory value returns into DATA0. -> the
            // RWByteAddressBuffer 4-arg InterlockedCompareExchange (writes the old value),
            // or InterlockedCompareStore (no return) without glc.
            bool glc = false;
            for (const std::string& t : o)
                if (t == "glc" || t.find(" glc") != std::string::npos) glc = true;
            const std::string swap = o.empty() ? "" : LowRegOfPair(FirstToken(o[0]));
            const std::string cmp = o.empty() ? "" : HighRegOfPair(FirstToken(o[0]));
            if (o.size() >= 4 && !swap.empty() && !cmp.empty() && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                const std::string addr = BufAddr(o, 1, 3);
                if (glc) {
                    line("_xbsx_mem.InterlockedCompareExchange(" + addr + ", " + cmp + ", " +
                         swap + ", " + swap + ");");
                } else {
                    line("_xbsx_mem.InterlockedCompareStore(" + addr + ", " + cmp + ", " +
                         swap + ");");
                }
            } else {
                unhandled();
            }
        } else if (nm == "buffer_load_dword") {
            // MUBUF load: dst, vaddr|off, srsrc(s[0:3]), soffset[+mods]. In a vertex
            // stage this is a vertex fetch from _xbsx_vtx (SRV); else the u1 UAV.
            if (o.size() >= 4 && IsVgpr(o[0]) && !LowRegOfPair(o[2]).empty()) {
                const char* buf = vtx_fetch ? "_xbsx_vtx" : "_xbsx_mem";
                (vtx_fetch ? uses_vtx : uses_mem) = true;
                line(o[0] + " = " + buf + ".Load(" + BufAddr(o, 1, 3) + ");");
            } else {
                unhandled();
            }
        } else if (nm == "buffer_store_dword") {
            // MUBUF store: data, vaddr|off, srsrc(s[0:3]), soffset[+mods].
            if (o.size() >= 4 && IsVgpr(o[0]) && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                line("_xbsx_mem.Store(" + BufAddr(o, 1, 3) + ", " + o[0] + ");");
            } else {
                unhandled();
            }
        } else if (nm == "buffer_load_dwordx2" || nm == "buffer_load_dwordx3" ||
                   nm == "buffer_load_dwordx4") {
            // MUBUF multi-dword load: LoadN into the destination register range.
            const int w = (nm.back() == '2') ? 2 : (nm.back() == '3') ? 3 : 4;
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dstok = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) &&
                               dp == 'v' && (dhi - dlo + 1) == w;
            if (o.size() >= 4 && dstok && !LowRegOfPair(o[2]).empty()) {
                const char* buf = vtx_fetch ? "_xbsx_vtx" : "_xbsx_mem";
                (vtx_fetch ? uses_vtx : uses_mem) = true;
                const std::string tmp = "_m" + std::to_string(mem_tmp++);
                const char* comp = "xyzw";
                std::string code = "{ uint" + std::to_string(w) + " " + tmp +
                                   " = " + buf + ".Load" + std::to_string(w) + "(" +
                                   BufAddr(o, 1, 3) + ");";
                for (int i = 0; i < w; ++i) {
                    code += " v" + std::to_string(dlo + i) + " = " + tmp + "." +
                            std::string(1, comp[i]) + ";";
                }
                code += " }";
                line(code);
            } else {
                unhandled();
            }
        } else if (nm == "buffer_load_ubyte" || nm == "buffer_load_sbyte" ||
                   nm == "buffer_load_ushort" || nm == "buffer_load_sshort" ||
                   nm == "buffer_store_byte" || nm == "buffer_store_short") {
            const std::string stmt = BuildSubDwordMubufStmt(
                nm, o, BufAddr(o, 1, 3), &mem_tmp,
                [](const std::string& t) { return Rend(t); }, &uses_mem);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm.rfind("buffer_load_format_", 0) == 0 ||
                   nm.rfind("buffer_store_format_", 0) == 0) {
            const std::string stmt = BuildFmtMubufStmt(
                nm, o, &mem_tmp, [](const std::string& t) { return Rend(t); },
                &uses_fbuf, &uses_rwfbuf);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm == "buffer_store_dwordx2" || nm == "buffer_store_dwordx4") {
            // MUBUF multi-dword store: pack the source register range into uintN.
            const int w = (nm.back() == '2') ? 2 : 4;
            char sp = 0; int slo = 0, shi = 0;
            const bool srcok = !o.empty() && PairRange(o[0], &sp, &slo, &shi) &&
                               sp == 'v' && (shi - slo + 1) == w;
            if (o.size() >= 4 && srcok && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                std::string vec = "uint" + std::to_string(w) + "(";
                for (int i = 0; i < w; ++i) {
                    vec += (i ? ", " : "") + ("v" + std::to_string(slo + i));
                }
                vec += ")";
                line("_xbsx_mem.Store" + std::to_string(w) + "(" + BufAddr(o, 1, 3) +
                     ", " + vec + ");");
            } else {
                unhandled();
            }
        } else if (nm.rfind("s_cmp_", 0) == 0) {
            // SALU compare writes the scalar condition code (SCC), modeled as uint 0/1.
            std::string cop;
            char dom = 0;
            const bool parsed = ParseVCmp("v_cmp_" + nm.substr(6), &cop, &dom);
            if (parsed && dom != 'f' && o.size() == 2 && IsValueOperand(o[0]) &&
                IsValueOperand(o[1])) {
                uses_scc = true;
                const std::string a = Rend(o[0]), b = Rend(o[1]);
                if (dom == 'u') {
                    line("scc = (" + a + " " + cop + " " + b + ") ? 1u : 0u;");
                } else {
                    line("scc = (asint(" + a + ") " + cop + " asint(" + b + ")) ? 1u : 0u;");
                }
            } else {
                unhandled();
            }
        } else if (nm.rfind("s_cmpk_", 0) == 0) {
            // SALU compare-with-immediate: same as s_cmp but the second operand is a sign/
            // zero-extended 16-bit literal (K). Writes SCC. Mnemonic tail after "s_cmpk_"
            // is "<op>_<type>" (e.g. "ge_u32"), so reuse the v_cmp parser.
            std::string cop;
            char dom = 0;
            const bool parsed = ParseVCmp("v_cmp_" + nm.substr(7), &cop, &dom);
            if (parsed && dom != 'f' && o.size() == 2 && IsValueOperand(o[0]) &&
                IsValueOperand(o[1])) {
                uses_scc = true;
                const std::string a = Rend(o[0]), b = Rend(o[1]);
                if (dom == 'u') {
                    line("scc = (" + a + " " + cop + " " + b + ") ? 1u : 0u;");
                } else {
                    line("scc = (asint(" + a + ") " + cop + " asint(" + b + ")) ? 1u : 0u;");
                }
            } else {
                unhandled();
            }
        } else if (nm == "s_bcnt1_i32_b64") {
            // Population count of a 64-bit scalar value held in an SGPR pair, into a single
            // SGPR. gfx1030 is wave32, so the pair is counted as its lo+hi dwords. A wave
            // mask held in a condition register (exec/vcc) is not bit-accurate in the
            // single-invocation model, so only the explicit SGPR-pair source is lowered.
            char sp = 0; int lo = 0, hi = 0;
            if (o.size() == 2 && IsReg(o[0]) && PairRange(o[1], &sp, &lo, &hi) && sp == 's') {
                line(o[0] + " = countbits(s" + std::to_string(lo) + ") + countbits(s" +
                     std::to_string(hi) + ");");
            } else {
                unhandled();
            }
        } else if (nm == "s_cselect_b64") {
            const std::string stmt = BuildMask64ScalarStmt(nm, o, &uses_scc, &uses_exec);
            if (!stmt.empty()) line(stmt);
            else unhandled();
        } else if (nm == "s_cselect_b32") {
            auto cv = [](const std::string& s) {
                return s == "-1" ? std::string("0xffffffffu") : s == "0" ? std::string("0u") : s;
            };
            if (o.size() == 3 && IsDest(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                uses_scc = true;
                line(Rend(o[0]) + " = scc ? " + cv(Rend(o[1])) + " : " + cv(Rend(o[2])) + ";");
            } else {
                unhandled();
            }
        } else if (nm == "v_cmpx_class_f32" || nm == "v_cmpx_class_f16") {
            const bool is16 = (nm == "v_cmpx_class_f16");
            size_t base = (o.size() == 3 && (IsCondReg(o[0]) || IsExecReg(o[0]))) ? 1 : 0;
            if (o.size() == base + 2 && IsValueOperand(o[base + 1])) {
                std::string val;
                if (is16) {
                    if (IsFloatLit(o[base])) val = "(f32tof16(" + o[base] + ") & 0xFFFFu)";
                    else if (IsValueOperand(o[base])) val = Rend(o[base]);
                } else {
                    if (IsIntLit(o[base])) val = Rend(o[base]);
                    else {
                        const std::string fm = FloatMod(o[base]);
                        if (!fm.empty()) val = "asuint(" + fm + ")";
                    }
                }
                if (!val.empty()) {
                    uses_exec = true;
                    uses_fclass = true;
                    const std::string fn = is16 ? "_xbsx_fclass16" : "_xbsx_fclass32";
                    line("exec = ((exec != 0u) && " + fn + "(" + val + ", " +
                         Rend(o[base + 1]) + ")) ? 1u : 0u;");
                } else {
                    unhandled();
                }
            } else {
                unhandled();
            }
        } else if (nm == "v_cmp_class_f32" || nm == "v_cmp_class_f16") {
            const bool is16 = (nm == "v_cmp_class_f16");
            if (o.size() == 3 && IsDest(o[0]) && IsValueOperand(o[2])) {
                std::string val;
                if (is16) {
                    if (IsFloatLit(o[1])) val = "(f32tof16(" + o[1] + ") & 0xFFFFu)";
                    else if (IsValueOperand(o[1])) val = Rend(o[1]);
                } else {
                    if (IsIntLit(o[1])) val = Rend(o[1]);
                    else {
                        const std::string fm = FloatMod(o[1]);
                        if (!fm.empty()) val = "asuint(" + fm + ")";
                    }
                }
                if (!val.empty()) {
                    uses_fclass = true;
                    const std::string fn = is16 ? "_xbsx_fclass16" : "_xbsx_fclass32";
                    line(Rend(o[0]) + " = " + fn + "(" + val + ", " + Rend(o[2]) +
                         ") ? 1u : 0u;");
                } else {
                    unhandled();
                }
            } else {
                unhandled();
            }
        } else if (nm.rfind("v_cmpx_", 0) == 0) {
            std::string cop;
            char dom = 0;
            bool neg = false;
            const bool parsed = ParseVCmp("v_cmp_" + nm.substr(7), &cop, &dom, &neg);
            size_t base = (o.size() == 3 && (IsCondReg(o[0]) || IsExecReg(o[0]))) ? 1 : 0;
            const bool have2 = o.size() == base + 2;
            auto rendId = [](const std::string& t) { return Rend(t); };
            std::string a, b;
            bool srcok = false;
            if (parsed && have2) {
                if (dom == 'f') {
                    a = FloatMod(o[base]); b = FloatMod(o[base + 1]);
                    srcok = !a.empty() && !b.empty();
                } else if (dom == 'h') {
                    a = HalfModWith(FirstToken(o[base]), 0, rendId);
                    b = HalfModWith(FirstToken(o[base + 1]), 0, rendId);
                    srcok = !a.empty() && !b.empty();
                } else if (IsValueOperand(o[base]) && IsValueOperand(o[base + 1])) {
                    a = Rend(o[base]); b = Rend(o[base + 1]);
                    srcok = true;
                }
            }
            if (srcok) {
                uses_exec = true;
                line("exec = ((exec != 0u) && " + FormatCmp(cop, dom, neg, a, b) + ") ? 1u : 0u;");
            } else {
                unhandled();
            }
        } else if (nm.rfind("v_cmp_", 0) == 0) {
            std::string cop;
            char dom = 0;
            bool neg = false;
            const bool parsed = ParseVCmp(nm, &cop, &dom, &neg);
            auto rendId = [](const std::string& t) { return Rend(t); };
            std::string a, b;
            bool srcok = false;
            if (parsed && o.size() == 3) {
                if (dom == 'f') {
                    a = FloatMod(o[1]); b = FloatMod(o[2]);
                    srcok = !a.empty() && !b.empty();
                } else if (dom == 'h') {
                    a = HalfModWith(FirstToken(o[1]), 0, rendId);
                    b = HalfModWith(FirstToken(o[2]), 0, rendId);
                    srcok = !a.empty() && !b.empty();
                } else if (IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                    a = Rend(o[1]); b = Rend(o[2]);
                    srcok = true;
                }
            }
            if (srcok && IsDest(o[0])) {
                line(Rend(o[0]) + " = " + FormatCmp(cop, dom, neg, a, b) + " ? 1u : 0u;");
            } else {
                unhandled();
            }
        } else if (nm == "v_cndmask_b32") {
            // select: dst = (cc != 0) ? src1 : src0  (GCN cndmask semantics).
            if (o.size() == 4 && IsReg(o[0]) && IsValueOperand(o[1]) &&
                IsValueOperand(o[2]) && IsDest(o[3])) {
                line(o[0] + " = (" + Rend(o[3]) + " != 0u) ? " + Rend(o[2]) + " : " +
                     Rend(o[1]) + ";");
            } else {
                unhandled();
            }
        } else if (opts.wave_native && nm == "v_readfirstlane_b32") {
            // Cross-lane: dst = value of src in the lowest active lane. At 32 lanes the
            // group is exactly one hardware wave, so the SM6 intrinsic is correct and
            // cheap; at >32 lanes it would only span one of several HW waves, so route
            // through a groupshared array indexed by the full group-thread id instead.
            if (o.size() == 2 && IsReg(o[0]) && IsReg(o[1])) {
                if (lanes <= 32) {
                    line(o[0] + " = WaveReadLaneFirst(" + o[1] + ");");
                } else {
                    uses_xlane = true;
                    line("{ _xbsx_xlane[_tid.x] = " + o[1] +
                         "; GroupMemoryBarrierWithGroupSync(); " + o[0] +
                         " = _xbsx_xlane[0]; GroupMemoryBarrierWithGroupSync(); }");
                }
            } else {
                unhandled();
            }
        } else if (opts.wave_native && nm == "v_readlane_b32") {
            // Cross-lane: dst = value of src at lane `laneSel` (SGPR/immediate). Same
            // 32-vs->32 split as readfirstlane.
            if (o.size() == 3 && IsReg(o[0]) && IsReg(o[1]) && IsRegOrInt(o[2])) {
                if (lanes <= 32) {
                    line(o[0] + " = WaveReadLaneAt(" + o[1] + ", " + o[2] + ");");
                } else {
                    uses_xlane = true;
                    line("{ _xbsx_xlane[_tid.x] = " + o[1] +
                         "; GroupMemoryBarrierWithGroupSync(); " + o[0] + " = _xbsx_xlane[" +
                         o[2] + "]; GroupMemoryBarrierWithGroupSync(); }");
                }
            } else {
                unhandled();
            }
        } else if (opts.wave_native && nm == "v_permlanex16_b32") {
            if (lanes <= 32) {
                const std::string stmt = Permlanex16Stmt(
                    o, false, o.empty() ? "" : o[0],
                    o.size() > 1 ? ("WaveReadLaneAt(" + o[1] + ", ") : "", ")");
                if (!stmt.empty()) line("{ uint _ln = WaveGetLaneIndex(); " + stmt + " }");
                else unhandled();
            } else {
                unhandled();
            }
        } else if (nm == "v_interp_p1_f32") {
            // First barycentric step of RDNA2 parameter interpolation. In HLSL the
            // rasterizer has already interpolated the attribute, so the final value is
            // produced by the p2 step; p1 is a handled no-op (its partial is unused).
            body << "    // interp p1 (implicit in HLSL): " << in.text << "\n";
            r.handled++;
        } else if (nm == "v_interp_p2_f32") {
            // Completes interpolation: dst = the interpolated attribute component.
            // Operands: vdst, vj (barycentric j, unused — interpolation is implicit),
            // attrN.c. Reads the pixel input struct field matching the vertex paramN.
            // Pixel stage only; the value is a float stored back as raw bits (asuint),
            // the RDNA convention a later float op reinterprets.
            int ai = 0;
            char comp = 0;
            const std::string attr = (o.size() >= 3) ? o[2] : "";
            if (opts.stage == Stage::Pixel && o.size() >= 3 && IsVgpr(o[0]) &&
                ParseAttr(attr, &ai, &comp)) {
                ps_in_params.insert(ai);
                line(o[0] + " = asuint(_in.param" + std::to_string(ai) + "." +
                     std::string(1, comp) + ");");
            } else {
                unhandled();
            }
        } else if (nm == "exp") {
            // Stage output export (graphics). Operand 0 is the export target; o[1..4]
            // are the four component sources — VGPRs holding float bit patterns (so
            // asfloat), or "off" (disabled -> 0). Trailing modifiers (done/vm) are
            // ignored; compr (packed fp16, two regs) is out of this slice. Targets:
            //   vertex:  pos0 -> _out.pos (SV_Position),  paramN -> _out.paramN
            //   pixel:   mrtN -> _out.mrtN (SV_Target[N]), mrtz -> _out.depth (SV_Depth)
            //   null (done marker) -> no-op.
            // exp only has meaning for a graphics stage; in a compute lift it's unhandled
            // (so the opcode-coverage counter flags a mis-staged program).
            bool compr = false;
            for (const auto& t : o) if (t == "compr") compr = true;
            const std::string tgt = o.empty() ? "" : o[0];
            auto comp4 = [&](size_t from) {
                std::string parts[4];
                for (int i = 0; i < 4; ++i) {
                    const std::string s = (o.size() > from + i) ? FirstToken(o[from + i]) : "off";
                    parts[static_cast<size_t>(i)] = IsVgpr(s) ? ("asfloat(" + s + ")") : "0.0";
                }
                return "float4(" + parts[0] + ", " + parts[1] + ", " + parts[2] + ", " +
                       parts[3] + ")";
            };
            auto idxAfter = [&](size_t pfx_len) {
                return std::atoi(tgt.c_str() + pfx_len);
            };
            if (compr || tgt.empty() || opts.stage == Stage::Compute) {
                unhandled();
            } else if (tgt == "null") {
                body << "    // export null (done marker): " << in.text << "\n";
                r.handled++;
            } else if (opts.stage == Stage::Vertex && tgt.rfind("pos", 0) == 0 &&
                       idxAfter(3) == 0) {
                exp_pos = true;
                line("_out.pos = " + comp4(1) + ";");
            } else if (opts.stage == Stage::Vertex && tgt.rfind("param", 0) == 0) {
                const int pi = idxAfter(5);
                exp_params.insert(pi);
                line("_out.param" + std::to_string(pi) + " = " + comp4(1) + ";");
            } else if (opts.stage == Stage::Pixel && tgt == "mrtz") {
                exp_depth = true;
                const std::string s = (o.size() > 1) ? FirstToken(o[1]) : "off";
                line(std::string("_out.depth = ") +
                     (IsVgpr(s) ? "asfloat(" + s + ")" : "0.0") + ";");
            } else if (opts.stage == Stage::Pixel && tgt.rfind("mrt", 0) == 0) {
                const int mi = idxAfter(3);
                exp_mrts.insert(mi);
                line("_out.mrt" + std::to_string(mi) + " = " + comp4(1) + ";");
            } else {
                unhandled();
            }
        } else {
            unhandled();
        }
    }
    // Safety: close any region whose end never arrived (malformed input). A loop gets
    // a `while(false)` so a stray open never produces an infinite loop.
    while (!region_stack.empty()) {
        const bool was_loop = region_stack.back().is_loop;
        region_stack.pop_back();
        body << (was_loop ? "    } while (false);\n" : "    }\n");
    }

    const bool compute = (opts.stage == Stage::Compute);
    std::ostringstream hlsl;
    hlsl << "// Auto-generated by shader_lifter (FIRST SLICE: partial RDNA2 coverage).\n"
         << "// stage=" << (compute ? "compute" : opts.stage == Stage::Vertex ? "vertex" : "pixel")
         << " handled=" << r.handled << " unhandled=" << r.unhandled << "\n";
    // Compute exposes its result through a UAV; a graphics stage returns a struct
    // (SV_Position/interpolants for vertex, SV_Target for pixel) instead, so the u0
    // output buffer is compute-only.
    if (compute) {
        hlsl << "RWStructuredBuffer<uint> _xbsx_out : register(u0);\n";
    }
    // Only declare the global-memory buffer when the program actually touches it,
    // so programs without memory ops keep a u0-only root signature (pso_demo).
    if (uses_mem) {
        hlsl << "RWByteAddressBuffer _xbsx_mem : register(u1);\n";
    }
    // Typed 2D render-target image (image_store) -> RWTexture2D<float4> at u2, after the
    // compute output (u0) and the byte-address memory buffer (u1). Emitted only when a
    // typed store is actually lowered.
    if (uses_img) {
        hlsl << "RWTexture2D<float4> _xbsx_img : register(u2);\n";
    }
    // Local Data Share -> groupshared array (32 KB, the gfx1030 per-group max),
    // emitted only when the program actually uses LDS.
    if (uses_lds) {
        hlsl << "groupshared uint _xbsx_lds[8192];\n";
    }
    // Constant buffer -> read-only ByteAddressBuffer (bound uniforms), emitted only
    // when the program reads one via s_buffer_load. Two binding shapes:
    //  - default (Model 1 / tables): a fixed-register SRV at t0, declared globally;
    //  - bindless (opts.bindless): nothing here — it's declared inside main() from
    //    ResourceDescriptorHeap (SM6.6 dynamic resources), see below.
    if (uses_cb && !opts.bindless) {
        hlsl << "ByteAddressBuffer _xbsx_cb : register(t0);\n";
    }
    // Vertex-fetch SRV (read-only vertex buffer, vertex stage). Tables: a fixed SRV at
    // t0; bindless: declared inside main from ResourceDescriptorHeap[0] (below). First-
    // slice assumption: a vertex-fetch VS does not also bind a CB/texture at slot 0.
    if (uses_vtx && !opts.bindless) {
        hlsl << "ByteAddressBuffer _xbsx_vtx : register(t0);\n";
    }
    // Typed 2D image -> Texture2D<uint4>. Flat-slot binding: the bound texture takes
    // the SRV slot after the CB (if any) — CB=0, texture=1 — the fixed-slot convention
    // that is also the heap index a dynamic-descriptor model would compute. Tables mode
    // declares it globally at register(tN); bindless declares it inside main() from
    // ResourceDescriptorHeap[N] (below). Only one texture is modeled in this slice.
    // Textures occupy flat SRV slots after the CB (CB=0 if present, then one per
    // texture in first-appearance order); samplers occupy the separate sampler heap,
    // slot == id. A sampled texture is float4 (filtered reads), a loaded one uint4.
    const int tex_base = uses_cb ? 1 : 0;
    const int fbuf_slot = tex_base + static_cast<int>(img_tbl.tex_ids.size());
    if (!opts.bindless) {
        for (const auto& kv : img_tbl.tex_ids) {
            const size_t idx = static_cast<size_t>(kv.second);
            const char* ty = img_tbl.tex_is_sampled[idx] ? "float4" : "uint4";
            hlsl << TexTypeForDim(img_tbl.tex_dims[idx]) << "<" << ty << "> _xbsx_tex"
                 << kv.second << " : register(t" << (tex_base + kv.second) << ");\n";
        }
        if (uses_fbuf) {
            hlsl << "Buffer<float4> _xbsx_fbuf : register(t" << fbuf_slot << ");\n";
        }
        if (uses_rwfbuf) {
            hlsl << "RWBuffer<float4> _xbsx_rwfbuf : register(u3);\n";
        }
        for (const auto& kv : img_tbl.samp_ids) {
            const bool isCmp = img_tbl.samp_is_cmp[static_cast<size_t>(kv.second)] != 0;
            hlsl << (isCmp ? "SamplerComparisonState" : "SamplerState") << " _xbsx_samp"
                 << kv.second << " : register(s" << kv.second << ");\n";
        }
    }
    if (uses_fclass) {
        EmitFclassHelpers(hlsl);
    }
    // Cross-lane groupshared scratch (Wave64 native path), one slot per lane.
    if (uses_xlane) {
        hlsl << "groupshared uint _xbsx_xlane[" << lanes << "];\n";
    }
    // Graphics stage I/O structs, declared from the recorded `exp` exports:
    //  - vertex out: SV_Position (always) + one TEXCOORD interpolant per exp paramN;
    //  - pixel out:  one SV_Target per exp mrtN, plus SV_Depth if exp mrtz occurred.
    // The matched pixel input mirrors the vertex interpolants; reading those into VGPRs
    // (the v_interp family) is a later slice, so the pixel entry takes only SV_Position
    // for now (a valid, unused-allowed input) and the struct carries the forward shape.
    if (opts.stage == Stage::Vertex) {
        hlsl << "struct _XbsxVSOut {\n    float4 pos : SV_Position;\n";
        for (int pi : exp_params) {
            hlsl << "    float4 param" << pi << " : TEXCOORD" << pi << ";\n";
        }
        if (!exp_pos) {
            hlsl << "    // note: program exported no pos0; SV_Position defaults to 0\n";
        }
        hlsl << "};\n";
    } else if (opts.stage == Stage::Pixel) {
        // Pixel input: SV_Position plus one interpolant per param the shader reads via
        // v_interp — TEXCOORD<n> matching the vertex stage's param<n> output semantic.
        hlsl << "struct _XbsxPSIn {\n    float4 pos : SV_Position;\n";
        for (int pi : ps_in_params) {
            hlsl << "    float4 param" << pi << " : TEXCOORD" << pi << ";\n";
        }
        hlsl << "};\n";
        hlsl << "struct _XbsxPSOut {\n";
        for (int mi : exp_mrts) {
            hlsl << "    float4 mrt" << mi << " : SV_Target" << mi << ";\n";
        }
        if (exp_depth) hlsl << "    float depth : SV_Depth;\n";
        hlsl << "};\n";
    }
    if (compute) {
        hlsl << "[numthreads(" << lanes << ", 1, 1)]\n"
             << "void main(uint3 _tid : SV_DispatchThreadID) {\n";
    } else if (opts.stage == Stage::Vertex) {
        hlsl << "_XbsxVSOut main(uint _vid : SV_VertexID) {\n"
             << "    _XbsxVSOut _out = (_XbsxVSOut)0;\n";
    } else {  // Pixel
        hlsl << "_XbsxPSOut main(_XbsxPSIn _in) {\n"
             << "    _XbsxPSOut _out = (_XbsxPSOut)0;\n";
    }
    if (!regs.empty()) {
        hlsl << "    uint ";
        bool first = true;
        for (const auto& rg : regs) {
            // Native wave: each thread is a lane, so seed v0 with the lane id (the
            // gfx compute-wave convention where v0 carries the local thread index);
            // vertex: v0 carries the vertex index at VS entry, so seed it with
            // SV_VertexID; every other register starts at 0. Scalar mode: all start at 0.
            const char* init = (opts.wave_native && rg == "v0")              ? " = _tid.x"
                               : (opts.stage == Stage::Vertex && rg == "v0") ? " = _vid"
                                                                             : " = 0";
            hlsl << (first ? "" : ", ") << rg << init;
            first = false;
        }
        hlsl << ";\n";
    }
    if (uses_scc) hlsl << "    uint scc = 0u;\n";   // scalar condition code
    if (uses_exec) hlsl << "    uint exec = 1u;\n";  // single-lane EXEC mask (lane starts active)
    // Bindless constant buffer: SM6.6 fetches the SRV descriptor from the shader-
    // visible heap by index (heap slot 0 = the bound CB, the flat-slot convention
    // that is also the index a future dynamic-descriptor model would compute). The
    // host must set D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED and
    // bind the heap; compile target must be cs_6_6.
    const int hb = opts.heap_slot_base;  // base added to bindless CBV/SRV heap slots
    if (uses_cb && opts.bindless) {
        hlsl << "    ByteAddressBuffer _xbsx_cb = ResourceDescriptorHeap[" << hb << "];\n";
    }
    if (uses_vtx && opts.bindless) {
        hlsl << "    ByteAddressBuffer _xbsx_vtx = ResourceDescriptorHeap[" << hb << "];\n";
    }
    if (opts.bindless) {
        for (const auto& kv : img_tbl.tex_ids) {
            const size_t idx = static_cast<size_t>(kv.second);
            const char* ty = img_tbl.tex_is_sampled[idx] ? "float4" : "uint4";
            hlsl << "    " << TexTypeForDim(img_tbl.tex_dims[idx]) << "<" << ty << "> _xbsx_tex"
                 << kv.second << " = ResourceDescriptorHeap[" << (hb + tex_base + kv.second)
                 << "];\n";
        }
        if (uses_fbuf) {
            hlsl << "    Buffer<float4> _xbsx_fbuf = ResourceDescriptorHeap["
                 << (hb + fbuf_slot) << "];\n";
        }
        if (uses_rwfbuf) {
            hlsl << "    RWBuffer<float4> _xbsx_rwfbuf = ResourceDescriptorHeap["
                 << (hb + fbuf_slot + (uses_fbuf ? 1 : 0)) << "];\n";
        }
        for (const auto& kv : img_tbl.samp_ids) {
            const bool isCmp = img_tbl.samp_is_cmp[static_cast<size_t>(kv.second)] != 0;
            hlsl << "    " << (isCmp ? "SamplerComparisonState" : "SamplerState")
                 << " _xbsx_samp" << kv.second << " = SamplerDescriptorHeap[" << kv.second
                 << "];\n";
        }
    }
    hlsl << body.str();
    if (compute) {
        // Expose the highest-numbered VGPR (then SGPR) as the output, skipping vcc/exec.
        std::string live = HighestNumbered(regs, 'v');
        if (live.empty()) live = HighestNumbered(regs, 's');
        if (live.empty()) live = "0u";
        hlsl << "    _xbsx_out[_tid.x] = " << live << ";\n"
             << "}\n";
    } else {
        // Graphics: the stage output struct is filled in-body by the exp exports.
        hlsl << "    return _out;\n}\n";
    }

    r.hlsl = hlsl.str();
    r.ok = true;
    return r;
}

LiftResult LiftProgramToHlslWaveNative(const Rdna2Program& prog, int wave_size) {
    LiftOptions opts;
    opts.wave_native = true;
    opts.lanes = (wave_size == 64) ? 64 : 32;  // Wave32 is RDNA2's native host mode
    return LiftProgramToHlsl(prog, opts);
}

LiftResult LiftProgramToHlslWave(const Rdna2Program& prog, int wave_size) {
    LiftResult r;
    const int N = (wave_size == 32) ? 32 : 64;

    std::set<std::string> vgprs, sgprs;
    bool uses_vcc = false;
    bool uses_scc = false;
    bool uses_any_helper = false;
    bool uses_pack_helper = false;
    bool uses_fclass = false;
    bool uses_mem = false;   // global-memory buffer (u1) touched?
    bool uses_lds = false;   // groupshared LDS array touched?
    bool uses_cb = false;    // constant buffer / scalar pointer load (t0) touched?
    bool uses_img = false;   // typed 2D image_store (u2) touched?
    bool uses_fbuf = false;
    bool uses_rwfbuf = false;
    size_t wmem_tmp = 0;     // unique temp counter for per-lane multi-dword loads
    ImageTable img_tbl;
    ScanImageMeta(prog, &img_tbl);

    for (const auto& in : prog.insts) {
        for (std::string op : in.operands) {
            if (!op.empty() && op.front() == '[') op.erase(0, 1);
            const size_t rb = op.find(']');
            if (rb != std::string::npos && op.find(':') == std::string::npos) op.erase(rb);
            const size_t a = op.find_first_not_of(" \t");
            if (a != std::string::npos && a > 0) op.erase(0, a);
            if (IsSrcScc(op)) { uses_scc = true; continue; }
            if (IsVgpr(op)) vgprs.insert(op);
            else if (IsSgpr(op)) sgprs.insert(op);
            else if (IsCondReg(op)) uses_vcc = true;
            else {
                // Pair/range operands (v[A:B]/s[A:B]) and "vN offset:K" / "vcc_lo dst_sel:..." fields.
                char p = 0; int lo = 0, hi = 0;
                if (PairRange(op, &p, &lo, &hi)) {
                    for (int i = lo; i <= hi && (i - lo) < 16; ++i) {
                        const std::string rn = std::string(1, p) + std::to_string(i);
                        (p == 'v' ? vgprs : sgprs).insert(rn);
                    }
                } else {
                    const std::string head = FirstToken(op);
                    if (head != op) {
                        if (IsSrcScc(head)) uses_scc = true;
                        else if (IsVgpr(head)) vgprs.insert(head);
                        else if (IsSgpr(head)) sgprs.insert(head);
                        else if (IsCondReg(head)) uses_vcc = true;
                    }
                }
            }
        }
        const std::string bmn = BaseMnemonic(in.mnemonic);
        // In Wave64, v_cndmask with an SGPR mask operand sK reads s[K:K+1]; v_cmp*/v_add_co*
        // with an SGPR mask operand writes s[K:K+1].
        auto addPairHi = [&](size_t idx) {
            if (N == 64 && in.operands.size() > idx) {
                const std::string mk = FirstToken(in.operands[idx]);
                if (IsSgpr(mk)) sgprs.insert("s" + std::to_string(std::atoi(mk.c_str() + 1) + 1));
            }
        };
        if (bmn == "v_cndmask_b32") addPairHi(3);
        else if (bmn.rfind("v_cmp_", 0) == 0 || bmn == "v_add_co_u32" ||
                 bmn == "v_sub_co_u32" || bmn == "v_subrev_co_u32" ||
                 bmn == "v_add_co_ci_u32") {
            addPairHi(bmn.rfind("v_cmp_", 0) == 0 ? 0 : 1);
            if (bmn == "v_add_co_ci_u32") addPairHi(4);
        }
    }

    // Per-lane operand render parameterized by lane var (default "L"): VGPR -> vN[L],
    // VCC/EXEC value reads pack to uint32 halves, src_scc -> scc, SGPR/imm as-is.
    auto rws = [&](const std::string& t) -> std::string {
        if (IsSrcScc(t)) { uses_scc = true; return "scc"; }
        if (t == "vcc" || t == "vcc_lo") { uses_vcc = true; uses_pack_helper = true; return "_xbsx_pack_lo(vcc)"; }
        if (t == "vcc_hi") { uses_vcc = true; uses_pack_helper = true; return "_xbsx_pack_hi(vcc)"; }
        if (t == "exec" || t == "exec_lo") { uses_pack_helper = true; return "_xbsx_pack_lo(exec)"; }
        if (t == "exec_hi") { uses_pack_helper = true; return "_xbsx_pack_hi(exec)"; }
        return t;
    };
    auto rwlAt = [&](const std::string& t, const std::string& lv) -> std::string {
        if (IsVgpr(t)) return t + "[" + lv + "]";
        return rws(t);
    };
    auto rwl = [&](const std::string& t) -> std::string { return rwlAt(t, "L"); };

    // Render bit `lv` of a 64-bit wave mask operand (`exec`, `vcc`, `s[lo:hi]`, `sK`,
    // or integer literal) as an HLSL bool expression. Returns "" if not a mask operand.
    auto maskBit = [&](const std::string& tok, const std::string& lv) -> std::string {
        if (IsExecReg(tok)) return "exec[" + lv + "]";
        if (IsCondReg(tok)) { uses_vcc = true; return "vcc[" + lv + "]"; }
        char p = 0; int lo = 0, hi = 0;
        if (PairRange(tok, &p, &lo, &hi) && p == 's' && (hi - lo) == 1) {
            const std::string slo = "s" + std::to_string(lo);
            const std::string shi = "s" + std::to_string(hi);
            if (N <= 32) return "(((" + slo + " >> " + lv + ") & 1u) != 0u)";
            return "(((" + lv + " < 32u ? (" + slo + " >> " + lv + ") : (" + shi +
                   " >> (" + lv + " - 32u))) & 1u) != 0u)";
        }
        if (IsSgpr(tok)) {
            if (N <= 32) return "(((" + tok + " >> " + lv + ") & 1u) != 0u)";
            const int k = std::atoi(tok.c_str() + 1);
            const std::string shi = "s" + std::to_string(k + 1);
            return "(((" + lv + " < 32u ? (" + tok + " >> " + lv + ") : (" + shi +
                   " >> (" + lv + " - 32u))) & 1u) != 0u)";
        }
        if (IsIntLit(tok)) {
            uint32_t lo32 = 0, hi32 = 0;
            ParseImm64(tok, &lo32, &hi32);
            if (lo32 == 0u && (N <= 32 || hi32 == 0u)) return "false";
            if (lo32 == 0xFFFFFFFFu && (N <= 32 || hi32 == 0xFFFFFFFFu)) return "true";
            if (N <= 32) {
                return "(((" + std::to_string(lo32) + "u >> " + lv + ") & 1u) != 0u)";
            }
            return "(((" + lv + " < 32u ? (" + std::to_string(lo32) + "u >> " + lv +
                   ") : (" + std::to_string(hi32) + "u >> (" + lv + " - 32u))) & 1u) != 0u)";
        }
        return "";
    };

    // Pack bool array `arr` ("exec" or "vcc") into an SGPR pair s[dlo:dhi].
    auto packMaskStmt = [&](const std::string& arr, int dlo, int dhi) -> std::string {
        const std::string mlo = "_ml" + std::to_string(wmem_tmp);
        const std::string mhi = "_mh" + std::to_string(wmem_tmp++);
        return "{ uint " + mlo + " = 0u, " + mhi + " = 0u; for (uint _k = 0; _k < " +
               std::to_string(N) + "u; ++_k) if (" + arr +
               "[_k]) { if (_k < 32u) " + mlo + " |= (1u << _k); else " + mhi +
               " |= (1u << (_k - 32u)); } s" + std::to_string(dlo) + " = " + mlo +
               "; s" + std::to_string(dhi) + " = " + mhi + "; }";
    };

    auto readWave64 = [&](const std::string& tok, std::string* lo, std::string* hi) -> bool {
        if (IsExecReg(tok)) {
            uses_pack_helper = true;
            *lo = "_xbsx_pack_lo(exec)";
            *hi = (N > 32) ? "_xbsx_pack_hi(exec)" : "0u";
            return true;
        }
        if (IsCondReg(tok)) {
            uses_vcc = true;
            uses_pack_helper = true;
            *lo = "_xbsx_pack_lo(vcc)";
            *hi = (N > 32) ? "_xbsx_pack_hi(vcc)" : "0u";
            return true;
        }
        char p = 0; int rlo = 0, rhi = 0;
        if (PairRange(tok, &p, &rlo, &rhi) && p == 's' && (rhi - rlo) == 1) {
            *lo = "s" + std::to_string(rlo);
            *hi = "s" + std::to_string(rhi);
            return true;
        }
        if (IsIntLit(tok)) {
            uint32_t vlo = 0, vhi = 0;
            ParseImm64(tok, &vlo, &vhi);
            *lo = std::to_string(vlo) + "u";
            *hi = std::to_string(vhi) + "u";
            return true;
        }
        return false;
    };

    std::unordered_map<std::string, size_t> label_index;
    std::set<std::string> loop_headers;
    std::unordered_map<std::string, size_t> loop_end;
    ComputeCfgMeta(prog, &label_index, &loop_headers, &loop_end);
    struct Region { bool is_loop; std::string label; };
    std::vector<Region> region_stack;

    std::ostringstream body;
    auto unhandled = [&](const std::string& m, const std::string& text) {
        r.unhandled++;
        r.unhandled_mnemonics.push_back(m);
        body << "    // UNHANDLED: " << text << "\n";
    };
    auto scalarLine = [&](const std::string& stmt, const std::string& text) {
        body << "    " << stmt << "  // " << text << "\n";
        r.handled++;
    };
    // EXEC-gated per-lane assignment: for L: if (exec[L]) vD[L] = expr.
    auto laneAssign = [&](const std::string& dst, const std::string& expr,
                          const std::string& text) {
        body << "    for (uint L = 0; L < " << N << "u; ++L) if (exec[L]) " << dst
             << "[L] = " << expr << ";  // " << text << "\n";
        r.handled++;
    };
    // EXEC-gated per-lane statement (e.g. a memory store): for L: if (exec[L]) stmt.
    auto laneStmt = [&](const std::string& stmt, const std::string& text) {
        body << "    for (uint L = 0; L < " << N << "u; ++L) if (exec[L]) " << stmt
             << "  // " << text << "\n";
        r.handled++;
    };

    for (size_t ii = 0; ii < prog.insts.size(); ++ii) {
        const Rdna2Inst& in = prog.insts[ii];
        const std::string nm = BaseMnemonic(in.mnemonic);
        const std::string nm_base = StripInfix(nm, "_rtn");  // atomic return form
        const bool has_rtn = (nm_base != nm);
        const auto& o = in.operands;
        const std::string& m = in.mnemonic;

        while (!in.label.empty() && !region_stack.empty() &&
               !region_stack.back().is_loop && region_stack.back().label == in.label) {
            region_stack.pop_back();
            body << "    }\n";
        }
        if (!in.label.empty() && loop_headers.count(in.label) &&
            (region_stack.empty() ||
             !(region_stack.back().is_loop && region_stack.back().label == in.label))) {
            body << "    [loop] do {  // loop " << in.label << "\n";
            region_stack.push_back({true, in.label});
        }

        if (in.is_branch) {
            const bool forward = !in.branch_target.empty() &&
                                 label_index.count(in.branch_target) &&
                                 label_index[in.branch_target] > ii;
            const bool backward = !in.branch_target.empty() &&
                                  label_index.count(in.branch_target) &&
                                  label_index[in.branch_target] <= ii;
            std::string taken;
            if (nm == "s_cbranch_vccz")        { taken = "!_xbsx_any(vcc)"; uses_vcc = true; uses_any_helper = true; }
            else if (nm == "s_cbranch_vccnz")  { taken = "_xbsx_any(vcc)";  uses_vcc = true; uses_any_helper = true; }
            else if (nm == "s_cbranch_scc0")   { taken = "scc == 0u"; uses_scc = true; }
            else if (nm == "s_cbranch_scc1")   { taken = "scc != 0u"; uses_scc = true; }
            else if (nm == "s_cbranch_execz")  { taken = "!_xbsx_any(exec)"; uses_any_helper = true; }
            else if (nm == "s_cbranch_execnz") { taken = "_xbsx_any(exec)";  uses_any_helper = true; }
            const std::string guard = NegateBranchTaken(taken);
            const size_t tgt_idx = forward ? label_index[in.branch_target] : 0;
            bool is_loop_break = false;
            if (forward && (nm == "s_branch" || !taken.empty())) {
                for (size_t ri = region_stack.size(); ri-- > 0;) {
                    if (region_stack[ri].is_loop) {
                        auto le = loop_end.find(region_stack[ri].label);
                        if (le != loop_end.end() && tgt_idx > le->second) {
                            bool inner_ok = true;
                            for (size_t rk = ri + 1; rk < region_stack.size(); ++rk) {
                                auto ile = label_index.find(region_stack[rk].label);
                                if (ile == label_index.end() || ile->second > tgt_idx) {
                                    inner_ok = false;
                                    break;
                                }
                            }
                            if (inner_ok) is_loop_break = true;
                        }
                        break;
                    }
                }
            }
            if (backward && !taken.empty() && !region_stack.empty() &&
                region_stack.back().is_loop && region_stack.back().label == in.branch_target) {
                body << "    } while (" << taken << ");  // " << in.text << "\n";
                region_stack.pop_back();
                r.handled++;
            } else if (forward && nm == "s_branch" && !region_stack.empty() &&
                       !region_stack.back().is_loop &&
                       ii + 1 < prog.insts.size() &&
                       prog.insts[ii + 1].label == region_stack.back().label) {
                body << "    } else {  // " << in.text << "\n";
                region_stack.back().label = in.branch_target;
                r.handled++;
            } else if (is_loop_break) {
                if (nm == "s_branch") {
                    scalarLine("break;", in.text);
                } else {
                    scalarLine("if (" + taken + ") break;", in.text);
                }
            } else if (forward && !guard.empty()) {
                body << "    if (" << guard << ") {  // " << in.text << "\n";
                region_stack.push_back({false, in.branch_target});
                r.handled++;
            } else {
                unhandled(m, in.text);
            }
            continue;
        }

        if (m.size() > 5 && m.compare(m.size() - 5, 5, "_sdwa") == 0) {
            const std::string base = BaseMnemonic(m.substr(0, m.size() - 5));
            const std::string stmt = BuildSdwaAssign(
                in, base, o, rwl, [&](const std::string&) { return std::string("vcc[L]"); },
                &uses_vcc);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (m.size() > 4 && m.compare(m.size() - 4, 4, "_dpp") == 0) {
            // Array-sim DPP: evaluate swizzled reads into a temp array across all N lanes
            // first (avoids RAW hazard when vD == vS), then commit active EXEC lanes.
            const std::string base = BaseMnemonic(m.substr(0, m.size() - 4));
            std::string laneExpr;
            int shiftN = 0, shiftDir = 0;
            ParseDppCtrl(in.text, &laneExpr, &shiftDir, &shiftN);
            const bool isMov = (base == "v_mov_b32");
            const std::string src0 = o.size() > 1 ? FirstToken(o[1]) : "";
            const std::string src1 = o.size() > 2 ? FirstToken(o[2]) : "";
            const auto ib = kIntBin.find(base);
            const auto mm = kMinMaxU.find(base);
            const bool okCommon = !o.empty() && IsVgpr(o[0]) && IsVgpr(src0) &&
                                  ((isMov && o.size() >= 2) ||
                                   (o.size() >= 3 && IsVgpr(src1) &&
                                    (ib != kIntBin.end() || mm != kMinMaxU.end())));
            auto applyOp = [&](const std::string& rd) {
                if (isMov) return rd;
                const std::string s1 = rwlAt(src1, "_ln");
                return (ib != kIntBin.end()) ? (rd + " " + ib->second + " " + s1)
                                             : (std::string(mm->second) + "(" + rd + ", " + s1 + ")");
            };
            if (okCommon && !laneExpr.empty()) {
                const std::string tmp = "_dpp" + std::to_string(wmem_tmp++);
                scalarLine("{ uint " + tmp + "[" + std::to_string(N) + "]; for (uint _ln = 0; _ln < " +
                           std::to_string(N) + "u; ++_ln) " + tmp + "[_ln] = " +
                           applyOp(src0 + "[" + laneExpr + "]") +
                           "; for (uint L = 0; L < " + std::to_string(N) +
                           "u; ++L) if (exec[L]) " + o[0] + "[L] = " + tmp + "[L]; }",
                           in.text);
            } else if (okCommon && shiftDir != 0 && shiftN > 0) {
                const std::string tmp = "_dpp" + std::to_string(wmem_tmp++);
                const std::string sn = std::to_string(shiftN) + "u";
                const std::string cond = (shiftDir < 0) ? ("_d >= " + sn)
                                                        : ("_d + " + sn + " <= 15u");
                const std::string inRow = (shiftDir < 0) ? ("_d - " + sn) : ("_d + " + sn);
                scalarLine("{ uint " + tmp + "[" + std::to_string(N) + "]; for (uint _ln = 0; _ln < " +
                           std::to_string(N) + "u; ++_ln) { uint _d = _ln & 15u; bool _ok = (" +
                           cond + "); uint _sl = (_ln & ~15u) | (_ok ? (" + inRow +
                           ") : _d); uint _v = _ok ? " + src0 + "[_sl] : 0u; " + tmp +
                           "[_ln] = " + applyOp("_v") + "; } for (uint L = 0; L < " +
                           std::to_string(N) + "u; ++L) if (exec[L]) " + o[0] + "[L] = " + tmp +
                           "[L]; }",
                           in.text);
            } else {
                unhandled(m, in.text);
            }
        } else if (nm == "v_permlanex16_b32") {
            const std::string tmp = "_pm" + std::to_string(wmem_tmp++);
            const std::string stmt = Permlanex16Stmt(
                o, true, tmp + "[_ln]",
                o.size() > 1 ? (o[1] + "[") : "", "]");
            if (!stmt.empty()) {
                scalarLine("{ uint " + tmp + "[" + std::to_string(N) + "]; for (uint _ln = 0; _ln < " +
                           std::to_string(N) + "u; ++_ln) { " + stmt +
                           " } for (uint L = 0; L < " + std::to_string(N) +
                           "u; ++L) if (exec[L]) " + o[0] + "[L] = " + tmp + "[L]; }",
                           in.text);
            } else {
                unhandled(m, in.text);
            }
        } else if (nm == "s_endpgm") {
            body << "    // program end (s_endpgm)\n";
            r.handled++;
        } else if (kNoOps.count(nm)) {
            body << "    // no-op: " << in.text << "\n";
            r.handled++;
        } else if (nm == "v_interp_p1_f32") {
            body << "    // interp p1 (implicit in HLSL): " << in.text << "\n";
            r.handled++;
        } else if (nm == "s_mov_b32" && o.size() == 2 && IsExecReg(o[0])) {
            if (IsIntLit(o[1])) {
                const bool on = !(o[1] == "0" || o[1] == "0x0" || o[1] == "0x00000000");
                scalarLine("for (uint L = 0; L < " + std::to_string(N) + "u; ++L) exec[L] = " +
                           (on ? "true" : "false") + ";", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_mov_b64") {
            char dp = 0, sp = 0; int dlo = 0, dhi = 0, slo = 0, shi = 0;
            const bool dpair = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) && dp == 's' &&
                               (dhi - dlo) == 1;
            const bool spair = o.size() > 1 && PairRange(o[1], &sp, &slo, &shi) && sp == 's' &&
                               (shi - slo) == 1;
            if (o.size() == 2 && IsExecReg(o[0])) {
                const std::string mb = maskBit(o[1], "L");
                if (!mb.empty()) {
                    scalarLine("for (uint L = 0; L < " + std::to_string(N) +
                               "u; ++L) exec[L] = " + mb + ";", in.text);
                } else { unhandled(m, in.text); }
            } else if (o.size() == 2 && IsCondReg(o[0])) {
                const std::string mb = maskBit(o[1], "L");
                if (!mb.empty()) {
                    uses_vcc = true;
                    scalarLine("for (uint L = 0; L < " + std::to_string(N) +
                               "u; ++L) vcc[L] = " + mb + ";", in.text);
                } else { unhandled(m, in.text); }
            } else if (dpair && spair) {
                scalarLine("s" + std::to_string(dlo) + " = s" + std::to_string(slo) + "; s" +
                           std::to_string(dhi) + " = s" + std::to_string(shi) + ";", in.text);
            } else if (dpair && o.size() == 2 && (IsExecReg(o[1]) || IsCondReg(o[1]))) {
                if (IsCondReg(o[1])) uses_vcc = true;
                scalarLine(packMaskStmt(IsExecReg(o[1]) ? "exec" : "vcc", dlo, dhi), in.text);
            } else if (dpair && o.size() == 2 && IsIntLit(o[1])) {
                uint32_t lo = 0, hi = 0;
                ParseImm64(o[1], &lo, &hi);
                scalarLine("s" + std::to_string(dlo) + " = " + std::to_string(lo) + "u; s" +
                           std::to_string(dhi) + " = " + std::to_string(hi) + "u;", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_or_saveexec_b64" || nm == "s_and_saveexec_b64" ||
                   nm == "s_andn2_saveexec_b64") {
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dpair = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) && dp == 's' &&
                               (dhi - dlo) == 1;
            const std::string mb = (o.size() == 2) ? maskBit(o[1], "L") : "";
            if (dpair && !mb.empty()) {
                uses_any_helper = true;
                uses_scc = true;
                const std::string nx = "_nx" + std::to_string(wmem_tmp++);
                const std::string comb =
                    (nm == "s_or_saveexec_b64")    ? ("exec[L] || (" + mb + ")")
                    : (nm == "s_and_saveexec_b64") ? ("exec[L] && (" + mb + ")")
                                                   : ("(" + mb + ") && !exec[L]");
                scalarLine("{ bool " + nx + "[" + std::to_string(N) + "]; for (uint L = 0; L < " +
                           std::to_string(N) + "u; ++L) " + nx + "[L] = " + comb + "; " +
                           packMaskStmt("exec", dlo, dhi) + " for (uint L = 0; L < " +
                           std::to_string(N) + "u; ++L) exec[L] = " + nx +
                           "[L]; scc = _xbsx_any(exec) ? 1u : 0u; }", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_andn2_b64" || nm == "s_and_b64" || nm == "s_or_b64" ||
                   nm == "s_xor_b64") {
            char dp = 0; int dlo = 0, dhi = 0;
            if (!o.empty() && PairRange(o[0], &dp, &dlo, &dhi) && dp == 's' && (dhi - dlo) == 1) {
                std::string alo, ahi, blo, bhi;
                if (o.size() == 3 && readWave64(o[1], &alo, &ahi) && readWave64(o[2], &blo, &bhi)) {
                    uses_scc = true;
                    std::string elo, ehi;
                    if (nm == "s_and_b64")       { elo = "(" + alo + ") & (" + blo + ")";  ehi = "(" + ahi + ") & (" + bhi + ")"; }
                    else if (nm == "s_or_b64")   { elo = "(" + alo + ") | (" + blo + ")";  ehi = "(" + ahi + ") | (" + bhi + ")"; }
                    else if (nm == "s_xor_b64")  { elo = "(" + alo + ") ^ (" + blo + ")";  ehi = "(" + ahi + ") ^ (" + bhi + ")"; }
                    else                         { elo = "(" + alo + ") & ~(" + blo + ")"; ehi = "(" + ahi + ") & ~(" + bhi + ")"; }
                    scalarLine("{ uint _lo = " + elo + "; uint _hi = " + ehi + "; s" +
                               std::to_string(dlo) + " = _lo; s" + std::to_string(dhi) +
                               " = _hi; scc = ((_lo | _hi) != 0u) ? 1u : 0u; }", in.text);
                } else { unhandled(m, in.text); }
            } else {
                const std::string a = (o.size() == 3) ? maskBit(o[1], "L") : "";
                const std::string b = (o.size() == 3) ? maskBit(o[2], "L") : "";
                if (!a.empty() && !b.empty() && (IsExecReg(o[0]) || IsCondReg(o[0]))) {
                    if (IsCondReg(o[0])) uses_vcc = true;
                    uses_any_helper = true;
                    uses_scc = true;
                    const char* arr = IsExecReg(o[0]) ? "exec" : "vcc";
                    const std::string expr =
                        (nm == "s_andn2_b64") ? ("(" + a + ") && !(" + b + ")")
                        : (nm == "s_and_b64") ? ("(" + a + ") && (" + b + ")")
                        : (nm == "s_or_b64")  ? ("(" + a + ") || (" + b + ")")
                                              : ("(" + a + ") != (" + b + ")");
                    scalarLine("for (uint L = 0; L < " + std::to_string(N) + "u; ++L) " + arr +
                               "[L] = " + expr + "; scc = _xbsx_any(" + arr + ") ? 1u : 0u;", in.text);
                } else { unhandled(m, in.text); }
            }
        } else if (nm == "s_bfm_b64") {
            if (o.size() == 3 && IsExecReg(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                scalarLine("{ uint _nb = (" + o[1] + ") & 63u; uint _off = (" + o[2] +
                           ") & 63u; for (uint L = 0; L < " + std::to_string(N) +
                           "u; ++L) exec[L] = (_nb > 0u) && (L >= _off) && ((L - _off) < _nb); }",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_bitreplicate_b64_b32") {
            if (o.size() == 2 && IsExecReg(o[0]) && IsRegOrInt(o[1])) {
                scalarLine("{ uint _sr = " + o[1] + "; for (uint L = 0; L < " + std::to_string(N) +
                           "u; ++L) exec[L] = ((_sr >> (L >> 1u)) & 1u) != 0u; }", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_bcnt1_i32_b64") {
            char sp = 0; int lo = 0, hi = 0;
            if (o.size() == 2 && IsSgpr(o[0]) && (IsExecReg(o[1]) || IsCondReg(o[1]))) {
                if (IsCondReg(o[1])) uses_vcc = true;
                const char* arr = IsExecReg(o[1]) ? "exec" : "vcc";
                const std::string c = "_bc" + std::to_string(wmem_tmp++);
                scalarLine("{ uint " + c + " = 0u; for (uint L = 0; L < " + std::to_string(N) +
                           "u; ++L) if (" + arr + "[L]) ++" + c + "; " + o[0] + " = " + c + "; }",
                           in.text);
            } else if (o.size() == 2 && IsSgpr(o[0]) && PairRange(o[1], &sp, &lo, &hi) &&
                       sp == 's') {
                scalarLine(o[0] + " = countbits(s" + std::to_string(lo) + ") + countbits(s" +
                           std::to_string(hi) + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_cselect_b64" || nm == "s_cselect_b32") {
            auto cv = [](const std::string& s) {
                return s == "-1" ? std::string("0xffffffffu") : s == "0" ? std::string("0u") : s;
            };
            char dp = 0; int dlo = 0, dhi = 0;
            if (nm == "s_cselect_b64" && o.size() == 3 && (IsCondReg(o[0]) || IsExecReg(o[0]))) {
                const std::string a = maskBit(o[1], "L"), b = maskBit(o[2], "L");
                if (!a.empty() && !b.empty()) {
                    uses_scc = true;
                    if (IsCondReg(o[0])) uses_vcc = true;
                    const char* arr = IsExecReg(o[0]) ? "exec" : "vcc";
                    scalarLine("for (uint L = 0; L < " + std::to_string(N) + "u; ++L) " + arr +
                               "[L] = (scc != 0u) ? (" + a + ") : (" + b + ");", in.text);
                } else { unhandled(m, in.text); }
            } else if (nm == "s_cselect_b64" && o.size() == 3 &&
                       PairRange(o[0], &dp, &dlo, &dhi) && dp == 's' && (dhi - dlo) == 1) {
                std::string alo, ahi, blo, bhi;
                if (readWave64(o[1], &alo, &ahi) && readWave64(o[2], &blo, &bhi)) {
                    uses_scc = true;
                    scalarLine("{ bool _t = (scc != 0u); s" + std::to_string(dlo) + " = _t ? " +
                               alo + " : " + blo + "; s" + std::to_string(dhi) + " = _t ? " +
                               ahi + " : " + bhi + "; }", in.text);
                } else { unhandled(m, in.text); }
            } else if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                uses_scc = true;
                scalarLine(o[0] + " = (scc != 0u) ? " + cv(rws(o[1])) + " : " + cv(rws(o[2])) + ";", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm.rfind("s_cmp_", 0) == 0 || nm.rfind("s_cmpk_", 0) == 0) {
            const size_t pfx = (nm.rfind("s_cmpk_", 0) == 0) ? 7 : 6;
            std::string cop; char dom = 0;
            const bool parsed = ParseVCmp("v_cmp_" + nm.substr(pfx), &cop, &dom);
            if (parsed && dom != 'f' && dom != 'h' && o.size() == 2 &&
                IsValueOperand(o[0]) && IsValueOperand(o[1])) {
                uses_scc = true;
                const std::string a = rws(o[0]), b = rws(o[1]);
                scalarLine("scc = " + FormatCmp(cop, dom, false, a, b) + " ? 1u : 0u;", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_abs_i32") {
            if (o.size() == 2 && IsSgpr(o[0]) && IsValueOperand(o[1])) {
                uses_scc = true;
                scalarLine("{ int _v = abs(asint(" + rws(o[1]) + ")); " + o[0] +
                           " = asuint(_v); scc = (_v != 0) ? 1u : 0u; }", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_absdiff_i32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                uses_scc = true;
                scalarLine("{ int _v = abs(asint(" + rws(o[1]) + ") - asint(" + rws(o[2]) +
                           ")); " + o[0] + " = asuint(_v); scc = (_v != 0) ? 1u : 0u; }", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_lshl1_add_u32" || nm == "s_lshl2_add_u32" ||
                   nm == "s_lshl3_add_u32" || nm == "s_lshl4_add_u32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                const char sh = nm[6];
                scalarLine(o[0] + " = (" + rws(o[1]) + " << " + std::string(1, sh) + "u) + " +
                           rws(o[2]) + ";", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_bfe_u32" || nm == "s_bfe_i32") {
            const std::string stmt = BuildScalarBfeStmt(nm == "s_bfe_i32", o, rws, &uses_scc);
            if (!stmt.empty()) scalarLine(stmt, in.text);
            else unhandled(m, in.text);
        } else if (nm.rfind("s_buffer_load_dword", 0) == 0 || nm.rfind("s_load_dword", 0) == 0) {
            const std::string stmt = BuildScalarLoadStmt(nm, o, &wmem_tmp, &uses_cb);
            if (!stmt.empty()) scalarLine(stmt, in.text);
            else unhandled(m, in.text);
        } else if (nm == "s_bfm_b32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                scalarLine(o[0] + " = ((1u << (" + o[1] + " & 31u)) - 1u) << (" + o[2] + " & 31u);",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_lshl_b64" || nm == "v_lshrrev_b64") {
            const bool left = (nm == "s_lshl_b64");
            const char want = left ? 's' : 'v';
            const int si = left ? 1 : 2, ni = left ? 2 : 1;
            char dp = 0, sp = 0; int dlo = 0, dhi = 0, slo = 0, shi = 0;
            const bool dok = o.size() == 3 && PairRange(o[0], &dp, &dlo, &dhi) && dp == want && (dhi - dlo) == 1;
            const bool sok = o.size() == 3 && PairRange(o[si], &sp, &slo, &shi) && sp == want && (shi - slo) == 1;
            if (dok && sok && IsRegOrInt(o[ni])) {
                const std::string P(1, want);
                const std::string suf = left ? "" : "[L]";
                const std::string dL = P + std::to_string(dlo) + suf, dH = P + std::to_string(dhi) + suf;
                const std::string sL = P + std::to_string(slo) + suf, sH = P + std::to_string(shi) + suf;
                const std::string nExpr = left ? o[ni] : rwl(o[ni]);
                std::string branch;
                if (left) {
                    branch = "if (_n < 32u) { _rlo = _lo << _n; _rhi = (_hi << _n) | "
                             "(_n == 0u ? 0u : (_lo >> (32u - _n))); } "
                             "else { _rlo = 0u; _rhi = _lo << (_n - 32u); }";
                } else {
                    branch = "if (_n < 32u) { _rlo = (_lo >> _n) | "
                             "(_n == 0u ? 0u : (_hi << (32u - _n))); _rhi = _hi >> _n; } "
                             "else { _rlo = _hi >> (_n - 32u); _rhi = 0u; }";
                }
                const std::string stmt = "{ uint _n = (" + nExpr + ") & 63u; uint _lo = " + sL +
                                         "; uint _hi = " + sH + "; uint _rlo, _rhi; " + branch +
                                         " " + dL + " = _rlo; " + dH + " = _rhi; }";
                if (left) scalarLine(stmt, in.text);
                else laneStmt(stmt, in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cmpx_class_f32" || nm == "v_cmpx_class_f16") {
            const bool is16 = (nm == "v_cmpx_class_f16");
            const size_t base = (o.size() == 3 && (IsCondReg(o[0]) || IsExecReg(o[0]))) ? 1 : 0;
            if (o.size() == base + 2 && IsValueOperand(o[base + 1])) {
                std::string val;
                if (is16) {
                    if (IsFloatLit(o[base])) val = "(f32tof16(" + o[base] + ") & 0xFFFFu)";
                    else if (IsValueOperand(o[base])) val = rwl(o[base]);
                } else {
                    if (IsIntLit(o[base])) val = rwl(o[base]);
                    else {
                        const std::string fm = FloatModWith(o[base], rwl);
                        if (!fm.empty()) val = "asuint(" + fm + ")";
                    }
                }
                if (!val.empty()) {
                    uses_fclass = true;
                    const std::string fn = is16 ? "_xbsx_fclass16" : "_xbsx_fclass32";
                    scalarLine("for (uint L = 0; L < " + std::to_string(N) + "u; ++L) exec[L] = exec[L] && " +
                               fn + "(" + val + ", " + rwl(o[base + 1]) + ");", in.text);
                } else { unhandled(m, in.text); }
            } else { unhandled(m, in.text); }
        } else if (nm.rfind("v_cmpx_", 0) == 0) {
            std::string cop; char dom = 0; bool neg = false;
            const bool parsed = ParseVCmp("v_cmp_" + nm.substr(7), &cop, &dom, &neg);
            const size_t base = (o.size() == 3 && (IsCondReg(o[0]) || IsExecReg(o[0]))) ? 1 : 0;
            if (parsed && o.size() == base + 2) {
                std::string cmp;
                if (dom == 'f') {
                    const std::string a = FloatModWith(o[base], rwl), b = FloatModWith(o[base + 1], rwl);
                    if (!a.empty() && !b.empty()) cmp = FormatCmp(cop, dom, neg, a, b);
                } else if (dom == 'h') {
                    const std::string a = HalfModWith(FirstToken(o[base]), 0, rwl);
                    const std::string b = HalfModWith(FirstToken(o[base + 1]), 0, rwl);
                    if (!a.empty() && !b.empty()) cmp = FormatCmp(cop, dom, neg, a, b);
                } else if (IsValueOperand(o[base]) && IsValueOperand(o[base + 1])) {
                    cmp = FormatCmp(cop, dom, neg, rwl(o[base]), rwl(o[base + 1]));
                }
                if (!cmp.empty()) {
                    scalarLine("for (uint L = 0; L < " + std::to_string(N) +
                               "u; ++L) exec[L] = exec[L] && " + cmp + ";", in.text);
                } else { unhandled(m, in.text); }
            } else { unhandled(m, in.text); }
        } else if (nm == "v_mov_b32") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsValueOperand(o[1])) {
                laneAssign(o[0], rwl(o[1]), in.text);
            } else if (o.size() == 2 && IsVgpr(o[0]) && IsFloatLit(o[1])) {
                laneAssign(o[0], "asuint(" + o[1] + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_mov_b32") {
            if (o.size() == 2 && IsSgpr(o[0]) && IsValueOperand(o[1])) {
                scalarLine(o[0] + " = " + rws(o[1]) + ";", in.text);
            } else if (o.size() == 2 && IsSgpr(o[0]) && IsFloatLit(o[1])) {
                scalarLine(o[0] + " = asuint(" + o[1] + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_xad_u32") {
            if (o.size() == 4 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2]) &&
                IsValueOperand(o[3])) {
                laneAssign(o[0], "(" + rwl(o[1]) + " ^ " + rwl(o[2]) + ") + " + rwl(o[3]), in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_subrev_nc_u32") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                laneAssign(o[0], rwl(o[2]) + " - " + rwl(o[1]), in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_add_co_u32" || nm == "v_sub_co_u32" || nm == "v_subrev_co_u32") {
            const bool isSub = (nm != "v_add_co_u32");
            const bool isRev = (nm == "v_subrev_co_u32");
            if (o.size() == 4 && IsVgpr(o[0]) && (IsCondReg(o[1]) || IsSgpr(o[1])) &&
                IsValueOperand(o[2]) && IsValueOperand(o[3])) {
                const std::string a = rwl(o[isRev ? 3 : 2]), b = rwl(o[isRev ? 2 : 3]);
                const std::string opSt = isSub
                    ? ("uint _a = " + a + "; uint _b = " + b + "; " + o[0] + "[L] = _a - _b; bool _c = (_a < _b);")
                    : ("uint _a = " + a + "; uint _s = _a + " + b + "; " + o[0] + "[L] = _s; bool _c = (_s < _a);");
                if (IsCondReg(o[1])) {
                    uses_vcc = true;
                    laneStmt("{ " + opSt + " vcc[L] = _c; }", in.text);
                } else {
                    const int sk = std::atoi(o[1].c_str() + 1);
                    std::string tail = o[1] + " = _clo;";
                    if (N == 64) tail += " s" + std::to_string(sk + 1) + " = _chi;";
                    scalarLine("{ uint _clo = 0u, _chi = 0u; for (uint L = 0; L < " + std::to_string(N) +
                               "u; ++L) if (exec[L]) { " + opSt +
                               " if (_c) { if (L < 32u) _clo |= (1u << L); else _chi |= (1u << (L - 32u)); } } " +
                               tail + " }", in.text);
                }
            } else { unhandled(m, in.text); }
        } else if (nm == "v_add_co_ci_u32") {
            const std::string ciExpr = (o.size() == 5)
                ? (IsCondReg(o[4]) ? (uses_vcc = true, std::string("vcc[L]")) : maskBit(o[4], "L"))
                : "";
            if (o.size() == 5 && IsVgpr(o[0]) && (IsCondReg(o[1]) || IsSgpr(o[1])) &&
                IsValueOperand(o[2]) && IsValueOperand(o[3]) && !ciExpr.empty()) {
                const std::string a = rwl(o[2]), b = rwl(o[3]);
                const std::string opSt = "uint _ci = (" + ciExpr + ") ? 1u : 0u; uint _a = " + a +
                                         "; uint _s = _a + " + b + "; bool _c1 = (_s < _a); uint _s2 = _s + _ci; " +
                                         o[0] + "[L] = _s2; bool _c = _c1 || (_s2 < _s);";
                if (IsCondReg(o[1])) {
                    uses_vcc = true;
                    laneStmt("{ " + opSt + " vcc[L] = _c; }", in.text);
                } else {
                    const int sk = std::atoi(o[1].c_str() + 1);
                    std::string tail = o[1] + " = _clo;";
                    if (N == 64) tail += " s" + std::to_string(sk + 1) + " = _chi;";
                    scalarLine("{ uint _clo = 0u, _chi = 0u; for (uint L = 0; L < " + std::to_string(N) +
                               "u; ++L) if (exec[L]) { " + opSt +
                               " if (_c) { if (L < 32u) _clo |= (1u << L); else _chi |= (1u << (L - 32u)); } } " +
                               tail + " }", in.text);
                }
            } else { unhandled(m, in.text); }
        } else if (auto ib = kIntBin.find(nm); ib != kIntBin.end()) {
            if (o.size() == 3 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                laneAssign(o[0], rwl(o[1]) + " " + ib->second + " " + rwl(o[2]), in.text);
            } else if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                scalarLine(o[0] + " = " + rws(o[1]) + " " + ib->second + " " + rws(o[2]) + ";", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_ldexp_f32") {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string b = (o.size() > 2) ? BaseOperand(o[2], &clamp) : "";
            if (o.size() == 3 && IsVgpr(o[0]) && !a.empty() && IsValueOperand(b)) {
                std::string rhs = "ldexp(" + a + ", (float)asint(" + rwl(b) + "))";
                if (clamp) rhs = "saturate(" + rhs + ")";
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto fb = kFloatBin.find(nm); fb != kFloatBin.end()) {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string b = (o.size() > 2) ? FloatModWith(BaseOperand(o[2], &clamp), rwl) : "";
            if (o.size() == 3 && IsVgpr(o[0]) && !a.empty() && !b.empty()) {
                std::string rhs = a + " " + fb->second + " " + b;
                if (clamp) rhs = "saturate(" + rhs + ")";
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto fmm = kFloatMinMax.find(nm); fmm != kFloatMinMax.end()) {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string b = (o.size() > 2) ? FloatModWith(BaseOperand(o[2], &clamp), rwl) : "";
            if (o.size() == 3 && IsVgpr(o[0]) && !a.empty() && !b.empty()) {
                std::string rhs = std::string(fmm->second) + "(" + a + ", " + b + ")";
                if (clamp) rhs = "saturate(" + rhs + ")";
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto mmu = kMinMaxU.find(nm); mmu != kMinMaxU.end()) {
            if (o.size() == 3 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                laneAssign(o[0], std::string(mmu->second) + "(" + rwl(o[1]) + ", " + rwl(o[2]) + ")",
                           in.text);
            } else if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                scalarLine(o[0] + " = " + mmu->second + "(" + rws(o[1]) + ", " + rws(o[2]) + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto mms = kMinMaxS.find(nm); mms != kMinMaxS.end()) {
            if (o.size() == 3 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                laneAssign(o[0], "asuint(" + std::string(mms->second) + "(asint(" + rwl(o[1]) +
                                     "), asint(" + rwl(o[2]) + ")))", in.text);
            } else if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                scalarLine(o[0] + " = asuint(" + mms->second + "(asint(" + rws(o[1]) + "), asint(" +
                           rws(o[2]) + ")));", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto fu = kFloatUnary.find(nm); fu != kFloatUnary.end()) {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatModWith(BaseOperand(o[1], &clamp), rwl) : "";
            if (o.size() == 2 && IsVgpr(o[0]) && !a.empty()) {
                laneAssign(o[0], "asuint(" + BuildFloatUnaryRhs(nm, fu->second, a, clamp) + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (kFloatFma.count(nm)) {
            bool clamp = false;
            const std::string s0 = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string s1 = (o.size() > 2) ? FloatModWith(o[2], rwl) : "";
            const std::string s2 = (o.size() > 3) ? FloatModWith(BaseOperand(o[3], &clamp), rwl) : "";
            if (o.size() == 4 && IsVgpr(o[0]) && !s0.empty() && !s1.empty() && !s2.empty()) {
                std::string rhs = s0 + " * " + s1 + " + " + s2;
                if (clamp) rhs = "saturate(" + rhs + ")";
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_fmac_f32" || nm == "v_mac_f32") {
            bool clamp = false;
            const std::string s0 = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string s1 = (o.size() > 2) ? FloatModWith(BaseOperand(o[2], &clamp), rwl) : "";
            if (o.size() == 3 && IsVgpr(o[0]) && !s0.empty() && !s1.empty()) {
                std::string rhs = "asfloat(" + rwl(o[0]) + ") + " + s0 + " * " + s1;
                if (clamp) rhs = "saturate(" + rhs + ")";
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_fmamk_f32" || nm == "v_fmaak_f32") {
            const bool mid = (nm == "v_fmamk_f32");
            const std::string s0 = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string s1 = (o.size() > 2) ? FloatModWith(o[2], rwl) : "";
            const std::string s2 = (o.size() > 3) ? FloatModWith(o[3], rwl) : "";
            if (o.size() == 4 && IsVgpr(o[0]) && !s0.empty() && !s1.empty() && !s2.empty()) {
                const std::string rhs = mid ? (s0 + " * " + s1 + " + " + s2)
                                            : (s0 + " * " + s1 + " + " + s2);
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_fma_mix_f32" || nm == "v_fma_mixlo_f16" ||
                   nm == "v_fma_mixhi_f16") {
            const std::string stmt = BuildFmaMixStmt(in, nm, o, rwl);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (auto iu = kIntUnaryFn.find(nm); iu != kIntUnaryFn.end()) {
            if (o.size() == 2 && IsVgpr(o[0]) && IsValueOperand(o[1])) {
                laneAssign(o[0], BuildIntUnaryExpr(iu->second, rwl(o[1])), in.text);
            } else if (o.size() == 2 && IsSgpr(o[0]) && IsValueOperand(o[1])) {
                scalarLine(o[0] + " = " + BuildIntUnaryExpr(iu->second, rws(o[1])) + ";", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_not_b32") {
            if (o.size() == 2 && IsVgpr(o[0]) && (IsReg(o[1]) || IsIntLit(o[1]))) {
                laneAssign(o[0], "~" + rwl(o[1]), in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_f32_u32") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsReg(o[1])) {
                laneAssign(o[0], "asuint((float)" + rwl(o[1]) + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_u32_f32") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsReg(o[1])) {
                laneAssign(o[0], "(uint)asfloat(" + rwl(o[1]) + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_f32_i32") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsReg(o[1])) {
                laneAssign(o[0], "asuint((float)asint(" + rwl(o[1]) + "))", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_i32_f32") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsReg(o[1])) {
                laneAssign(o[0], "asuint((int)asfloat(" + rwl(o[1]) + "))", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_f32_f16") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsValueOperand(o[1])) {
                laneAssign(o[0], "asuint(f16tof32(" + rwl(o[1]) + " & 0xFFFFu))", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_f16_f32") {
            const std::string a = o.size() == 2 ? FloatModWith(FirstToken(o[1]), rwl) : "";
            if (o.size() == 2 && IsVgpr(o[0]) && !a.empty()) {
                laneAssign(o[0], "(f32tof16(" + a + ") & 0xFFFFu)", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cvt_f32_ubyte0" || nm == "v_cvt_f32_ubyte1" ||
                   nm == "v_cvt_f32_ubyte2" || nm == "v_cvt_f32_ubyte3") {
            if (o.size() == 2 && IsVgpr(o[0]) && IsValueOperand(o[1])) {
                const int b = nm.back() - '0';
                const std::string src = rwl(o[1]);
                const std::string sh = b ? ("((" + src + " >> " + std::to_string(b * 8) + "u) & 0xFFu)")
                                         : ("(" + src + " & 0xFFu)");
                laneAssign(o[0], "asuint((float)" + sh + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_pk_fma_f16" || nm == "v_pk_add_f16" || nm == "v_pk_mul_f16" ||
                   nm == "v_pk_min_f16" || nm == "v_pk_max_f16") {
            const std::string stmt = BuildVop3pPkF16Stmt(in, nm, o, rwl);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (nm == "v_fma_f16" || nm == "v_add_f16" || nm == "v_sub_f16" ||
                   nm == "v_mul_f16" || nm == "v_min_f16" || nm == "v_max_f16") {
            const std::string stmt = BuildScalarF16Stmt(in, nm, o, rwl);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (nm == "v_cvt_pkrtz_f16_f32") {
            const std::string a = o.size() == 3 ? FloatModWith(o[1], rwl) : "";
            const std::string b = o.size() == 3 ? FloatModWith(o[2], rwl) : "";
            if (o.size() == 3 && IsVgpr(o[0]) && !a.empty() && !b.empty()) {
                laneAssign(o[0], "(f32tof16(" + a + ") & 0xFFFFu) | (f32tof16(" + b + ") << 16)",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_mul_u32_u24") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                laneAssign(o[0], "(" + rwl(o[1]) + " & 0xFFFFFFu) * (" + rwl(o[2]) + " & 0xFFFFFFu)",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_mul_i32_i24") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                laneAssign(o[0], "asuint((asint(" + rwl(o[1]) + ") << 8 >> 8) * (asint(" +
                                     rwl(o[2]) + ") << 8 >> 8))", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_bcnt_u32_b32") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                laneAssign(o[0], "countbits(" + rwl(o[1]) + ") + " + rwl(o[2]), in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_mul_hi_u32" || nm == "s_mul_hi_u32") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                laneAssign(o[0], "(uint)(((uint64_t)" + rwl(o[1]) + " * (uint64_t)" + rwl(o[2]) +
                                     ") >> 32)", in.text);
            } else if (o.size() == 3 && IsSgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                scalarLine(o[0] + " = (uint)(((uint64_t)" + o[1] + " * (uint64_t)" + o[2] +
                           ") >> 32);", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_mul_hi_i32" || nm == "s_mul_hi_i32") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                laneAssign(o[0], "(uint)(int)(((int64_t)asint(" + rwl(o[1]) +
                                     ") * (int64_t)asint(" + rwl(o[2]) + ")) >> 32)", in.text);
            } else if (o.size() == 3 && IsSgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2])) {
                scalarLine(o[0] + " = (uint)(int)(((int64_t)asint(" + o[1] +
                           ") * (int64_t)asint(" + o[2] + ")) >> 32);", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_bfe_u32") {
            if (o.size() == 4 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2]) &&
                IsRegOrInt(o[3])) {
                laneAssign(o[0], "((" + rwl(o[1]) + " >> (" + rwl(o[2]) + " & 31u)) & ((1u << (" +
                                     rwl(o[3]) + " & 31u)) - 1u))", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_bfi_b32") {
            if (o.size() == 4 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2]) &&
                IsRegOrInt(o[3])) {
                laneAssign(o[0], "((" + rwl(o[1]) + " & " + rwl(o[2]) + ") | (~" + rwl(o[1]) +
                                     " & " + rwl(o[3]) + "))", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_alignbit_b32") {
            if (o.size() == 4 && IsVgpr(o[0]) && IsRegOrInt(o[1]) && IsRegOrInt(o[2]) &&
                IsRegOrInt(o[3])) {
                laneAssign(o[0], "(uint)(((((uint64_t)" + rwl(o[1]) + ") << 32) | (uint64_t)" +
                                     rwl(o[2]) + ") >> (" + rwl(o[3]) + " & 31u))", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto sr = kShiftRev.find(nm); sr != kShiftRev.end()) {
            if (o.size() == 3 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                laneAssign(o[0], rwl(o[2]) + " " + sr->second + " (" + rwl(o[1]) + " & 31u)",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_ashrrev_i32") {
            if (o.size() == 3 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                laneAssign(o[0], "asuint(asint(" + rwl(o[2]) + ") >> (" + rwl(o[1]) + " & 31u))",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (auto tb = k3Bit.find(nm); tb != k3Bit.end()) {
            if (o.size() == 4 && IsVgpr(o[0]) && IsValueOperand(o[1]) &&
                IsValueOperand(o[2]) && IsValueOperand(o[3])) {
                laneAssign(o[0], ThreeBit(tb->second, rwl(o[1]), rwl(o[2]), rwl(o[3])), in.text);
            } else { unhandled(m, in.text); }
        } else if (auto t3u = k3U.find(nm); t3u != k3U.end()) {
            if (o.size() == 4 && IsVgpr(o[0]) && IsReg(o[1]) && IsReg(o[2]) && IsReg(o[3])) {
                laneAssign(o[0], Ternary(t3u->second, rwl(o[1]), rwl(o[2]), rwl(o[3])), in.text);
            } else { unhandled(m, in.text); }
        } else if (auto t3i = k3I.find(nm); t3i != k3I.end()) {
            if (o.size() == 4 && IsVgpr(o[0]) && IsReg(o[1]) && IsReg(o[2]) && IsReg(o[3])) {
                laneAssign(o[0], "asuint(" + Ternary(t3i->second, "asint(" + rwl(o[1]) + ")",
                                   "asint(" + rwl(o[2]) + ")", "asint(" + rwl(o[3]) + ")") + ")",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (auto t3f = k3F.find(nm); t3f != k3F.end()) {
            bool clamp = false;
            const std::string a = (o.size() > 1) ? FloatModWith(o[1], rwl) : "";
            const std::string b = (o.size() > 2) ? FloatModWith(o[2], rwl) : "";
            const std::string c = (o.size() > 3) ? FloatModWith(BaseOperand(o[3], &clamp), rwl) : "";
            if (o.size() == 4 && IsVgpr(o[0]) && !a.empty() && !b.empty() && !c.empty()) {
                std::string rhs = Ternary(t3f->second, a, b, c);
                if (clamp) rhs = "saturate(" + rhs + ")";
                laneAssign(o[0], "asuint(" + rhs + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto sh = kShift.find(nm); sh != kShift.end()) {
            if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                scalarLine(o[0] + " = " + rws(o[1]) + " " + sh->second + " (" + rws(o[2]) + " & 31u);",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "s_ashr_i32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                scalarLine(o[0] + " = asuint(asint(" + rws(o[1]) + ") >> (" + rws(o[2]) + " & 31u));",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cmp_class_f32" || nm == "v_cmp_class_f16") {
            const bool is16 = (nm == "v_cmp_class_f16");
            if (o.size() == 3 && (IsCondReg(o[0]) || IsSgpr(o[0])) && IsValueOperand(o[2])) {
                std::string val;
                if (is16) {
                    if (IsFloatLit(o[1])) val = "(f32tof16(" + o[1] + ") & 0xFFFFu)";
                    else if (IsValueOperand(o[1])) val = rwl(o[1]);
                } else {
                    if (IsIntLit(o[1])) val = rwl(o[1]);
                    else {
                        const std::string fm = FloatModWith(o[1], rwl);
                        if (!fm.empty()) val = "asuint(" + fm + ")";
                    }
                }
                if (!val.empty()) {
                    uses_fclass = true;
                    const std::string fn = is16 ? "_xbsx_fclass16" : "_xbsx_fclass32";
                    const std::string cmp = fn + "(" + val + ", " + rwl(o[2]) + ")";
                    if (IsCondReg(o[0])) {
                        uses_vcc = true;
                        scalarLine("for (uint L = 0; L < " + std::to_string(N) +
                                   "u; ++L) vcc[L] = exec[L] && " + cmp + ";", in.text);
                    } else {
                        const int sk = std::atoi(o[0].c_str() + 1);
                        std::string tail = o[0] + " = _ml;";
                        if (N == 64) tail += " s" + std::to_string(sk + 1) + " = _mh;";
                        scalarLine("{ uint _ml = 0u, _mh = 0u; for (uint L = 0; L < " +
                                   std::to_string(N) + "u; ++L) if (exec[L] && " + cmp +
                                   ") { if (L < 32u) _ml |= (1u << L); else _mh |= (1u << (L - 32u)); } " +
                                   tail + " }", in.text);
                    }
                } else { unhandled(m, in.text); }
            } else { unhandled(m, in.text); }
        } else if (nm.rfind("v_cmp_", 0) == 0) {
            std::string cop; char dom = 0; bool neg = false;
            const bool parsed = ParseVCmp(nm, &cop, &dom, &neg);
            if (parsed && o.size() == 3 && (IsCondReg(o[0]) || IsSgpr(o[0]))) {
                std::string cmp;
                if (dom == 'f') {
                    const std::string a = FloatModWith(o[1], rwl), b = FloatModWith(o[2], rwl);
                    if (!a.empty() && !b.empty()) cmp = FormatCmp(cop, dom, neg, a, b);
                } else if (dom == 'h') {
                    const std::string a = HalfModWith(FirstToken(o[1]), 0, rwl);
                    const std::string b = HalfModWith(FirstToken(o[2]), 0, rwl);
                    if (!a.empty() && !b.empty()) cmp = FormatCmp(cop, dom, neg, a, b);
                } else if (IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                    cmp = FormatCmp(cop, dom, neg, rwl(o[1]), rwl(o[2]));
                }
                if (!cmp.empty()) {
                    if (IsCondReg(o[0])) {
                        uses_vcc = true;
                        scalarLine("for (uint L = 0; L < " + std::to_string(N) +
                                   "u; ++L) vcc[L] = exec[L] && " + cmp + ";", in.text);
                    } else {
                        const int sk = std::atoi(o[0].c_str() + 1);
                        std::string tail = o[0] + " = _ml;";
                        if (N == 64) tail += " s" + std::to_string(sk + 1) + " = _mh;";
                        scalarLine("{ uint _ml = 0u, _mh = 0u; for (uint L = 0; L < " +
                                   std::to_string(N) + "u; ++L) if (exec[L] && " + cmp +
                                   ") { if (L < 32u) _ml |= (1u << L); else _mh |= (1u << (L - 32u)); } " +
                                   tail + " }", in.text);
                    }
                } else { unhandled(m, in.text); }
            } else { unhandled(m, in.text); }
        } else if (nm == "v_cndmask_b32") {
            if (o.size() == 4 && IsVgpr(o[0]) && IsValueOperand(o[1]) && IsValueOperand(o[2])) {
                const std::string cond = IsCondReg(o[3]) ? (uses_vcc = true, std::string("vcc[L]"))
                                       : IsExecReg(o[3]) ? std::string("exec[L]")
                                       : IsSgpr(o[3])    ? maskBit(o[3], "L")
                                                         : std::string("");
                if (!cond.empty()) {
                    laneAssign(o[0], "(" + cond + " ? " + rwl(o[2]) + " : " + rwl(o[1]) + ")",
                               in.text);
                } else { unhandled(m, in.text); }
            } else { unhandled(m, in.text); }
        } else if (nm == "v_readfirstlane_b32") {
            if (o.size() == 2 && IsSgpr(o[0]) && IsVgpr(o[1])) {
                scalarLine("for (uint L = 0; L < " + std::to_string(N) +
                           "u; ++L) if (exec[L]) { " + o[0] + " = " + o[1] + "[L]; break; }",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_readlane_b32") {
            if (o.size() == 3 && IsSgpr(o[0]) && IsVgpr(o[1]) &&
                (IsSgpr(o[2]) || IsIntLit(o[2]))) {
                scalarLine(o[0] + " = " + o[1] + "[(" + o[2] + ") % " + std::to_string(N) +
                           "u];", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "v_writelane_b32") {
            if (o.size() == 3 && IsVgpr(o[0]) && (IsSgpr(o[1]) || IsIntLit(o[1])) &&
                (IsSgpr(o[2]) || IsIntLit(o[2]))) {
                scalarLine(o[0] + "[(" + o[2] + ") % " + std::to_string(N) + "u] = " + o[1] + ";",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm.rfind("image_load", 0) == 0 || nm.rfind("image_store", 0) == 0 ||
                   nm.rfind("image_sample", 0) == 0 || nm.rfind("image_gather4", 0) == 0) {
            const std::string stmt = BuildImageOpStmt(
                in, nm, o, Stage::Compute, &img_tbl, &wmem_tmp, rwl, &uses_img);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (auto ba = kBufferAtomic.find(nm); ba != kBufferAtomic.end()) {
            bool glc = false;
            for (const std::string& t : o) if (t == "glc" || t.find(" glc") != std::string::npos) glc = true;
            if (o.size() >= 4 && IsVgpr(FirstToken(o[0])) && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                const std::string data = FirstToken(o[0]) + "[L]";
                laneStmt("_xbsx_mem." + std::string(ba->second) + "(" + BufAddrWave(o, 1, 3) +
                         ", " + data + (glc ? ", " + data : "") + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "buffer_atomic_cmpswap") {
            bool glc = false;
            for (const std::string& t : o) if (t == "glc" || t.find(" glc") != std::string::npos) glc = true;
            const std::string swap = o.empty() ? "" : LowRegOfPair(FirstToken(o[0]));
            const std::string cmp = o.empty() ? "" : HighRegOfPair(FirstToken(o[0]));
            if (o.size() >= 4 && !swap.empty() && !cmp.empty() && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                const std::string addr = BufAddrWave(o, 1, 3);
                if (glc) {
                    laneStmt("_xbsx_mem.InterlockedCompareExchange(" + addr + ", " + cmp +
                             "[L], " + swap + "[L], " + swap + "[L]);", in.text);
                } else {
                    laneStmt("_xbsx_mem.InterlockedCompareStore(" + addr + ", " + cmp + "[L], " +
                             swap + "[L]);", in.text);
                }
            } else { unhandled(m, in.text); }
        } else if (nm == "global_load_dword" || nm == "flat_load_dword") {
            const std::string a = (o.size() > 1) ? LowRegOfPair(o[1]) : "";
            if (o.size() >= 2 && IsVgpr(o[0]) && !a.empty()) {
                uses_mem = true;
                laneAssign(o[0], "_xbsx_mem.Load(" + a + "[L]" + FlatOffsetSuffix(o, 2) + ")",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "global_store_dword" || nm == "flat_store_dword") {
            const std::string a = o.empty() ? "" : LowRegOfPair(o[0]);
            const std::string d = (o.size() > 1) ? o[1] : "";
            if (o.size() >= 2 && !a.empty() && IsVgpr(d)) {
                uses_mem = true;
                laneStmt("_xbsx_mem.Store(" + a + "[L]" + FlatOffsetSuffix(o, 2) + ", " +
                         d + "[L]);", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "global_load_dwordx2" || nm == "global_load_dwordx4" ||
                   nm == "flat_load_dwordx2" || nm == "flat_load_dwordx4") {
            const int w = (nm.back() == '2') ? 2 : 4;
            const std::string a = (o.size() > 1) ? LowRegOfPair(o[1]) : "";
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dstok = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) &&
                               dp == 'v' && (dhi - dlo + 1) == w;
            if (o.size() >= 2 && dstok && !a.empty()) {
                uses_mem = true;
                const std::string tmp = "_wm" + std::to_string(wmem_tmp++);
                const char* comp = "xyzw";
                std::string blk = "{ uint" + std::to_string(w) + " " + tmp +
                                  " = _xbsx_mem.Load" + std::to_string(w) + "(" + a +
                                  "[L]" + FlatOffsetSuffix(o, 2) + ");";
                for (int i = 0; i < w; ++i) {
                    blk += " v" + std::to_string(dlo + i) + "[L] = " + tmp + "." +
                           std::string(1, comp[i]) + ";";
                }
                blk += " }";
                laneStmt(blk, in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "global_store_dwordx2" || nm == "global_store_dwordx4" ||
                   nm == "flat_store_dwordx2" || nm == "flat_store_dwordx4") {
            const int w = (nm.back() == '2') ? 2 : 4;
            const std::string a = o.empty() ? "" : LowRegOfPair(o[0]);
            char sp = 0; int slo = 0, shi = 0;
            const bool srcok = o.size() > 1 && PairRange(o[1], &sp, &slo, &shi) &&
                               sp == 'v' && (shi - slo + 1) == w;
            if (o.size() >= 2 && !a.empty() && srcok) {
                uses_mem = true;
                std::string vec = "uint" + std::to_string(w) + "(";
                for (int i = 0; i < w; ++i) {
                    vec += (i ? ", " : "") + ("v" + std::to_string(slo + i) + "[L]");
                }
                vec += ")";
                laneStmt("_xbsx_mem.Store" + std::to_string(w) + "(" + a + "[L]" +
                         FlatOffsetSuffix(o, 2) + ", " + vec + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "buffer_load_dword") {
            if (o.size() >= 4 && IsVgpr(o[0]) && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                laneAssign(o[0], "_xbsx_mem.Load(" + BufAddrWave(o, 1, 3) + ")", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "buffer_store_dword") {
            if (o.size() >= 4 && IsVgpr(o[0]) && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                laneStmt("_xbsx_mem.Store(" + BufAddrWave(o, 1, 3) + ", " + o[0] + "[L]);",
                         in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "buffer_load_dwordx2" || nm == "buffer_load_dwordx3" ||
                   nm == "buffer_load_dwordx4") {
            const int w = (nm.back() == '2') ? 2 : (nm.back() == '3') ? 3 : 4;
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dstok = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) &&
                               dp == 'v' && (dhi - dlo + 1) == w;
            if (o.size() >= 4 && dstok && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                const std::string tmp = "_wb" + std::to_string(wmem_tmp++);
                const char* comp = "xyzw";
                std::string blk = "{ uint" + std::to_string(w) + " " + tmp +
                                  " = _xbsx_mem.Load" + std::to_string(w) + "(" +
                                  BufAddrWave(o, 1, 3) + ");";
                for (int i = 0; i < w; ++i) {
                    blk += " v" + std::to_string(dlo + i) + "[L] = " + tmp + "." +
                           std::string(1, comp[i]) + ";";
                }
                blk += " }";
                laneStmt(blk, in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "buffer_load_ubyte" || nm == "buffer_load_sbyte" ||
                   nm == "buffer_load_ushort" || nm == "buffer_load_sshort" ||
                   nm == "buffer_store_byte" || nm == "buffer_store_short") {
            const std::string stmt = BuildSubDwordMubufStmt(
                nm, o, BufAddrWave(o, 1, 3), &wmem_tmp, rwl, &uses_mem);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (nm.rfind("buffer_load_format_", 0) == 0 ||
                   nm.rfind("buffer_store_format_", 0) == 0) {
            const std::string stmt = BuildFmtMubufStmt(
                nm, o, &wmem_tmp, rwl, &uses_fbuf, &uses_rwfbuf);
            if (!stmt.empty()) laneStmt(stmt, in.text);
            else unhandled(m, in.text);
        } else if (nm == "buffer_store_dwordx2" || nm == "buffer_store_dwordx4") {
            const int w = (nm.back() == '2') ? 2 : 4;
            char sp = 0; int slo = 0, shi = 0;
            const bool srcok = !o.empty() && PairRange(o[0], &sp, &slo, &shi) &&
                               sp == 'v' && (shi - slo + 1) == w;
            if (o.size() >= 4 && srcok && !LowRegOfPair(o[2]).empty()) {
                uses_mem = true;
                std::string vec = "uint" + std::to_string(w) + "(";
                for (int i = 0; i < w; ++i) {
                    vec += (i ? ", " : "") + ("v" + std::to_string(slo + i) + "[L]");
                }
                vec += ")";
                laneStmt("_xbsx_mem.Store" + std::to_string(w) + "(" + BufAddrWave(o, 1, 3) +
                         ", " + vec + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "ds_read_b32") {
            const std::string a = (o.size() > 1) ? FirstToken(o[1]) : "";
            if (o.size() >= 2 && IsVgpr(o[0]) && IsVgpr(a)) {
                uses_lds = true;
                laneAssign(o[0], "_xbsx_lds[(" + a + "[L]" + FlatOffsetSuffix(o, 0) + ") >> 2]",
                           in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "ds_write_b32") {
            const std::string a = o.empty() ? "" : FirstToken(o[0]);
            const std::string d = (o.size() > 1) ? FirstToken(o[1]) : "";
            if (o.size() >= 2 && IsVgpr(a) && IsVgpr(d)) {
                uses_lds = true;
                laneStmt("_xbsx_lds[(" + a + "[L]" + FlatOffsetSuffix(o, 0) + ") >> 2] = " +
                         d + "[L];", in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "ds_read_b64" || nm == "ds_read_b128") {
            const int w = (nm.find("b128") != std::string::npos) ? 4 : 2;
            const std::string a = (o.size() > 1) ? FirstToken(o[1]) : "";
            char dp = 0; int dlo = 0, dhi = 0;
            const bool dstok = !o.empty() && PairRange(o[0], &dp, &dlo, &dhi) &&
                               dp == 'v' && (dhi - dlo + 1) == w;
            if (o.size() >= 2 && dstok && IsVgpr(a)) {
                uses_lds = true;
                const std::string idx = "_wl" + std::to_string(wmem_tmp++);
                std::string blk = "{ uint " + idx + " = (" + a + "[L]" +
                                  FlatOffsetSuffix(o, 0) + ") >> 2;";
                for (int i = 0; i < w; ++i) {
                    blk += " v" + std::to_string(dlo + i) + "[L] = _xbsx_lds[" + idx +
                           (i ? " + " + std::to_string(i) : "") + "];";
                }
                blk += " }";
                laneStmt(blk, in.text);
            } else { unhandled(m, in.text); }
        } else if (nm == "ds_write_b64" || nm == "ds_write_b128") {
            const int w = (nm.find("b128") != std::string::npos) ? 4 : 2;
            const std::string a = o.empty() ? "" : FirstToken(o[0]);
            char sp = 0; int slo = 0, shi = 0;
            const bool srcok = o.size() > 1 && PairRange(FirstToken(o[1]), &sp, &slo, &shi) &&
                               sp == 'v' && (shi - slo + 1) == w;
            if (o.size() >= 2 && IsVgpr(a) && srcok) {
                uses_lds = true;
                const std::string idx = "_wl" + std::to_string(wmem_tmp++);
                std::string blk = "{ uint " + idx + " = (" + a + "[L]" +
                                  FlatOffsetSuffix(o, 0) + ") >> 2;";
                for (int i = 0; i < w; ++i) {
                    blk += " _xbsx_lds[" + idx + (i ? " + " + std::to_string(i) : "") +
                           "] = v" + std::to_string(slo + i) + "[L];";
                }
                blk += " }";
                laneStmt(blk, in.text);
            } else { unhandled(m, in.text); }
        } else if (auto da = kDsAtomic.find(nm_base); da != kDsAtomic.end()) {
            const size_t base = has_rtn ? 1 : 0;
            const std::string dst = has_rtn && !o.empty() ? FirstToken(o[0]) : "";
            const std::string a = o.size() > base ? FirstToken(o[base]) : "";
            const std::string d = o.size() > base + 1 ? FirstToken(o[base + 1]) : "";
            if (o.size() >= base + 2 && IsVgpr(a) && IsVgpr(d) && (!has_rtn || IsVgpr(dst))) {
                uses_lds = true;
                const std::string idx = "_xbsx_lds[(" + a + "[L]" + FlatOffsetSuffix(o, 0) +
                                        ") >> 2]";
                laneStmt(std::string(da->second) + "(" + idx + ", " + d + "[L]" +
                         (has_rtn ? ", " + dst + "[L]" : "") + ");", in.text);
            } else { unhandled(m, in.text); }
        } else if (auto ga = kGlobalAtomic.find(nm); ga != kGlobalAtomic.end()) {
            const bool ret = !o.empty() && LowRegOfPair(o[0]).empty();
            const size_t ai = ret ? 1 : 0;
            const std::string dst = ret && !o.empty() ? FirstToken(o[0]) : "";
            const std::string alo = o.size() > ai ? LowRegOfPair(o[ai]) : "";
            const std::string d = o.size() > ai + 1 ? FirstToken(o[ai + 1]) : "";
            if (o.size() >= ai + 2 && !alo.empty() && IsVgpr(d) && (!ret || IsVgpr(dst))) {
                uses_mem = true;
                laneStmt("_xbsx_mem." + std::string(ga->second) + "(" + alo + "[L]" +
                         FlatOffsetSuffix(o, ai + 1) + ", " + d + "[L]" +
                         (ret ? ", " + dst + "[L]" : "") + ");", in.text);
            } else { unhandled(m, in.text); }
        } else {
            unhandled(m, in.text);
        }
    }
    while (!region_stack.empty()) {
        const bool was_loop = region_stack.back().is_loop;
        region_stack.pop_back();
        body << (was_loop ? "    } while (false);\n" : "    }\n");
    }

    std::ostringstream h;
    h << "// Auto-generated by shader_lifter (WAVE v1: " << N << "-lane explicit model).\n"
      << "// handled=" << r.handled << " unhandled=" << r.unhandled << "\n"
      << "RWStructuredBuffer<uint> _xbsx_out : register(u0);\n";
    if (uses_mem) h << "RWByteAddressBuffer _xbsx_mem : register(u1);\n";
    if (uses_img) h << "RWTexture2D<float4> _xbsx_img : register(u2);\n";
    if (uses_lds) h << "groupshared uint _xbsx_lds[8192];\n";
    if (uses_cb)  h << "ByteAddressBuffer _xbsx_cb : register(t0);\n";
    const int tex_base = uses_cb ? 1 : 0;
    const int fbuf_slot = tex_base + static_cast<int>(img_tbl.tex_ids.size());
    for (const auto& kv : img_tbl.tex_ids) {
        const size_t idx = static_cast<size_t>(kv.second);
        const char* ty = img_tbl.tex_is_sampled[idx] ? "float4" : "uint4";
        h << TexTypeForDim(img_tbl.tex_dims[idx]) << "<" << ty << "> _xbsx_tex" << kv.second
          << " : register(t" << (tex_base + kv.second) << ");\n";
    }
    if (uses_fbuf) {
        h << "Buffer<float4> _xbsx_fbuf : register(t" << fbuf_slot << ");\n";
    }
    if (uses_rwfbuf) {
        h << "RWBuffer<float4> _xbsx_rwfbuf : register(u3);\n";
    }
    for (const auto& kv : img_tbl.samp_ids) {
        const bool isCmp = img_tbl.samp_is_cmp[static_cast<size_t>(kv.second)] != 0;
        h << (isCmp ? "SamplerComparisonState" : "SamplerState") << " _xbsx_samp" << kv.second
          << " : register(s" << kv.second << ");\n";
    }
    if (uses_any_helper) {
        h << "bool _xbsx_any(bool m[" << N << "]) { bool a = false; for (uint _i = 0; _i < "
          << N << "u; ++_i) a = a || m[_i]; return a; }\n";
    }
    if (uses_pack_helper) {
        h << "uint _xbsx_pack_lo(bool m[" << N << "]) { uint r = 0u; for (uint _i = 0; _i < 32u && _i < "
          << N << "u; ++_i) if (m[_i]) r |= (1u << _i); return r; }\n";
        h << "uint _xbsx_pack_hi(bool m[" << N << "]) { uint r = 0u; for (uint _i = 32u; _i < "
          << N << "u; ++_i) if (m[_i]) r |= (1u << (_i - 32u)); return r; }\n";
    }
    if (uses_fclass) {
        EmitFclassHelpers(h);
    }
    h << "[numthreads(1, 1, 1)]\n"
      << "void main(uint3 _tid : SV_DispatchThreadID) {\n";
    for (const auto& v : vgprs) h << "    uint " << v << "[" << N << "];\n";
    for (const auto& s : sgprs) h << "    uint " << s << " = 0u;\n";
    if (uses_scc) h << "    uint scc = 0u;\n";
    h << "    bool exec[" << N << "];\n";
    if (uses_vcc) h << "    bool vcc[" << N << "];\n";
    h << "    for (uint _i = 0; _i < " << N << "u; ++_i) {\n";
    for (const auto& v : vgprs) h << "        " << v << "[_i] = " << (v == "v0" ? "_i" : "0u") << ";\n";
    h << "        exec[_i] = true;\n";
    if (uses_vcc) h << "        vcc[_i] = false;\n";
    h << "    }\n";
    h << body.str();
    // Lane 0's highest-numbered VGPR (then highest SGPR), numerically — v10 > v2.
    const std::string vhi = HighestNumbered(vgprs, 'v');
    const std::string shi = HighestNumbered(sgprs, 's');
    const std::string live = !vhi.empty() ? (vhi + "[0]")
                             : (!shi.empty() ? shi : std::string("0u"));
    h << "    _xbsx_out[_tid.x] = " << live << ";\n}\n";

    r.hlsl = h.str();
    r.ok = true;
    return r;
}

} // namespace shaders

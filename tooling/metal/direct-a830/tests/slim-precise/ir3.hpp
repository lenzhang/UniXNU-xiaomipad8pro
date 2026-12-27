// SPDX-License-Identifier: MIT
// Runs the final ir3 of a one-output compute kernel, one lane at a time, from the compiler's own disassembly.
// Real branches and registers; an unknown instruction stops the run. IEEE single arithmetic, except:
//   mad.f32 rounds its product and its sum, as the A8xx unit does;
//   rcp, rsq, sqrt, exp2, log2, sin and cos are not specified to the last place, so `unit` moves their
//   correctly rounded answer to the neighbour below (-1) or above (+1) the exact value. A routine that needs
//   more than a faithful unit fails here.
// Denormal flushing is the host's FPCR.FZ, set by the caller.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace ir3 {
using u32 = uint32_t;
using i32 = int32_t;
inline float F(u32 b) { return std::bit_cast<float>(b); }
inline u32 B(float f) { return std::bit_cast<u32>(f); }

enum Op { MOV, COV, ADDF, MULF, MADF, SEL, CMPF, CMPU, CMPS, AND, OR, XOR, NOT, SHL, SHR, ASHR, ADDU, SUBU, MULU24, MULS24,
          MADU24, MULL, MADSH, MINF, MAXF, MINU, MAXU, MINS, MAXS, FLOOR, CEIL, TRUNC, RNDNE, SIGN, ABSNEGF, ABSNEGS, RCP, RSQ, SQRT, EXP2,
          LOG2, SIN, COS, ADD3, ANDG, SHRM, SHLM, SHLG, SHRG, LOAD, STORE, BR, BRAO, JUMP, END, NOP };
enum Cond { LT, LE, GT, GE, EQ, NE };
enum Type { TF32, TF16, TU32, TS32, TU16, TS16 };

struct Src { enum { REG, HALF, CONST, IMM, PRED } kind = IMM; u32 at = 0, value = 0; bool neg = false, abs = false, inv = false; };
struct Ins { Op op = NOP; Cond cond = LT; Type from = TU32, to = TU32; Src dst, src[3]; int n = 0, target = -1, lanes = 1, slot = 0;
             bool sat = false, brneg = false; std::string text; };

inline float f16(u32 h) { return float(std::bit_cast<__fp16>(uint16_t(h))); }
inline u32 to16(float f) { return std::bit_cast<uint16_t>(__fp16(f)); }

struct Program {
    static constexpr const char *axes = "xyzw";
    std::vector<Ins> code;
    u32 constants[512 * 4] = {};
    int instructions = 0;

    [[noreturn]] static void fail(const std::string &why, const std::string &line) {
        fprintf(stderr, "ir3: %s: %s\n", why.c_str(), line.c_str());
        exit(2);
    }
    static u32 place(const std::string &t, size_t at) {              // "12.y" -> 49
        char *end = nullptr;
        const u32 n = strtoul(t.c_str() + at, &end, 10);
        const char *c = strchr(axes, end[1]);
        if (!c || !end[1]) fail("register", t);
        return n * 4 + u32(c - axes);
    }
    static Src operand(std::string t, const std::string &line) {
        Src s;
        for (bool more = true; more;) {
            more = false;
            for (auto [flag, on] : std::initializer_list<std::pair<const char *, bool *>>{{"(last)", nullptr}, {"(kill)", nullptr}, {"(r)", nullptr},
                     {"(absneg)", &s.abs}, {"(neg)", &s.neg}, {"(abs)", &s.abs}, {"(not)", &s.inv}, {"(even)", nullptr}})
                if (!t.rfind(flag, 0)) {
                    if (std::string(flag) == "(absneg)") s.neg = true;
                    if (on) *on = true;
                    t = t.substr(std::string(flag).size());
                    more = true;
                }
        }
        const auto dot = t.find('.');
        if (t[0] == 'h' && t[1] == 'r') s.kind = Src::HALF, s.at = place(t, 2);
        else if (t[0] == 'r' && dot != t.npos) s.kind = Src::REG, s.at = place(t, 1);
        else if (t[0] == 'c' && dot != t.npos) s.kind = Src::CONST, s.at = place(t, 1);
        else if (!t.rfind("p0.", 0)) s.kind = Src::PRED, s.at = t[3] == 'x' ? 0 : t[3] - 'x';
        else if (!t.rfind("up0.", 0)) s.kind = Src::PRED, s.at = t[4] == 'x' ? 0 : t[4] - 'x';   // the same register, written by a uniform compare
        else if (t[0] == '(') {                                       // a cell of the unit's table of floats
            static const std::map<std::string, float> cells = {{"(0.0)", 0.f}, {"(0.5)", 0.5f}, {"(1.0)", 1.f}, {"(2.0)", 2.f}, {"(4.0)", 4.f},
                {"(e)", float(M_E)}, {"(pi)", float(M_PI)}, {"(1/pi)", float(M_1_PI)}, {"(log2(e))", float(M_LOG2E)}, {"(1/log2(e))", float(M_LN2)},
                {"(log2(10))", float(M_LN10 / M_LN2)}, {"(1/log2(10))", float(M_LN2 / M_LN10)}};
            const auto cell = cells.find(t);
            if (cell == cells.end()) fail("cell " + t, line);
            s.value = B(cell->second);
        } else {
            char *end = nullptr;
            s.value = u32(strtoll(t.c_str(), &end, 0));
            if (*end) fail("operand " + t, line);
        }
        return s;
    }

    explicit Program(const std::string &path) {
        std::ifstream file(path);
        std::string line;
        std::map<std::string, int> labels;
        std::vector<std::string> text;
        bool preamble = false;
        // Below its own constants: the addresses, and extents the loads are checked against.
        for (int i = 0; i < 8 * 4; ++i) constants[i] = 0x7ffffff0;
        while (std::getline(file, line)) {
            if (!line.rfind("@const(c", 0)) {
                u32 at = place(line, 8);
                std::stringstream values(line.substr(line.find(')') + 1));
                for (std::string v; std::getline(values, v, ',');) constants[at++] = u32(strtoul(v.c_str(), nullptr, 0));
                continue;
            }
            if (line.empty() || line[0] == ';' || line[0] == '@' || line[0] == 'N') continue;
            if (!line.rfind("shps", 0)) preamble = true;
            text.push_back(line);
        }
        size_t first = 0;
        if (preamble) while (text[first].find("shpe") == std::string::npos) ++first;
        for (size_t i = preamble ? first + 1 : 0; i < text.size(); ++i) parse(text[i], labels);
        for (Ins &i : code)
            if (i.op == BR || i.op == BRAO || i.op == JUMP) {
                const auto at = i.text.find('#');
                const auto l = labels.find(i.text.substr(at + 1));
                if (l == labels.end()) fail("label", i.text);
                i.target = l->second;
            }
    }

    void parse(const std::string &line, std::map<std::string, int> &labels) {
        if (line.back() == ':') { labels[line.substr(0, line.size() - 1)] = int(code.size()); return; }
        std::string t = line;
        int repeat = 0;
        while (t[0] == '(') {
            const auto close = t.find(')');
            if (!t.rfind("(rpt", 0)) repeat = atoi(t.c_str() + 4);
            t = t.substr(close + 1);
            while (t[0] == ' ') t = t.substr(1);
        }
        const auto space = t.find(' ');
        std::string name = t.substr(0, space);
        if (name == "nop") return;
        ++instructions;
        std::vector<std::string> args;
        if (space != t.npos) {
            std::stringstream rest(t.substr(space + 1));
            for (std::string a; std::getline(rest, a, ',');) {
                a.erase(0, a.find_first_not_of(' '));
                while (!a.empty() && (a.back() == ' ' || a.back() == '\t')) a.pop_back();
                args.push_back(a);
            }
        }
        Ins i;
        i.text = line;
        const auto starts = [&](const char *p) { return !name.rfind(p, 0); };
        if (name == "end") { i.op = END; code.push_back(i); return; }
        if (name == "jump") { i.op = JUMP; code.push_back(i); return; }
        if (name == "brao") {                                         // either of two predicates
            i.op = BRAO;
            for (int k = 0; k < 2; ++k) i.src[k] = operand(args[k].substr(args[k][0] == '!'), line), i.src[k].inv = args[k][0] == '!';
            code.push_back(i);
            return;
        }
        if (name == "br") {
            i.op = BR;
            i.brneg = args[0][0] == '!';
            i.src[0] = operand(args[0].substr(i.brneg), line);
            code.push_back(i);
            return;
        }
        if (starts("isam")) {
            i.op = LOAD;
            std::string d = args[0];
            i.lanes = 0;
            for (char c : d.substr(d.rfind('(') + 1, d.rfind(')') - d.rfind('(') - 1)) i.lanes |= 1 << (strchr(axes, c) - axes);
            i.dst = operand(d.substr(d.rfind(')') + 1), line);
            for (const std::string &a : args) if (!a.rfind("t#", 0)) i.slot = atoi(a.c_str() + 2);
            code.push_back(i);
            return;
        }
        if (starts("stg")) {
            i.op = STORE;
            i.src[0] = operand(args[args.size() - 2], line);
            i.lanes = atoi(args.back().c_str());
            code.push_back(i);
            return;
        }
        if (name == "ei" || starts("shp") || starts("predt") || starts("prede") || name == "getone") fail("control", line);
        static const std::map<std::string, Op> plain = {
            {"add.f", ADDF}, {"mul.f", MULF}, {"mad.f32", MADF}, {"sel.b32", SEL}, {"sel.b16", SEL}, {"sel.f32", SEL}, {"and.b", AND}, {"or.b", OR},
            {"xor.b", XOR}, {"not.b", NOT}, {"shl.b", SHL}, {"shr.b", SHR}, {"ashr.b", ASHR}, {"add.u", ADDU}, {"add.s", ADDU}, {"sub.u", SUBU},
            {"sub.s", SUBU}, {"mul.u24", MULU24}, {"mul.s24", MULS24}, {"mad.u24", MADU24}, {"mad.s24", MADU24}, {"mull.u", MULL}, {"madsh.m16", MADSH},
            {"min.f", MINF}, {"max.f", MAXF}, {"min.u", MINU}, {"max.u", MAXU}, {"min.s", MINS}, {"max.s", MAXS}, {"floor.f", FLOOR}, {"ceil.f", CEIL},
            {"trunc.f", TRUNC}, {"rndne.f", RNDNE}, {"sign.f", SIGN}, {"absneg.f", ABSNEGF}, {"absneg.s", ABSNEGS}, {"rcp", RCP}, {"rsq", RSQ}, {"sqrt", SQRT}, {"exp2", EXP2},
            {"log2", LOG2}, {"sin", SIN}, {"cos", COS}, {"sad.s32", ADD3}, {"andg", ANDG}, {"shrm", SHRM}, {"shlm", SHLM}, {"shlg", SHLG}, {"shrg", SHRG}};
        static const std::map<std::string, Type> types = {{"f32", TF32}, {"f16", TF16}, {"u32", TU32}, {"s32", TS32}, {"u16", TU16}, {"s16", TS16}};
        if (starts("mov.") || starts("cov.")) {
            i.op = starts("mov") ? MOV : COV;
            const auto f = types.find(name.substr(4, 3)), to = types.find(name.substr(7, 3));
            if (f == types.end() || to == types.end()) fail("types", line);
            i.from = f->second, i.to = to->second;
        } else if (starts("cmps.")) {
            i.op = name[5] == 'f' ? CMPF : name[5] == 'u' ? CMPU : CMPS;
            const std::string c = name.substr(7);
            i.cond = c == "lt" ? LT : c == "le" ? LE : c == "gt" ? GT : c == "ge" ? GE : c == "eq" ? EQ : NE;
        } else {
            const auto p = plain.find(name);
            if (p == plain.end()) fail("instruction", line);
            i.op = p->second;
        }
        if (!args[0].rfind("(sat)", 0)) args[0] = args[0].substr(5), i.sat = true;
        i.dst = operand(args[0], line);
        i.n = int(args.size()) - 1;
        std::vector<bool> steps;
        for (int k = 0; k < i.n; ++k) i.src[k] = operand(args[k + 1], line), steps.push_back(args[k + 1].find("(r)") != args[k + 1].npos);
        for (int r = 0; r <= repeat; ++r) {
            code.push_back(i);
            ++i.dst.at;
            for (int k = 0; k < i.n; ++k) i.src[k].at += steps[k];
        }
        instructions += repeat;
    }
};

struct Lane {
    int unit = 0;                       // -1, 0, +1: see the head of the file
    uint16_t file[64 * 8 + 64 * 8] = {};
    u32 pred[4] = {};

    u32 raw(const Program &p, const Src &s) const {
        switch (s.kind) {
        case Src::REG: return file[s.at * 2] | u32(file[s.at * 2 + 1]) << 16;
        case Src::HALF: return s.at >= 192 ? file[512 + s.at - 192] : file[s.at];
        case Src::CONST: return p.constants[s.at];
        case Src::PRED: return pred[s.at];
        default: return s.value;
        }
    }
    void write(const Src &d, u32 v) {
        if (d.kind == Src::REG) file[d.at * 2] = uint16_t(v), file[d.at * 2 + 1] = uint16_t(v >> 16);
        else if (d.kind == Src::HALF) (d.at >= 192 ? file[512 + d.at - 192] : file[d.at]) = uint16_t(v);
        else if (d.kind == Src::PRED) pred[d.at] = v;
    }
    static bool half(const Src &s) { return s.kind == Src::HALF; }
    float f(const Program &p, const Src &s, bool narrow) const {
        const u32 b = raw(p, s);
        float v = narrow ? f16(b) : F(b);
        if (s.abs) v = fabsf(v);
        return s.neg ? -v : v;
    }
    u32 u(const Program &p, const Src &s) const {
        u32 v = raw(p, s);
        if (s.inv) v = ~v;
        if (s.abs && i32(v) < 0) v = 0 - v;
        return s.neg ? 0 - v : v;
    }
    float moved(double exact) const {
        const float r = float(exact);
        if (!unit || r == 0 || !std::isfinite(r) || double(r) == exact) return r;
        if (unit < 0) return double(r) < exact ? r : nextafterf(r, -INFINITY);
        return double(r) > exact ? r : nextafterf(r, INFINITY);
    }
    template <class T> static bool holds(Cond c, T a, T b) {
        switch (c) { case LT: return a < b; case LE: return a <= b; case GT: return a > b; case GE: return a >= b; case EQ: return a == b; default: return a != b; }
    }
    static double value(u32 b, Type t) {
        switch (t) { case TF32: return F(b); case TF16: return f16(b); case TU32: return b; case TS32: return i32(b); case TU16: return uint16_t(b); default: return int16_t(b); }
    }
    static u32 convert(double v, Type t) {
        const auto clamp = [&](double lo, double hi) { return std::isnan(v) ? 0.0 : std::min(std::max(std::trunc(v), lo), hi); };
        switch (t) {
        case TF32: return B(float(v));
        case TF16: return to16(float(v));
        case TU32: return u32(clamp(0, 4294967295.0));
        case TS32: return u32(i32(clamp(-2147483648.0, 2147483647.0)));
        case TU16: return u32(clamp(0, 65535));
        default: return uint16_t(int16_t(clamp(-32768, 32767)));
        }
    }

    // Four words for each input buffer; the stored words come back in `out`.
    int run(const Program &p, const u32 (*in)[4], u32 out[4]) {
        int executed = 0;
        std::fill(std::begin(file), std::end(file), 0);   // thread 0 of group 0: every system value is zero
        for (size_t pc = 0; pc < p.code.size(); ++pc) {
            const Ins &i = p.code[pc];
            if (++executed > 100000) Program::fail("no end", i.text);
            const Src &a = i.src[0], &b = i.src[1], &c = i.src[2];
            const bool h = half(i.dst);
            const auto put = [&](float v) { if (i.sat) v = std::isnan(v) ? 0 : std::min(std::max(v, 0.f), 1.f); write(i.dst, h ? to16(v) : B(v)); };
            const auto fa = [&] { return f(p, a, half(a)); };
            const auto fb = [&] { return f(p, b, half(b)); };
            const auto fc = [&] { return f(p, c, half(c)); };
            const auto ua = [&] { return u(p, a); };
            const auto ub = [&] { return u(p, b); };
            const auto uc = [&] { return u(p, c); };
            switch (i.op) {
            case MOV: case COV: {
                const u32 v = raw(p, a);
                const bool sameKind = i.from == i.to || (i.from >= TU32 && i.to >= TU32);
                if (sameKind) write(i.dst, i.from == TS16 ? u32(i32(int16_t(v))) : i.from == TU16 ? uint16_t(v) : v);
                else if (i.from == TF32 || i.from == TF16 || i.to == TF32 || i.to == TF16) write(i.dst, convert(value(v, i.from), i.to));
                break;
            }
            case ADDF: put(fa() + fb()); break;
            case MULF: put(fa() * fb()); break;
            case MADF: { const float m = fa() * fb(); put(m + fc()); break; }
            case SEL: {                 // its modifiers are a float's
                const Src &s = raw(p, b) ? a : c;
                const u32 sign = h ? 0x8000 : 0x80000000;
                u32 v = raw(p, s);
                if (s.abs) v &= ~sign;
                write(i.dst, s.neg ? v ^ sign : v);
                break;
            }
            case CMPF: write(i.dst, holds(i.cond, fa(), fb())); break;
            case CMPU: write(i.dst, holds(i.cond, ua(), ub())); break;
            case CMPS: write(i.dst, holds(i.cond, i32(ua()), i32(ub()))); break;
            case AND: write(i.dst, ua() & ub()); break;
            case OR: write(i.dst, ua() | ub()); break;
            case XOR: write(i.dst, ua() ^ ub()); break;
            case NOT: write(i.dst, ~ua()); break;
            case SHL: write(i.dst, ua() << (ub() & 31)); break;
            case SHR: write(i.dst, ua() >> (ub() & 31)); break;
            case ASHR: write(i.dst, u32(i32(ua()) >> (ub() & 31))); break;
            case ADDU: { const u32 x = ua(), y = ub(); write(i.dst, i.sat && x + y < x ? 0xffffffff : x + y); break; }
            case SUBU: write(i.dst, ua() - ub()); break;
            case MULU24: write(i.dst, (ua() & 0xffffff) * (ub() & 0xffffff)); break;
            case MULS24: write(i.dst, u32((i32(ua() << 8) >> 8) * i64(i32(ub() << 8) >> 8))); break;
            case MADU24: write(i.dst, (ua() & 0xffffff) * (ub() & 0xffffff) + uc()); break;
            case MULL: write(i.dst, (ua() & 0xffff) * (ub() & 0xffff)); break;
            case MADSH: write(i.dst, (((ua() >> 16) * (ub() & 0xffff)) << 16) + uc()); break;
            case MINF: put(fminf(fa(), fb())); break;
            case MAXF: put(fmaxf(fa(), fb())); break;
            case MINU: write(i.dst, std::min(ua(), ub())); break;
            case MAXU: write(i.dst, std::max(ua(), ub())); break;
            case MINS: write(i.dst, u32(std::min(i32(ua()), i32(ub())))); break;
            case MAXS: write(i.dst, u32(std::max(i32(ua()), i32(ub())))); break;
            case FLOOR: put(floorf(fa())); break;
            case CEIL: put(ceilf(fa())); break;
            case TRUNC: put(truncf(fa())); break;
            case RNDNE: put(nearbyintf(fa())); break;
            case SIGN: { const float v = fa(); put(v > 0 ? 1.f : v < 0 ? -1.f : v); break; }
            case ABSNEGF: put(fa()); break;
            case ABSNEGS: write(i.dst, ua()); break;
            case RCP: put(moved(1 / double(fa()))); break;
            case RSQ: put(moved(1 / std::sqrt(double(fa())))); break;
            case SQRT: put(moved(std::sqrt(double(fa())))); break;
            case EXP2: put(moved(std::exp2(double(fa())))); break;
            case LOG2: put(moved(std::log2(double(fa())))); break;
            case SIN: put(moved(std::sin(double(fa())))); break;
            case COS: put(moved(std::cos(double(fa())))); break;
            case ADD3: write(i.dst, ua() + ub() + uc()); break;   // nir_op_iadd3
            case ANDG: write(i.dst, (ua() & ub()) | uc()); break;
            case SHRM: write(i.dst, (ub() >> (ua() & 31)) & uc()); break;
            case SHLM: write(i.dst, (ub() << (ua() & 31)) & uc()); break;
            case SHRG: write(i.dst, (ub() >> (ua() & 31)) | uc()); break;
            case SHLG: write(i.dst, (ub() << (ua() & 31)) | uc()); break;
            case LOAD: { u32 at = i.dst.at; for (int l = 0; l < 4; ++l) if (i.lanes >> l & 1) { Src d = i.dst; d.at = at++; write(d, in[i.slot][l]); } break; }
            case STORE: for (int l = 0; l < i.lanes; ++l) { Src s = a; s.at += l; out[l] = raw(p, s); } break;
            case BR: if (bool(raw(p, a)) != i.brneg) pc = size_t(i.target) - 1; break;
            case BRAO: if (bool(raw(p, a)) != a.inv || bool(raw(p, b)) != b.inv) pc = size_t(i.target) - 1; break;
            case JUMP: pc = size_t(i.target) - 1; break;
            case END: return executed;
            case NOP: break;
            }
        }
        return executed;
    }
    using i64 = int64_t;
};
}  // namespace ir3

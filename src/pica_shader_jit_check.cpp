// --verify-shader-jit [programs] [seed]: random PICA vertex programs, run by
// the interpreter (run_shader) and by the JIT (find_compiled_shader), compared
// bit for bit. Programs mix every arithmetic opcode with random swizzles,
// masks, relative addressing and NaN/infinity/denormal values, plus the
// control flow the JIT compiles (IFU, IFC, CALL, CALLC, CALLU, JMPC, JMPU,
// LOOP). Programs the JIT declines run through the interpreter in the game,
// so they are counted but not compared.
#include "pica_shader_jit.h"
#include "video/internal.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace pica {
namespace {

struct Random {
    uint64_t state;
    uint32_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return uint32_t(state >> 16);
    }
    uint32_t below(uint32_t n) { return next() % n; }

    float value() {
        static const uint32_t specials[] = {
            0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fa00000, 0xffa00001,
            0x00000001, 0x807fffff, 0x3f800000, 0xbf800000, 0x7f7fffff, 0x00800000, 0x42fffe00, 0x4f000000,
            0xcf000000, 0x4effffff, 0xcf000001,
        };
        float f;
        switch (below(10)) {
        case 0:
        case 1:
            std::memcpy(&f, &specials[below(sizeof specials / sizeof specials[0])], 4);
            return f;
        case 2: {
            const uint32_t raw = next();
            std::memcpy(&f, &raw, 4);
            return f;
        }
        case 3:
        case 4: // small whole numbers for MOVA and relative addressing
            return float(int(below(120)) - 12) + (below(4) ? 0.0f : 0.5f);
        default:
            return (float(int32_t(next())) / 2147483648.0f) * std::ldexp(1.0f, int(below(40)) - 20);
        }
    }
};

const uint32_t ARITHMETIC[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e,
                               0x0f, 0x12, 0x12, 0x13, 0x13, 0x18, 0x19, 0x1a, 0x1b, 0x2e, 0x2e, 0x2f, 0x30,
                               0x34, 0x38, 0x3c, 0x3f};

struct Generator {
    Random &rng;
    ShaderSetup &s;
    uint32_t cursor = 0;     // main program
    uint32_t sub = 2048;     // subroutines live up here
    bool rare_ops = false;   // EX2/LG2 (the x86 JIT leaves them to the interpreter)
    uint32_t flow = 20;      // about 6 in `flow` instructions start a flow construct

    uint32_t arithmetic() {
        uint32_t op = ARITHMETIC[rng.below(sizeof ARITHMETIC / sizeof ARITHMETIC[0])];
        if (rare_ops && !rng.below(8)) op = 0x05 + rng.below(2);
        return (op << 26) | (rng.next() & 0x03ffffff);
    }

    uint32_t condition() { return rng.next() & (15u << 22); } // refs at 25/24, mode at 22-23

    void block(uint32_t &at, int depth, unsigned length, bool calls = true) {
        for (unsigned n = 0; n < length; ++n) {
            const uint32_t kind = depth < 3 ? 1 + rng.below(flow) : 0;
            const uint32_t pc = at;
            if (kind == 1 || kind == 2) { // IFC / IFU: then-block, else-block
                const uint32_t op = kind == 1 ? 0x28 : 0x27;
                ++at;
                block(at, depth + 1, 1 + rng.below(4), calls);
                const uint32_t dest = at;
                block(at, depth + 1, rng.below(4), calls);
                s.code[pc] = (op << 26) | condition() | dest << 10 | (at - dest);
            } else if (kind == 3) { // LOOP over a body using aL
                ++at;
                block(at, depth + 1, 1 + rng.below(3), calls);
                s.code[pc] = (0x29u << 26) | (rng.below(4) << 22) | (at - 1) << 10;
            } else if ((kind == 4 || kind == 5) && calls) { // CALL, CALLC, CALLU
                const uint32_t op = 0x24 + rng.below(3);
                const uint32_t dest = sub;
                block(sub, depth + 1, 1 + rng.below(4), false);
                s.code[pc] = (op << 26) | condition() | dest << 10 | (sub - dest);
                ++at;
            } else if (kind == 6) { // JMPC / JMPU forward
                const uint32_t op = rng.below(2) ? 0x2c : 0x2d;
                ++at;
                block(at, depth + 1, rng.below(3), calls);
                s.code[pc] = (op << 26) | condition() | at << 10 | rng.below(2);
            } else {
                s.code[at++] = arithmetic();
            }
        }
    }
};

void print_vec(const char *name, int index, const Vec4 &v) {
    uint32_t raw[4];
    std::memcpy(raw, v.v, 16);
    std::printf("  %s%-2d %08x %08x %08x %08x  (%g %g %g %g)\n", name, index, raw[0], raw[1], raw[2], raw[3], v.v[0],
                v.v[1], v.v[2], v.v[3]);
}

uint64_t revision = 0;

// 1 if the JIT and the interpreter differ on this input, 0 if they agree,
// -1 if the JIT declines the program.
int differs(const ShaderSetup &s, const Vec4 in[16], Vec4 expected[16], Vec4 out[16]) {
    const CompiledVertex compiled = find_compiled_shader(s, 0, ++revision);
    if (!compiled) return -1;
    Vec4 scratch[16];
    std::memset(scratch, 0x5a, sizeof scratch);
    std::memset(expected, 0, 16 * sizeof(Vec4));
    std::memset(out, 0, 16 * sizeof(Vec4));
    run_shader(s, 0, in, expected);
    compiled(s.f, in, out, scratch);
    return std::memcmp(expected, out, 16 * sizeof(Vec4)) != 0;
}

// Replace arithmetic instructions with NOP while the mismatch stays.
void minimize(ShaderSetup &s, const Vec4 in[16], uint32_t end) {
    Vec4 expected[16], out[16];
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t pc = 0; pc < 4096; ++pc) {
            const uint32_t word = s.code[pc], op = word >> 26;
            if (pc >= end && pc < 2048) continue;
            if (op >= 0x20 && op < 0x2e) continue;
            s.code[pc] = 0x21u << 26;
            if (differs(s, in, expected, out) == 1) changed = true;
            else s.code[pc] = word;
        }
    }
}

} // namespace

int verify_shader_jit(unsigned programs, uint64_t seed) {
    static ShaderSetup s;
    Random rng{seed * 0x9e3779b97f4a7c15ull + 0x2545f4914f6cdd1dull};
    uint64_t compiled_programs = 0, declined = 0, vertices = 0, mismatches = 0;
    for (unsigned program = 0; program < programs; ++program) {
        std::memset(s.code, 0, sizeof s.code);
        for (auto &d : s.swizzle) d = rng.next() & 0x7fffffff;
        for (auto &f : s.f)
            for (auto &c : f.v) c = rng.value();
        for (auto &integer : s.i) {
            integer[0] = uint8_t(rng.below(4));
            integer[1] = uint8_t(rng.below(100));
            integer[2] = uint8_t(rng.below(5));
            integer[3] = 0;
        }
        s.b = uint16_t(rng.next());
        Generator gen{rng, s};
        gen.rare_ops = !rng.below(4);
        static const uint32_t flows[] = {7, 20, 60, 400};
        gen.flow = flows[rng.below(4)];
        gen.block(gen.cursor, 0, 4 + rng.below(40));
        s.code[gen.cursor++] = 0x22u << 26; // END
        for (uint32_t pc = gen.cursor; pc < 2048; ++pc) s.code[pc] = 0x21u << 26; // NOP
        const uint32_t entry = 0;

        const CompiledVertex compiled = find_compiled_shader(s, entry, ++revision);
        if (!compiled) {
            ++declined;
            continue;
        }
        ++compiled_programs;
        for (int vertex = 0; vertex < 8; ++vertex) {
            Vec4 in[16], expected[16]{}, out[16]{}, scratch[16];
            for (auto &r : in)
                for (auto &c : r.v) c = rng.value();
            std::memset(scratch, 0x5a, sizeof scratch);
            run_shader(s, entry, in, expected);
            compiled(s.f, in, out, scratch);
            ++vertices;
            if (std::memcmp(expected, out, sizeof out) == 0) continue;
            if (++mismatches > 5) continue;
            std::printf("mismatch: program %u vertex %d (minimised)\n", program, vertex);
            minimize(s, in, gen.cursor);
            differs(s, in, expected, out);
            for (uint32_t pc = 0; pc < gen.cursor; ++pc) {
                const uint32_t word = s.code[pc];
                if (word == 0x21u << 26) continue;
                const uint32_t desc = s.swizzle[(word >> 26) >= 0x30 ? word & 0x1f : word & 0x7f];
                std::printf("  %04x: %08x  op %02x  desc %08x\n", pc, word, word >> 26, desc);
            }
            for (uint32_t pc = 2048; pc < gen.sub; ++pc)
                if (s.code[pc] != 0x21u << 26) std::printf("  %04x: %08x  op %02x\n", pc, s.code[pc], s.code[pc] >> 26);
            for (int r = 0; r < 16; ++r)
                if (std::memcmp(&expected[r], &out[r], 16)) {
                    print_vec("want o", r, expected[r]);
                    print_vec("got  o", r, out[r]);
                }
            for (int r = 0; r < 16; ++r) print_vec("in v", r, in[r]);
            std::printf("  b %04x i %08x %08x %08x %08x\n", s.b, s.i[0][0] | s.i[0][1] << 8 | s.i[0][2] << 16,
                        s.i[1][0] | s.i[1][1] << 8 | s.i[1][2] << 16, s.i[2][0] | s.i[2][1] << 8 | s.i[2][2] << 16,
                        s.i[3][0] | s.i[3][1] << 8 | s.i[3][2] << 16);
            break; // the program is minimised now
        }
    }
    std::printf("shader jit: %u programs, %llu compiled, %llu left to the interpreter, %llu vertices compared, "
                "%llu mismatches\n",
                programs, (unsigned long long)compiled_programs, (unsigned long long)declined,
                (unsigned long long)vertices, (unsigned long long)mismatches);
    return mismatches || !compiled_programs ? 1 : 0;
}

} // namespace pica

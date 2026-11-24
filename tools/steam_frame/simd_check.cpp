// Checks that the AArch64 build of the PICA shader arithmetic and the SSE
// helpers (src/sm3dl_simd.h) gives the same results as x86-64. Build it for
// both, run both, and compare the printed hashes:
//
//   clang++ -std=c++20 -O2 -ffp-contract=off -Isrc tools/steam_frame/simd_check.cpp -o check-x64
//   clang++ --target=aarch64-linux-gnu ... (same flags, the sniper sysroot) -o check-arm64
//
// "exact" hashes every output bit. "canonical" turns every NaN into one value
// first: a NaN made from non-NaN inputs (inf - inf) is 0xFFC00000 on x86 and
// 0x7FC00000 on ARM, so only that hash has to match. The NaN count must match
// too, so NaN-ness itself never differs.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#define LOG(...) std::fprintf(stderr, __VA_ARGS__)

namespace pica {
struct Vec4 {
    float v[4];
    float &operator[](int i) { return v[i]; }
    float operator[](int i) const { return v[i]; }
};
struct ShaderSetup {
    uint32_t code[4096];
    uint32_t swizzle[128];
    Vec4 f[96];
    uint8_t i[4][4];
    uint16_t b;
};
} // namespace pica

#include "pica_shader_arithmetic.h"

namespace {

uint64_t state = 0x9e3779b97f4a7c15ull;
uint32_t next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return uint32_t(state >> 16);
}

float special() {
    static const uint32_t bits[] = {
        0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fa00000, // NaNs incl. signalling
        0x00000001, 0x807fffff, 0x3f800000, 0xbf800000, 0x7f7fffff, 0x00800000, 0x42fffe00,
    };
    float f;
    std::memcpy(&f, &bits[next() % (sizeof bits / sizeof bits[0])], 4);
    return f;
}

float value() {
    const uint32_t kind = next() % 8;
    if (kind == 0) return special();
    if (kind == 1) {
        uint32_t raw = next();
        float f;
        std::memcpy(&f, &raw, 4);
        return f;
    }
    return (float(int32_t(next())) / 2147483648.0f) * std::ldexp(1.0f, int(next() % 40) - 20);
}

struct Hash {
    uint64_t exact = 0xcbf29ce484222325ull, canonical = 0xcbf29ce484222325ull;
    uint64_t nans = 0, values = 0;
    void add(float f) {
        uint32_t raw;
        std::memcpy(&raw, &f, 4);
        exact = (exact ^ raw) * 0x100000001b3ull;
        if (f != f) {
            ++nans;
            raw = 0x7fc00000;
        }
        canonical = (canonical ^ raw) * 0x100000001b3ull;
        ++values;
    }
    void add(bool b) {
        exact = (exact ^ b) * 0x100000001b3ull;
        canonical = (canonical ^ b) * 0x100000001b3ull;
    }
};

const uint32_t OPS[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
                        0x0e, 0x0f, 0x12, 0x13, 0x18, 0x19, 0x1a, 0x1b, 0x2e, 0x2f, 0x30, 0x38};

} // namespace

int main() {
    using namespace pica;
    static ShaderSetup s;
    Hash shader, helpers;
    for (int round = 0; round < 200000; ++round) {
        for (auto &d : s.swizzle) d = next() & 0x7fffffff;
        for (auto &f : s.f)
            for (auto &c : f.v) c = value();
        Vec4 in[16], out[16], tmp[16];
        for (auto *bank : {in, out, tmp})
            for (int r = 0; r < 16; ++r)
                for (auto &c : bank[r].v) c = value();
        int32_t addr[4] = {0, int32_t(next() % 8) - 4, int32_t(next() % 8) - 4, int32_t(next() % 8)};
        bool cond[2] = {false, false};
        const uint32_t op = OPS[next() % (sizeof OPS / sizeof OPS[0])];
        uint32_t ins = (op << 26) | (next() & 0x03ffffff);
        if (op >= 0x30) ins = (op << 26) | (next() & 0x0fffffff);
        // Different pc per round so the decode cache sees new words.
        run_arithmetic(s, uint32_t(round), ins, in, out, tmp, addr, cond);
        for (auto *bank : {out, tmp})
            for (int r = 0; r < 16; ++r)
                for (float c : bank[r].v) shader.add(c);
        shader.add(cond[0]);
        shader.add(cond[1]);
        for (int a : addr) shader.add(float(a));

        // The triangle path (gpu.cpp), the colour clamp (pica.cpp) and the
        // coherent midpoint (transform_coherent_gpu.inc), as the runtime uses them.
        alignas(16) float a[4], b[4], r[4];
        for (int i = 0; i < 4; ++i) a[i] = value(), b[i] = value();
        _mm_store_ps(r, _mm_div_ps(_mm_setr_ps(a[0], a[1], a[2], a[3]), _mm_setr_ps(b[0], b[0], b[1], b[1])));
        for (float c : r) helpers.add(c);
        _mm_storeu_ps(r, _mm_min_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), _mm_loadu_ps(a)), _mm_set1_ps(1.0f)));
        for (float c : r) helpers.add(c);
        _mm_storeu_ps(r, _mm_mul_ps(_mm_add_ps(_mm_load_ps(a), _mm_loadu_ps(b)), _mm_set1_ps(0.5f)));
        for (float c : r) helpers.add(c);
        _mm_storeu_ps(r, _mm_max_ps(_mm_loadu_ps(a), _mm_loadu_ps(b)));
        for (float c : r) helpers.add(c);
        _mm_storeu_ps(r, _mm_shuffle_ps(_mm_loadu_ps(a), _mm_loadu_ps(b), _MM_SHUFFLE(3, 0, 2, 1)));
        for (float c : r) helpers.add(c);
    }
    std::printf("shader:  exact %016llx canonical %016llx nans %llu of %llu\n", (unsigned long long)shader.exact,
                (unsigned long long)shader.canonical, (unsigned long long)shader.nans,
                (unsigned long long)shader.values);
    std::printf("helpers: exact %016llx canonical %016llx nans %llu of %llu\n", (unsigned long long)helpers.exact,
                (unsigned long long)helpers.canonical, (unsigned long long)helpers.nans,
                (unsigned long long)helpers.values);
    return 0;
}

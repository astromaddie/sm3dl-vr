#pragma once

// The handful of SSE intrinsics the runtime uses, for x86-64 and AArch64.
// On x86-64 this is just <immintrin.h>. On AArch64 each one is a NEON
// version with the same result as SSE: MINPS and MAXPS pick by compare (so
// a NaN picks the second operand), compares are ordered, and PSHUFB only ever
// sees in-range indices here. Arithmetic is plain IEEE on both, so finite
// results, infinities and NaN-ness match. One thing doesn't: a NaN made from
// non-NaN inputs (inf - inf) is 0xFFC00000 on x86 and 0x7FC00000 on ARM,
// the same as the scalar code built for each.

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define SM3DL_SIMD_X86 1
#include <immintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#define SM3DL_SIMD_X86 0
#include <arm_neon.h>
#include <cstdint>

typedef float32x4_t __m128;
typedef int32x4_t __m128i;

#define _MM_SHUFFLE(z, y, x, w) (((z) << 6) | ((y) << 4) | ((x) << 2) | (w))
// SHUFPS: the low two lanes come from a, the high two from b.
#define _mm_shuffle_ps(a, b, imm)                                                                   \
    __builtin_shufflevector((__m128)(a), (__m128)(b), (imm) & 3, ((imm) >> 2) & 3,                 \
                            (((imm) >> 4) & 3) + 4, (((imm) >> 6) & 3) + 4)

static inline __m128 _mm_loadu_ps(const float *p) { return vld1q_f32(p); }
static inline __m128 _mm_load_ps(const float *p) { return vld1q_f32(p); }
static inline void _mm_storeu_ps(float *p, __m128 v) { vst1q_f32(p, v); }
static inline void _mm_store_ps(float *p, __m128 v) { vst1q_f32(p, v); }
static inline __m128 _mm_set1_ps(float x) { return vdupq_n_f32(x); }
static inline __m128 _mm_setr_ps(float a, float b, float c, float d) {
    const float lanes[4] = {a, b, c, d};
    return vld1q_f32(lanes);
}
static inline __m128i _mm_setr_epi32(int a, int b, int c, int d) {
    const int32_t lanes[4] = {a, b, c, d};
    return vld1q_s32(lanes);
}
static inline __m128i _mm_loadu_si128(const __m128i *p) { return vld1q_s32(reinterpret_cast<const int32_t *>(p)); }
static inline __m128 _mm_castsi128_ps(__m128i v) { return vreinterpretq_f32_s32(v); }
static inline __m128i _mm_castps_si128(__m128 v) { return vreinterpretq_s32_f32(v); }
static inline float _mm_cvtss_f32(__m128 v) { return vgetq_lane_f32(v, 0); }

static inline __m128 _mm_and_ps(__m128 a, __m128 b) {
    return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b)));
}
// ANDNPS is (~a) & b.
static inline __m128 _mm_andnot_ps(__m128 a, __m128 b) {
    return vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(b), vreinterpretq_u32_f32(a)));
}
static inline __m128 _mm_or_ps(__m128 a, __m128 b) {
    return vreinterpretq_f32_u32(vorrq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b)));
}
static inline __m128 _mm_xor_ps(__m128 a, __m128 b) {
    return vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b)));
}

static inline __m128 _mm_add_ps(__m128 a, __m128 b) { return vaddq_f32(a, b); }
static inline __m128 _mm_mul_ps(__m128 a, __m128 b) { return vmulq_f32(a, b); }
static inline __m128 _mm_div_ps(__m128 a, __m128 b) { return vdivq_f32(a, b); }
// MINPS/MAXPS return the second operand unless the compare holds (NaN included).
// The empty asm keeps LLVM from turning the select into FMINNM/FMAXNM, which
// would quiet a signalling NaN that MINPS passes through untouched.
static inline __m128 _mm_min_ps(__m128 a, __m128 b) {
    uint32x4_t take_a = vcltq_f32(a, b);
    __asm__("" : "+w"(take_a));
    return vbslq_f32(take_a, a, b);
}
static inline __m128 _mm_max_ps(__m128 a, __m128 b) {
    uint32x4_t take_a = vcgtq_f32(a, b);
    __asm__("" : "+w"(take_a));
    return vbslq_f32(take_a, a, b);
}

static inline __m128 _mm_cmpge_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vcgeq_f32(a, b)); }
static inline __m128 _mm_cmplt_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vcltq_f32(a, b)); }
static inline __m128 _mm_cmpord_ps(__m128 a, __m128 b) {
    return vreinterpretq_f32_u32(vandq_u32(vceqq_f32(a, a), vceqq_f32(b, b)));
}
static inline __m128 _mm_cmpunord_ps(__m128 a, __m128 b) {
    return vreinterpretq_f32_u32(vmvnq_u32(vandq_u32(vceqq_f32(a, a), vceqq_f32(b, b))));
}

// PSHUFB with indices 0-15 (the shader swizzle table never sets bit 7).
static inline __m128i _mm_shuffle_epi8(__m128i a, __m128i order) {
    return vreinterpretq_s32_u8(vqtbl1q_u8(vreinterpretq_u8_s32(a), vreinterpretq_u8_s32(order)));
}
#else
#error "sm3dl_simd.h supports x86-64 and AArch64"
#endif

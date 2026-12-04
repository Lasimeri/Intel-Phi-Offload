/* kncv32.h: 16-lane FP32/INT32 MVEX compute + 64-byte-padded FP16 memory super-layer.
 *
 * Architectural law:
 *   - 0 x87, 0 FP64 (*pd / v8d), 0 SSE/AVX/MMX.
 *   - Compute in 16-lane FP32 (v16f) & 16-lane INT32/UINT32 (v16i/v16u) -> 2.377 TFLOP/s on 60 cores.
 *   - Memory & DMA storage in 64-byte-padded FP16 (KV32_PAD_F16: multiples of 32 f16_t = 64 B lines)
 *     using KNC MVEX hardware CV_F16 (SSS=3) up/down-conversion at zero extra instruction cost.
 *   - Option A+C Hybrid:
 *       default (Option A): full hardware VFMADD231PS FMA + 1-cycle VEXP223PS/VLOG2PS/VRCP23PS/VRSQRT23PS.
 *       -DKV32_STRICT_FP32 (Option C): disables FMA contraction for strict Java diagnostic gates.
 *   - One portable source for host (clang) and card (phiclang -DKNCV_CARD).
 */
#ifndef KNCV32_H
#define KNCV32_H

#include <stdint.h>

typedef float v16f __attribute__((vector_size(64), aligned(64)));
typedef int32_t v16i __attribute__((vector_size(64), aligned(64)));
typedef uint32_t v16u __attribute__((vector_size(64), aligned(64)));
typedef uint16_t f16_t;

/* 64-byte cache-line padding for FP16 arrays (32 f16_t = 64 B) and FP32/INT32 arrays (16 elems = 64 B). */
#define KV32_PAD_F16(n) (((uint32_t)(n) + 31u) & ~31u)
#define KV32_PAD_F32(n) (((uint32_t)(n) + 15u) & ~15u)
#define KV32_AL64 __attribute__((aligned(64)))
#define KV32_INLINE static inline __attribute__((always_inline, unused))

/* Swizzle selectors (Intel 327364-001 Table 2.2) */
enum {
    KV32_SW_NONE = 0,
    KV32_SW_CDAB = 1,
    KV32_SW_BADC = 2,
    KV32_SW_DACB = 3,
    KV32_SW_AAAA = 4,
    KV32_SW_BBBB = 5,
    KV32_SW_CCCC = 6,
    KV32_SW_DDDD = 7
};

/* Rounding modes for vrndfxpntps (Intel 327364-001 Table 6.28) */
enum {
    KV32_RN_NEAREST = 0,
    KV32_RN_FLOOR   = 1,
    KV32_RN_CEIL    = 2,
    KV32_RN_TRUNC   = 3
};

/* 16-wide 64-bit unsigned integer represented as split (lo, hi) 32-bit MVEX vectors. */
typedef struct {
    v16u lo;
    v16u hi;
} v16u64;

/* Out-of-line gather/scatter symbols (src/card/mvex_fp16.S and src/card/mcgather.S) */
void mc_gather16(int32_t *out, const int32_t *table, const int32_t *idx);
void mc_gather16_f16(float *out, const f16_t *table, const int32_t *idx);
void mc_scatter16_f16(f16_t *table, const int32_t *idx, const float *in);
void mc_gather16_u8(int32_t *out, const uint8_t *table, const int32_t *idx);
void mc_scatter16_i32(int32_t *table, const int32_t *idx, const int32_t *in);
void mc_gather16_f16_pf0(const f16_t *table, const int32_t *idx);

#ifdef KNCV_CARD
/* ================================================================ KNC CARD (MVEX FP32/INT32 ONLY) */
typedef uint16_t kmask;
#define KV32_UF ((v16f)__builtin_ia32_undef512())
#define KV32_UI ((v16i)__builtin_ia32_undef512())

/* Masks and comparisons */
KV32_INLINE kmask k_eq_f(v16f a, v16f b)  { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 0, 0); }
KV32_INLINE kmask k_lt_f(v16f a, v16f b)  { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 1, 0); }
KV32_INLINE kmask k_le_f(v16f a, v16f b)  { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 2, 0); }
KV32_INLINE kmask k_nan_f(v16f a, v16f b) { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 3, 0); }
KV32_INLINE kmask k_eq_i(v16i a, v16i b)  { return __builtin_ia32_knc_vpcmpeqd_kzz(0xFFFF, a, b, 0); }
KV32_INLINE kmask k_lt_i(v16i a, v16i b)  { return __builtin_ia32_knc_vpcmpltd_kzz(0xFFFF, a, b, 0); }
KV32_INLINE kmask k_lt_u(v16u a, v16u b)  { return __builtin_ia32_knc_vpcmpud_kzzi(0xFFFF, (v16i)a, (v16i)b, 1, 0); }
KV32_INLINE kmask k_and(kmask a, kmask b) { return (kmask)(a & b); }
KV32_INLINE kmask k_or(kmask a, kmask b)  { return (kmask)(a | b); }
KV32_INLINE kmask k_xor(kmask a, kmask b) { return (kmask)(a ^ b); }
KV32_INLINE kmask k_not(kmask a)          { return (kmask)(~a); }
KV32_INLINE int k_any(kmask a)            { return a != 0; }
KV32_INLINE uint32_t k_popcnt(kmask a)    { return (uint32_t)__builtin_popcount((uint32_t)a); }
KV32_INLINE uint16_t k_bits(kmask a)      { return (uint16_t)a; }
KV32_INLINE kmask k_zero(void)            { return 0u; }

/* Predicated blend: m ? a : b */
KV32_INLINE v16f sel_f(kmask m, v16f a, v16f b) { return __builtin_ia32_knc_vblendmps_zzz(m, b, a, 0); }
KV32_INLINE v16i sel_i(kmask m, v16i a, v16i b) { return __builtin_ia32_knc_vpblendmd_zzz(m, b, a, 0); }
KV32_INLINE v16u sel_u(kmask m, v16u a, v16u b) { return (v16u)__builtin_ia32_knc_vpblendmd_zzz(m, (v16i)b, (v16i)a, 0); }

/* Broadcasts from memory (no scalar float variables) */
KV32_INLINE v16f bc_f(const float *p)    { return __builtin_ia32_knc_vbroadcastss_zm(KV32_UF, 0xFFFF, p, 0); }
KV32_INLINE v16f bc_f16(const f16_t *p)  { return __builtin_ia32_knc_vbroadcastss_zm(KV32_UF, 0xFFFF, p, 3); }
KV32_INLINE v16i bc_i(const int32_t *p)  { return __builtin_ia32_knc_vpbroadcastd_zm(KV32_UI, 0xFFFF, p, 0); }
KV32_INLINE v16u bc_u(const uint32_t *p) { return (v16u)__builtin_ia32_knc_vpbroadcastd_zm(KV32_UI, 0xFFFF, p, 0); }

/* Padded FP16 loads & stores (SSS = 3 = CV_F16, zero extra instructions!) */
KV32_INLINE v16f ld_f16(const f16_t *p)           { return __builtin_ia32_knc_vmovaps_zm(KV32_UF, 0xFFFF, p, 3); }
KV32_INLINE v16f ld_f16_nt(const f16_t *p)        { return __builtin_ia32_knc_vmovaps_zm(KV32_UF, 0xFFFF, p, 3 | 8); }
KV32_INLINE void st_f16(f16_t *p, v16f x)         { __builtin_ia32_knc_vmovaps_mz(0xFFFF, p, x, 3); }
KV32_INLINE void st_f16_nrngo(f16_t *p, v16f x)   { __builtin_ia32_knc_vmovnrngoaps_mz(0xFFFF, p, x, 3); }
KV32_INLINE void st_f32_nrngo(float *p, v16f x)   { __builtin_ia32_knc_vmovnrngoaps_mz(0xFFFF, p, x, 0); }

/* Inline byte / uint16 up/down-conversions */
KV32_INLINE v16i ld_u8_i(const uint8_t *p)        { return __builtin_ia32_knc_vmovdqa32_zm(KV32_UI, 0xFFFF, p, 4); }
KV32_INLINE void st_u8_i(uint8_t *p, v16i x)      { __builtin_ia32_knc_vmovdqa32_mz(0xFFFF, p, x, 4); }
KV32_INLINE v16i ld_u16_i(const uint16_t *p)      { return __builtin_ia32_knc_vmovdqa32_zm(KV32_UI, 0xFFFF, p, 6); }
KV32_INLINE void st_u16_i(uint16_t *p, v16i x)    { __builtin_ia32_knc_vmovdqa32_mz(0xFFFF, p, x, 6); }

/* Hardware stream compaction into packed FP16 or INT32 queues!
 * NOTE: vpackstorelps writes lanes up to next 64-byte line boundary; vpackstorehps writes remaining
 * lanes into the next cache line (dst + 32 f16_t = +64 bytes; dst + 16 int32_t = +64 bytes).
 * Caller must guarantee at least 64 bytes of tail slack past the last written element. */
KV32_INLINE f16_t *packstore_f16(f16_t *dst, kmask k, v16f x)
{
    __builtin_ia32_knc_vpackstorelps_mz(k, dst, x, 3);
    __builtin_ia32_knc_vpackstorehps_mz(k, dst + 32, x, 3);
    return dst + k_popcnt(k);
}
KV32_INLINE int32_t *packstore_i32(int32_t *dst, kmask k, v16i x)
{
    __builtin_ia32_knc_vpackstoreld_mz(k, dst, x, 0);
    __builtin_ia32_knc_vpackstorehd_mz(k, dst + 16, x, 0);
    return dst + k_popcnt(k);
}

/* FMA: 231 ties dst to c (c = a*b + c); 213 ties dst to a (a = a*b + c, zero vmovaps for Horner/in-place!) */
KV32_INLINE v16f fmadd_hw_f(v16f a, v16f b, v16f c)    { return __builtin_ia32_knc_vfmadd231ps_zzz(c, 0xFFFF, a, b, 0); }
KV32_INLINE v16f fmadd213_hw_f(v16f a, v16f b, v16f c) { return __builtin_ia32_knc_vfmadd213ps_zzz(a, 0xFFFF, b, c, 0); }
#ifdef KV32_STRICT_FP32
KV32_INLINE v16f fmadd_f(v16f a, v16f b, v16f c)    { return (a * b) + c; }
KV32_INLINE v16f fmadd213_f(v16f a, v16f b, v16f c) { return (a * b) + c; }
KV32_INLINE v16f fmadd_f16m(v16f a, const f16_t *b_f16, v16f c) { return (a * ld_f16(b_f16)) + c; }
#else
KV32_INLINE v16f fmadd_f(v16f a, v16f b, v16f c)    { return __builtin_ia32_knc_vfmadd231ps_zzz(c, 0xFFFF, a, b, 0); }
KV32_INLINE v16f fmadd213_f(v16f a, v16f b, v16f c) { return __builtin_ia32_knc_vfmadd213ps_zzz(a, 0xFFFF, b, c, 0); }
KV32_INLINE v16f fmadd_f16m(v16f a, const f16_t *b_f16, v16f c)
{
    return __builtin_ia32_knc_vfmadd231ps_zzm(c, 0xFFFF, a, b_f16, 3);
}
#endif

/* Zero-cost register swizzles and full 16-lane permute */
#define swiz_f(v, s) __builtin_ia32_knc_vmovaps_zz(KV32_UF, 0xFFFF, (v), (s))
#define swiz_i(v, s) __builtin_ia32_knc_vmovdqa32_zz(KV32_UI, 0xFFFF, (v), (s))
KV32_INLINE v16i perm_i(v16i idx, v16i src) { return __builtin_ia32_knc_vpermd_zzz(KV32_UI, 0xFFFF, idx, src); }
KV32_INLINE v16f perm_f(v16i idx, v16f src) { return (v16f)__builtin_ia32_knc_vpermd_zzz(KV32_UI, 0xFFFF, idx, (v16i)src); }

/* Hardware FP32 rounding & transcendentals (Intel 327364-001) */
#define rnd_f(x, mode) __builtin_ia32_knc_vrndfxpntps_zzi(KV32_UF, 0xFFFF, (x), (mode), 0)
KV32_INLINE v16f floor_f(v16f x) { return rnd_f(x, KV32_RN_FLOOR); }
KV32_INLINE v16f ceil_f(v16f x)  { return rnd_f(x, KV32_RN_CEIL); }
KV32_INLINE v16f trunc_f(v16f x) { return rnd_f(x, KV32_RN_TRUNC); }
KV32_INLINE v16i floor_i_f(v16f x) { return __builtin_ia32_knc_vcvtfxpntps2dq_zzi(KV32_UI, 0xFFFF, x, 1, 0); }
KV32_INLINE v16i trunc_i_f(v16f x) { return __builtin_ia32_knc_vcvtfxpntps2dq_zzi(KV32_UI, 0xFFFF, x, 3, 0); }
KV32_INLINE v16f pick16_f(const float *t16, v16i h) { return (v16f)__builtin_ia32_knc_vpermd_zzm((v16i){ 0 }, 0xFFFF, h, t16, 0); }
KV32_INLINE v16f rcp23_f(v16f x)   { return __builtin_ia32_knc_vrcp23ps_zz(KV32_UF, 0xFFFF, x, 0); }
KV32_INLINE v16f rsqrt23_f(v16f x) { return __builtin_ia32_knc_vrsqrt23ps_zz(KV32_UF, 0xFFFF, x, 0); }
KV32_INLINE v16f log2_f(v16f x)    { return __builtin_ia32_knc_vlog2ps_zz(KV32_UF, 0xFFFF, x, 0); }
KV32_INLINE v16f exp2_f(v16f x)
{
    /* 327364-001 p190: vcvtfxpntps2dq with imm8 = 0x50 (Q8.24, RN_NEAREST), then vexp223ps */
    v16i q8_24 = __builtin_ia32_knc_vcvtfxpntps2dq_zzi(KV32_UI, 0xFFFF, x, 0x50, 0);
    return __builtin_ia32_knc_vexp223ps_zz(KV32_UF, 0xFFFF, (v16f)q8_24, 0);
}
KV32_INLINE v16f scale_f(v16f x, v16f e) { return __builtin_ia32_knc_vscaleps_zzz(KV32_UF, 0xFFFF, x, e, 0); }
KV32_INLINE v16f minnum_f(v16f a, v16f b) { return __builtin_ia32_knc_vgminps_zzz(KV32_UF, 0xFFFF, a, b, 0); }
KV32_INLINE v16f maxnum_f(v16f a, v16f b) { return __builtin_ia32_knc_vgmaxps_zzz(KV32_UF, 0xFFFF, a, b, 0); }

/* Unsigned 32x32->hi32 multiply (for 16-wide 64-bit multiply) */
KV32_INLINE v16u mulhu_u(v16u a, v16u b) { return (v16u)__builtin_ia32_knc_vpmulhud_zzz(KV32_UI, 0xFFFF, (v16i)a, (v16i)b, 0); }
KV32_INLINE v16u mask_add_u(v16u src, kmask k, v16u a, v16u b)
{
    return (v16u)__builtin_ia32_knc_vpaddd_zzz((v16i)src, k, (v16i)a, (v16i)b, 0);
}

/* Out-of-line gathers/scatters */
KV32_INLINE v16i gather_i(const int32_t *t, v16i idx) { v16i i = idx, o; mc_gather16((int32_t *)&o, t, (const int32_t *)&i); return o; }
KV32_INLINE v16f gather_f16(const f16_t *t, v16i idx) { v16i i = idx; v16f o; mc_gather16_f16((float *)&o, t, (const int32_t *)&i); return o; }
KV32_INLINE void scatter_f16(f16_t *t, v16i idx, v16f v) { v16i i = idx; v16f x = v; mc_scatter16_f16(t, (const int32_t *)&i, (const float *)&x); }
KV32_INLINE v16i gather_u8(const uint8_t *t, v16i idx) { v16i i = idx, o; mc_gather16_u8((int32_t *)&o, t, (const int32_t *)&i); return o; }
KV32_INLINE void scatter_i32(int32_t *t, v16i idx, v16i v) { v16i i = idx, x = v; mc_scatter16_i32(t, (const int32_t *)&i, (const int32_t *)&x); }

/* Full KNC fence (no mfence on KNC) */
KV32_INLINE void kv32_fence(void) { __asm__ __volatile__("lock addq $0, (%%rsp)" ::: "memory", "cc"); }

#else
/* ================================================================ HOST PORTABLE REFERENCE (CLANG) */
#include <math.h>
#include <string.h>

typedef v16i kmask;

/* Bit-exact IEEE-754 binary16 <-> binary32 conversions (round-to-nearest-even) */
KV32_INLINE float kv32_f16_to_f32_scalar(f16_t h)
{
    uint32_t s = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x03FFu;
    uint32_t out;
    if (e == 0) {
        if (m == 0) {
            out = s;
        } else {
            e = 127 - 14;
            while ((m & 0x0400u) == 0) { m <<= 1; e--; }
            m &= 0x03FFu;
            out = s | (e << 23) | (m << 13);
        }
    } else if (e == 31) {
        out = s | 0x7F800000u | (m ? (0x00400000u | (m << 13)) : 0u);
    } else {
        out = s | ((e + 112u) << 23) | (m << 13);
    }
    float f;
    memcpy(&f, &out, 4);
    return f;
}

KV32_INLINE f16_t kv32_f32_to_f16_scalar(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    uint16_t s = (uint16_t)((b >> 16) & 0x8000u);
    int32_t e = (int32_t)((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = b & 0x007FFFFFu;
    if (((b >> 23) & 0xFFu) == 0xFFu) {
        if (m == 0) return (f16_t)(s | 0x7C00u);
        return (f16_t)(s | 0x7E00u | (uint16_t)(m >> 13));
    }
    if (e <= 0) {
        if (e < -10) return s;
        uint32_t mant = m | 0x00800000u;
        uint32_t shift = (uint32_t)(14 - e);
        uint32_t half = 1u << (shift - 1);
        uint32_t rem = mant & ((1u << shift) - 1);
        uint32_t q = mant >> shift;
        if (rem > half || (rem == half && (q & 1u))) q++;
        return (f16_t)(s | q);
    }
    if (e >= 31) return (f16_t)(s | 0x7C00u);
    uint32_t rem = m & 0x1FFFu;
    uint32_t q = m >> 13;
    if (rem > 0x1000u || (rem == 0x1000u && (q & 1u))) {
        q++;
        if (q == 0x0400u) { q = 0; e++; if (e >= 31) return (f16_t)(s | 0x7C00u); }
    }
    return (f16_t)(s | ((uint32_t)e << 10) | q);
}

KV32_INLINE kmask k_eq_f(v16f a, v16f b)  { return (v16i)(a == b); }
KV32_INLINE kmask k_lt_f(v16f a, v16f b)  { return (v16i)(a < b); }
KV32_INLINE kmask k_le_f(v16f a, v16f b)  { return (v16i)(a <= b); }
KV32_INLINE kmask k_nan_f(v16f a, v16f b) { return (v16i)(a != a) | (v16i)(b != b); }
KV32_INLINE kmask k_eq_i(v16i a, v16i b)  { return (v16i)(a == b); }
KV32_INLINE kmask k_lt_i(v16i a, v16i b)  { return (v16i)(a < b); }
KV32_INLINE kmask k_lt_u(v16u a, v16u b)  { return (v16i)(a < b); }
KV32_INLINE kmask k_and(kmask a, kmask b) { return a & b; }
KV32_INLINE kmask k_or(kmask a, kmask b)  { return a | b; }
KV32_INLINE kmask k_xor(kmask a, kmask b) { return a ^ b; }
KV32_INLINE kmask k_not(kmask a)          { return ~a; }
KV32_INLINE int k_any(kmask a)            { int r = 0; for (int i = 0; i < 16; i++) r |= a[i]; return r != 0; }
KV32_INLINE uint32_t k_popcnt(kmask a)    { uint32_t c = 0; for (int i = 0; i < 16; i++) c += (uint32_t)(a[i] != 0); return c; }
KV32_INLINE uint16_t k_bits(kmask a)      { uint16_t m = 0; for (int i = 0; i < 16; i++) if (a[i]) m |= (uint16_t)(1u << i); return m; }
KV32_INLINE kmask k_zero(void)            { return (v16i){ 0 }; }

KV32_INLINE v16f sel_f(kmask m, v16f a, v16f b) { return (v16f)(((v16i)a & m) | ((v16i)b & ~m)); }
KV32_INLINE v16i sel_i(kmask m, v16i a, v16i b) { return (a & m) | (b & ~m); }
KV32_INLINE v16u sel_u(kmask m, v16u a, v16u b) { return (a & (v16u)m) | (b & ~(v16u)m); }

KV32_INLINE v16f bc_f(const float *p)    { v16f r; for (int i = 0; i < 16; i++) r[i] = *p; return r; }
KV32_INLINE v16f bc_f16(const f16_t *p)  { float v = kv32_f16_to_f32_scalar(*p); v16f r; for (int i = 0; i < 16; i++) r[i] = v; return r; }
KV32_INLINE v16i bc_i(const int32_t *p)  { v16i r; for (int i = 0; i < 16; i++) r[i] = *p; return r; }
KV32_INLINE v16u bc_u(const uint32_t *p) { v16u r; for (int i = 0; i < 16; i++) r[i] = *p; return r; }

KV32_INLINE v16f ld_f16(const f16_t *p)         { v16f r; for (int i = 0; i < 16; i++) r[i] = kv32_f16_to_f32_scalar(p[i]); return r; }
KV32_INLINE v16f ld_f16_nt(const f16_t *p)      { return ld_f16(p); }
KV32_INLINE void st_f16(f16_t *p, v16f x)       { for (int i = 0; i < 16; i++) p[i] = kv32_f32_to_f16_scalar(x[i]); }
KV32_INLINE void st_f16_nrngo(f16_t *p, v16f x) { st_f16(p, x); }
KV32_INLINE void st_f32_nrngo(float *p, v16f x) { *(v16f *)p = x; }

KV32_INLINE v16i ld_u8_i(const uint8_t *p)      { v16i r; for (int i = 0; i < 16; i++) r[i] = (int32_t)p[i]; return r; }
KV32_INLINE void st_u8_i(uint8_t *p, v16i x)    { for (int i = 0; i < 16; i++) p[i] = (uint8_t)x[i]; }
KV32_INLINE v16i ld_u16_i(const uint16_t *p)    { v16i r; for (int i = 0; i < 16; i++) r[i] = (int32_t)p[i]; return r; }
KV32_INLINE void st_u16_i(uint16_t *p, v16i x)  { for (int i = 0; i < 16; i++) p[i] = (uint16_t)x[i]; }

KV32_INLINE f16_t *packstore_f16(f16_t *dst, kmask k, v16f x)
{
    for (int i = 0; i < 16; i++) if (k[i]) *dst++ = kv32_f32_to_f16_scalar(x[i]);
    return dst;
}
KV32_INLINE int32_t *packstore_i32(int32_t *dst, kmask k, v16i x)
{
    for (int i = 0; i < 16; i++) if (k[i]) *dst++ = x[i];
    return dst;
}

KV32_INLINE v16f fmadd_hw_f(v16f a, v16f b, v16f c)    { return __builtin_elementwise_fma(a, b, c); }
KV32_INLINE v16f fmadd213_hw_f(v16f a, v16f b, v16f c) { return __builtin_elementwise_fma(a, b, c); }
#ifdef KV32_STRICT_FP32
KV32_INLINE v16f fmadd_f(v16f a, v16f b, v16f c)    { return (a * b) + c; }
KV32_INLINE v16f fmadd213_f(v16f a, v16f b, v16f c) { return (a * b) + c; }
KV32_INLINE v16f fmadd_f16m(v16f a, const f16_t *b_f16, v16f c) { return (a * ld_f16(b_f16)) + c; }
#else
KV32_INLINE v16f fmadd_f(v16f a, v16f b, v16f c)    { return __builtin_elementwise_fma(a, b, c); }
KV32_INLINE v16f fmadd213_f(v16f a, v16f b, v16f c) { return __builtin_elementwise_fma(a, b, c); }
KV32_INLINE v16f fmadd_f16m(v16f a, const f16_t *b_f16, v16f c) { return __builtin_elementwise_fma(a, ld_f16(b_f16), c); }
#endif

KV32_INLINE v16f swiz_f(v16f v, int s)
{
    static const int P[8][4] = {{0,1,2,3},{1,0,3,2},{2,3,0,1},{1,2,0,3},{0,0,0,0},{1,1,1,1},{2,2,2,2},{3,3,3,3}};
    v16f r;
    for (int g = 0; g < 16; g += 4) for (int j = 0; j < 4; j++) r[g + j] = v[g + P[s & 7][j]];
    return r;
}
KV32_INLINE v16i swiz_i(v16i v, int s)
{
    static const int P[8][4] = {{0,1,2,3},{1,0,3,2},{2,3,0,1},{1,2,0,3},{0,0,0,0},{1,1,1,1},{2,2,2,2},{3,3,3,3}};
    v16i r;
    for (int g = 0; g < 16; g += 4) for (int j = 0; j < 4; j++) r[g + j] = v[g + P[s & 7][j]];
    return r;
}
KV32_INLINE v16i perm_i(v16i idx, v16i src) { v16i r; for (int i = 0; i < 16; i++) r[i] = src[idx[i] & 15]; return r; }
KV32_INLINE v16f perm_f(v16i idx, v16f src) { v16f r; for (int i = 0; i < 16; i++) r[i] = src[idx[i] & 15]; return r; }

KV32_INLINE v16f floor_f(v16f x) { v16f r; for (int i = 0; i < 16; i++) r[i] = floorf(x[i]); return r; }
KV32_INLINE v16f ceil_f(v16f x)  { v16f r; for (int i = 0; i < 16; i++) r[i] = ceilf(x[i]); return r; }
KV32_INLINE v16f trunc_f(v16f x) { v16f r; for (int i = 0; i < 16; i++) r[i] = truncf(x[i]); return r; }
KV32_INLINE v16i floor_i_f(v16f x)
{
    v16i r;
    for (int i = 0; i < 16; i++) {
        float f = floorf(x[i]);
        r[i] = (f != f) ? 0 : (f >= 2147483647.0f ? 2147483647 : f <= -2147483648.0f ? (int32_t)0x80000000u : (int32_t)f);
    }
    return r;
}
KV32_INLINE v16i trunc_i_f(v16f x)
{
    v16i r;
    for (int i = 0; i < 16; i++) {
        float f = truncf(x[i]);
        r[i] = (f != f) ? 0 : (f >= 2147483647.0f ? 2147483647 : f <= -2147483648.0f ? (int32_t)0x80000000u : (int32_t)f);
    }
    return r;
}
KV32_INLINE v16f pick16_f(const float *t16, v16i h)
{
    v16f r;
    for (int i = 0; i < 16; i++) r[i] = t16[h[i] & 15];
    return r;
}
KV32_INLINE v16f rcp23_f(v16f x)   { v16f r; for (int i = 0; i < 16; i++) r[i] = 1.0f / x[i]; return r; }
KV32_INLINE v16f rsqrt23_f(v16f x) { v16f r; for (int i = 0; i < 16; i++) r[i] = 1.0f / sqrtf(x[i]); return r; }
KV32_INLINE v16f log2_f(v16f x)    { v16f r; for (int i = 0; i < 16; i++) r[i] = log2f(x[i]); return r; }
KV32_INLINE v16f exp2_f(v16f x)    { v16f r; for (int i = 0; i < 16; i++) r[i] = exp2f(x[i]); return r; }
KV32_INLINE v16f scale_f(v16f x, v16f e) { v16f r; for (int i = 0; i < 16; i++) r[i] = ldexpf(x[i], (int)floorf(e[i])); return r; }
KV32_INLINE v16f minnum_f(v16f a, v16f b)
{
    v16f r;
    for (int i = 0; i < 16; i++) {
        float x = a[i], y = b[i];
        r[i] = x != x ? y : y != y ? x : x < y ? x : y < x ? y : (__builtin_signbit(x) ? x : y);
    }
    return r;
}
KV32_INLINE v16f maxnum_f(v16f a, v16f b)
{
    v16f r;
    for (int i = 0; i < 16; i++) {
        float x = a[i], y = b[i];
        r[i] = x != x ? y : y != y ? x : x > y ? x : y > x ? y : (__builtin_signbit(x) ? y : x);
    }
    return r;
}
KV32_INLINE v16u mulhu_u(v16u a, v16u b)
{
    v16u r;
    for (int i = 0; i < 16; i++) r[i] = (uint32_t)(((uint64_t)a[i] * (uint64_t)b[i]) >> 32);
    return r;
}
KV32_INLINE v16u mask_add_u(v16u src, kmask k, v16u a, v16u b) { return sel_u(k, a + b, src); }

KV32_INLINE v16i gather_i(const int32_t *t, v16i idx) { v16i r; for (int i = 0; i < 16; i++) r[i] = t[idx[i]]; return r; }
KV32_INLINE v16f gather_f16(const f16_t *t, v16i idx) { v16f r; for (int i = 0; i < 16; i++) r[i] = kv32_f16_to_f32_scalar(t[idx[i]]); return r; }
KV32_INLINE void scatter_f16(f16_t *t, v16i idx, v16f v) { for (int i = 0; i < 16; i++) t[idx[i]] = kv32_f32_to_f16_scalar(v[i]); }
KV32_INLINE v16i gather_u8(const uint8_t *t, v16i idx) { v16i r; for (int i = 0; i < 16; i++) r[i] = (int32_t)t[idx[i]]; return r; }
KV32_INLINE void scatter_i32(int32_t *t, v16i idx, v16i v) { for (int i = 0; i < 16; i++) t[idx[i]] = v[i]; }
KV32_INLINE void kv32_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

/* ================================================================ SHARED MVEX COMPOSITES */
KV32_INLINE v16f jmin_f(v16f a, v16f b) { return sel_f(k_nan_f(a, b), a + b, minnum_f(a, b)); }
KV32_INLINE v16f jmax_f(v16f a, v16f b) { return sel_f(k_nan_f(a, b), a + b, maxnum_f(a, b)); }
KV32_INLINE v16f pow_fast_f(v16f base, v16f exp) { return exp2_f(exp * log2_f(base)); }

/* 16-wide 64-bit unsigned arithmetic in pure 32-bit MVEX (0 scalar x86-64 math!) */
KV32_INLINE v16u64 u64_splat(uint64_t val)
{
    static const uint32_t zero_unused __attribute__((unused)) = 0;
    uint32_t lo = (uint32_t)val, hi = (uint32_t)(val >> 32);
    return (v16u64){ bc_u(&lo), bc_u(&hi) };
}
KV32_INLINE v16u64 u64_from_i32(v16i x)
{
    /* Sign-extend int32 -> uint64 across all 16 lanes */
    v16i s = x >> 31;
    return (v16u64){ (v16u)x, (v16u)s };
}
KV32_INLINE v16u64 u64_add(v16u64 a, v16u64 b)
{
    static const uint32_t K1 = 1u;
    v16u lo = a.lo + b.lo;
    kmask c = k_lt_u(lo, a.lo);
    v16u hi = a.hi + b.hi;
    hi = mask_add_u(hi, c, hi, bc_u(&K1));
    return (v16u64){ lo, hi };
}
KV32_INLINE v16u64 u64_xor(v16u64 a, v16u64 b) { return (v16u64){ a.lo ^ b.lo, a.hi ^ b.hi }; }
KV32_INLINE v16u64 u64_mul(v16u64 a, v16u64 b)
{
    v16u lo = a.lo * b.lo;
    v16u hi = mulhu_u(a.lo, b.lo) + (a.lo * b.hi) + (a.hi * b.lo);
    return (v16u64){ lo, hi };
}
KV32_INLINE v16u64 u64_shl(v16u64 a, unsigned k)
{
    if (k == 0) return a;
    if (k < 32) return (v16u64){ a.lo << k, (a.hi << k) | (a.lo >> (32u - k)) };
    if (k == 32) { static const uint32_t Z = 0; return (v16u64){ bc_u(&Z), a.lo }; }
    static const uint32_t Z = 0;
    return (v16u64){ bc_u(&Z), a.lo << (k - 32u) };
}
KV32_INLINE v16u64 u64_shr(v16u64 a, unsigned k)
{
    if (k == 0) return a;
    if (k < 32) return (v16u64){ (a.lo >> k) | (a.hi << (32u - k)), a.hi >> k };
    if (k == 32) { static const uint32_t Z = 0; return (v16u64){ a.hi, bc_u(&Z) }; }
    static const uint32_t Z = 0;
    return (v16u64){ a.hi >> (k - 32u), bc_u(&Z) };
}
KV32_INLINE v16u64 u64_sar16(v16u64 a)
{
    /* Arithmetic right shift by 16 bits (for Mth.getSeed) */
    v16i hi_s = ((v16i)a.hi) >> 16;
    return (v16u64){ (a.lo >> 16) | (a.hi << 16), (v16u)hi_s };
}
KV32_INLINE v16u64 u64_rotl(v16u64 a, unsigned k)
{
    if (k == 0) return a;
    if (k < 32) {
        return (v16u64){ (a.lo << k) | (a.hi >> (32u - k)),
                         (a.hi << k) | (a.lo >> (32u - k)) };
    }
    if (k == 32) return (v16u64){ a.hi, a.lo };
    unsigned r = k - 32u;
    return (v16u64){ (a.hi << r) | (a.lo >> (32u - r)),
                     (a.lo << r) | (a.hi >> (32u - r)) };
}

/* ================================================================ 16-WIDE XOROSHIRO128++ (MC 26.3) */
typedef struct {
    v16u64 s0;
    v16u64 s1;
} xoro16_t;

/* Exact 16-lane port of net.minecraft.util.Mth.getSeed(x, y, z):
 *   long l = (long)(x * 3129871) ^ ((long)z * 116129781L) ^ (long)y;
 *   l = l * l * 42317861L + l * 11L;
 *   return l >> 16; */
KV32_INLINE v16u64 mc_getseed16(v16i x, v16i y, v16i z)
{
    static const int32_t KX = 3129871;
    v16u64 lx = u64_from_i32((v16i)((v16u)x * (v16u)bc_i(&KX))); /* 32-bit int wrap before widening! */
    v16u64 lz = u64_mul(u64_from_i32(z), u64_splat(116129781ULL));
    v16u64 ly = u64_from_i32(y);
    v16u64 l  = u64_xor(u64_xor(lx, lz), ly);
    v16u64 l2 = u64_mul(l, l);
    v16u64 t1 = u64_mul(l2, u64_splat(42317861ULL));
    v16u64 t2 = u64_mul(l, u64_splat(11ULL));
    return u64_sar16(u64_add(t1, t2));
}

/* Exact 16-lane XoroshiroPositionalRandomFactory.at(x, y, z) */
KV32_INLINE xoro16_t xoro16_at(v16i x, v16i y, v16i z, uint64_t seed_lo, uint64_t seed_hi)
{
    static const uint32_t Z = 0;
    v16u64 s0 = u64_xor(mc_getseed16(x, y, z), u64_splat(seed_lo));
    v16u64 s1 = u64_splat(seed_hi);
    /* If (s0 | s1) == 0, Java substitutes golden-ratio defaults */
    v16u any = s0.lo | s0.hi | s1.lo | s1.hi;
    kmask is_zero = k_eq_i((v16i)any, (v16i)bc_u(&Z));
    if (k_any(is_zero)) {
        v16u64 d0 = u64_splat(0x9E3779B97F4A7C15ULL); /* -7046029254386353131L */
        v16u64 d1 = u64_splat(0x6A09E667F3BCC909ULL); /*  7640891576956012809L */
        s0.lo = sel_u(is_zero, d0.lo, s0.lo);
        s0.hi = sel_u(is_zero, d0.hi, s0.hi);
        s1.lo = sel_u(is_zero, d1.lo, s1.lo);
        s1.hi = sel_u(is_zero, d1.hi, s1.hi);
    }
    return (xoro16_t){ s0, s1 };
}

/* Exact 16-lane Xoroshiro128++ nextLong() */
KV32_INLINE v16u64 xoro16_next(xoro16_t *st)
{
    v16u64 s0 = st->s0;
    v16u64 s1 = st->s1;
    v16u64 res = u64_add(u64_rotl(u64_add(s0, s1), 17u), s0);
    s1 = u64_xor(s1, s0);
    st->s0 = u64_xor(u64_xor(u64_rotl(s0, 49u), s1), u64_shl(s1, 21u));
    st->s1 = u64_rotl(s1, 28u);
    return res;
}

/* Exact 16-lane XoroshiroRandomSource.nextFloat(): (nextLong() >>> 40) * 2^-24 */
KV32_INLINE v16f xoro16_next_float(xoro16_t *st)
{
    static const float K_2M24 = 0x1p-24f;
    v16u64 r = xoro16_next(st);
    v16i top24 = (v16i)(r.hi >> 8); /* bits 63..40 = hi >> 8, always non-negative (< 2^24) */
    return __builtin_convertvector(top24, v16f) * bc_f(&K_2M24);
}

/* ================================================================ PURE-INT IEEE-754 DOUBLE BITS -> FP32 / DEKKER PAIR */
/* Converts raw 64-bit IEEE-754 binary64 bit patterns into FP32 or 48-bit Dekker FP32 pairs (hi, lo)
 * using 100% pure integer bit-level arithmetic: ZERO FP64 (*pd), ZERO x87, ZERO scalar floats. */
typedef uint64_t __attribute__((may_alias)) kv32_u64a;
typedef struct { v16f hi; v16f lo; } v16f2;

KV32_INLINE uint32_t kv32_d64_to_f32_bits(uint64_t b)
{
    const uint32_t sign = (uint32_t)((b >> 32) & 0x80000000u);
    const int32_t exp = (int32_t)((b >> 52) & 0x7FFu);
    const uint64_t frac = b & 0x000FFFFFFFFFFFFFULL;
    if (exp == 0) return sign;
    if (exp == 0x7FF) return sign | 0x7F800000u | (frac ? 0x00400000u : 0u);
    int32_t e32 = exp - 1023 + 127;
    if (e32 >= 255) return sign | 0x7F800000u;
    if (e32 <= 0) {
        if (e32 < -24) return sign;
        const uint64_t sig = (1ULL << 52) | frac;
        const uint32_t sh = (uint32_t)(30 - e32);
        const uint64_t half = 1ULL << (sh - 1u);
        const uint64_t rem = sig & ((1ULL << sh) - 1ULL);
        uint32_t q = (uint32_t)(sig >> sh);
        if (rem > half || (rem == half && (q & 1u))) q++;
        return sign | q;
    }
    uint32_t q = (uint32_t)(frac >> 29);
    const uint64_t rem = frac & 0x1FFFFFFFULL;
    if (rem > 0x10000000ULL || (rem == 0x10000000ULL && (q & 1u))) {
        q++;
        if (q == 0x00800000u) {
            q = 0;
            e32++;
            if (e32 >= 255) return sign | 0x7F800000u;
        }
    }
    return sign | ((uint32_t)e32 << 23) | q;
}

KV32_INLINE void kv32_d64_to_f32_pair(uint64_t b, uint32_t *hi_out, uint32_t *lo_out)
{
    const uint32_t hi = kv32_d64_to_f32_bits(b);
    *hi_out = hi;
    const uint32_t sign = (uint32_t)((b >> 32) & 0x80000000u);
    const int32_t exp = (int32_t)((b >> 52) & 0x7FFu);
    const uint64_t frac = b & 0x000FFFFFFFFFFFFFULL;
    const int32_t e32 = exp - 1023 + 127;
    if (exp == 0 || exp == 0x7FF || e32 <= 0 || e32 >= 255) {
        *lo_out = 0;
        return;
    }
    const uint64_t sig = (1ULL << 52) | frac;
    const uint64_t q24 = sig >> 29;
    const uint64_t rem = sig & 0x1FFFFFFFULL;
    const int round_up = (rem > 0x10000000ULL) || (rem == 0x10000000ULL && (q24 & 1ULL));
    const uint64_t res_mag = round_up ? ((1ULL << 29) - rem) : rem;
    if (res_mag == 0) {
        *lo_out = 0;
        return;
    }
    const uint32_t r_sign = sign ^ (round_up ? 0x80000000u : 0u);
    const int32_t msb = 63 - __builtin_clzll(res_mag);
    int32_t e_lo = (exp - 1023 - 52) + msb + 127;
    if (e_lo <= 0) { *lo_out = 0; return; }
    if (e_lo >= 255) { *lo_out = r_sign | 0x7F800000u; return; }
    uint32_t m_lo;
    if (msb <= 23) {
        m_lo = (uint32_t)(res_mag << (23 - msb)) & 0x007FFFFFu;
    } else {
        const uint32_t sh = (uint32_t)(msb - 23);
        const uint64_t half = 1ULL << (sh - 1u);
        const uint64_t rrem = res_mag & ((1ULL << sh) - 1ULL);
        uint32_t mq = (uint32_t)(res_mag >> sh);
        if (rrem > half || (rrem == half && (mq & 1u))) mq++;
        if (mq == 0x01000000u) {
            mq >>= 1;
            e_lo++;
            if (e_lo >= 255) { *lo_out = r_sign | 0x7F800000u; return; }
        }
        m_lo = mq & 0x007FFFFFu;
    }
    *lo_out = r_sign | ((uint32_t)e_lo << 23) | m_lo;
}

KV32_INLINE v16f kv32_bc_d64_f32(const double *p)
{
    uint32_t hb = kv32_d64_to_f32_bits(*(const kv32_u64a *)p);
    return (v16f)bc_u(&hb);
}

KV32_INLINE v16f2 kv32_bc_d64_pair(const double *p)
{
    uint32_t hb, lb;
    kv32_d64_to_f32_pair(*(const kv32_u64a *)p, &hb, &lb);
    return (v16f2){ (v16f)bc_u(&hb), (v16f)bc_u(&lb) };
}

/* 16-lane Dekker FP32-pair arithmetic (48-bit precision in pure 16-lane FP32 MVEX, 0 FP64) */
KV32_INLINE v16f2 df_quick_two_sum(v16f a, v16f b)
{
    const v16f s = a + b;
    const v16f e = b - (s - a);
    return (v16f2){ s, e };
}

KV32_INLINE v16f2 df_two_sum(v16f a, v16f b)
{
    const v16f s = a + b;
    const v16f bb = s - a;
    const v16f e = (a - (s - bb)) + (b - bb);
    return (v16f2){ s, e };
}

KV32_INLINE v16f2 df_add(v16f2 a, v16f2 b)
{
    const v16f2 t = df_two_sum(a.hi, b.hi);
    return df_quick_two_sum(t.hi, t.lo + a.lo + b.lo);
}

KV32_INLINE v16f2 df_add_f(v16f2 a, v16f b)
{
    const v16f2 t = df_two_sum(a.hi, b);
    return df_quick_two_sum(t.hi, t.lo + a.lo);
}

KV32_INLINE v16f2 df_mul(v16f2 a, v16f2 b)
{
    const v16f p = a.hi * b.hi;
    const v16f e = fmadd_hw_f(a.hi, b.hi, -p);
    const v16f lo = fmadd_hw_f(a.hi, b.lo, fmadd_hw_f(a.lo, b.hi, e));
    return df_quick_two_sum(p, lo);
}

KV32_INLINE v16f2 df_mul_f(v16f a, v16f2 b)
{
    const v16f p = a * b.hi;
    const v16f e = fmadd_hw_f(a, b.hi, -p);
    const v16f lo = fmadd_hw_f(a, b.lo, e);
    return df_quick_two_sum(p, lo);
}

#endif /* KNCV32_H */

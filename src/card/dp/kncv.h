/* kncv.h: the vector layer every density-program kernel is written on. One kernel source, two
 * builds: for the card (Intel-Phi-LLVM clang, -march=knc) and for the host (clang, not gcc: gcc lacks
 * the elementwise builtins and refuses 64-byte vectors in calls without AVX-512; the host is where the
 * gates against the game run). A kernel that uses only what is listed here compiles for both and
 * computes the same bits on both.
 *
 * 1. PLAIN OPERATORS. On v16f, v16i, v8d (and logic on v8q) write C's own vector operators. These
 *    forms reach the card's vector unit (proven on the card, logs/gate/20261115-053530-*):
 *      v16f:  a + b, a - b, a * b, -a, __builtin_elementwise_fma(a, b, c) ONLY where the game calls
 *             Math.fma, __builtin_elementwise_abs(a), (v16i)a and (v16f)i bitcasts,
 *             __builtin_convertvector(i, v16f), __builtin_convertvector(a, v16i) (truncates)
 *      v16i:  + - * & | ^ ~, << and >> by a vector or a constant, __builtin_elementwise_min/max
 *             (signed; on v16u unsigned)
 *      v8d:   a + b, a - b, a * b, fma as above        v8q: & | ^
 *    NEVER write these in a kernel; on the card they fall to the x87 stack or to scalar code (slow,
 *    and for floats wrong in the last bit): a / b, sqrt, floor, trunc, any compare operator
 *    (a < b), the vector ternary, a float scalar variable of any kind (even a loop-invariant one),
 *    64-bit integer add, multiply or shift, float64 compares. Use section 2, or leave the operation
 *    out and say so.
 *
 * 2. HELPERS below, two bodies each: masks (compare, combine, select), broadcasts from memory,
 *    gathers, float minimum and maximum with stated NaN and zero behaviour. The card bodies name
 *    the instruction; the host bodies are plain C. Masks are opaque: a kmask is 16 bits on the card
 *    and a vector of 0 / -1 lanes on the host; only the k_ and sel_ helpers may touch one.
 *
 * 3. Java semantics to remember: float arithmetic is strict IEEE with no fused multiply-add
 *    (compile with -ffp-contract=off); a comparison with a NaN is false; Math.min and Math.max
 *    return NaN when either operand is NaN and order -0 below +0; (int) of a float truncates,
 *    gives 0 for NaN and saturates out of range.
 *
 * Build macro: KNCV_CARD when compiling for the card (the build script passes it); nothing for the
 * host. Vectors are 64 bytes and 64-byte aligned: every buffer a kernel loads from or stores to
 * whole registers must be 64-byte aligned and padded to a multiple of 16 floats. */
#ifndef KNCV_H
#define KNCV_H
#include <stdint.h>

typedef float v16f __attribute__((vector_size(64), aligned(64)));
typedef int32_t v16i __attribute__((vector_size(64), aligned(64)));
typedef uint32_t v16u __attribute__((vector_size(64), aligned(64)));
typedef double v8d __attribute__((vector_size(64), aligned(64)));
typedef long long v8q __attribute__((vector_size(64), aligned(64)));

#define KV_INLINE static inline __attribute__((always_inline, unused))

#ifdef KNCV_CARD
/* ---------------------------------------------------------------- the card: instructions by name */
typedef uint16_t kmask;
#define KV_UF ((v16f)__builtin_ia32_undef512())
#define KV_UI ((v16i)__builtin_ia32_undef512())
/* vcmpps predicates: 0 equal, 1 less than, 2 less or equal, 3 unordered; all false on a NaN except 3 */
KV_INLINE kmask k_lt_f(v16f a, v16f b) { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 1, 0); }
KV_INLINE kmask k_le_f(v16f a, v16f b) { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 2, 0); }
KV_INLINE kmask k_eq_f(v16f a, v16f b) { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 0, 0); }
KV_INLINE kmask k_nan_f(v16f a, v16f b) { return __builtin_ia32_knc_vcmpps_kzzi(0xFFFF, a, b, 3, 0); } /* either is NaN */
KV_INLINE kmask k_lt_i(v16i a, v16i b) { return __builtin_ia32_knc_vpcmpltd_kzz(0xFFFF, a, b, 0); }
KV_INLINE kmask k_eq_i(v16i a, v16i b) { return __builtin_ia32_knc_vpcmpeqd_kzz(0xFFFF, a, b, 0); }
KV_INLINE kmask k_and(kmask a, kmask b) { return a & b; }
KV_INLINE kmask k_or(kmask a, kmask b) { return a | b; }
KV_INLINE kmask k_not(kmask a) { return (kmask)~a; }
KV_INLINE int k_any(kmask a) { return a != 0; }
/* m ? a : b, lane by lane (vblendmps takes the second source where the mask is set) */
KV_INLINE v16f sel_f(kmask m, v16f a, v16f b) { return __builtin_ia32_knc_vblendmps_zzz(m, b, a, 0); }
KV_INLINE v16i sel_i(kmask m, v16i a, v16i b) { return __builtin_ia32_knc_vpblendmd_zzz(m, b, a, 0); }
/* a float or an int from memory into all sixteen lanes; a float must never be held as a scalar */
KV_INLINE v16f bc_f(const float *p) { return __builtin_ia32_knc_vbroadcastss_zm(KV_UF, 0xFFFF, p, 0); }
KV_INLINE v16i bc_i(const int32_t *p) { return __builtin_ia32_knc_vpbroadcastd_zm(KV_UI, 0xFFFF, p, 0); }
/* src/card/mcgather.S: out[i] = table[idx[i]]; 4-byte entries, so it serves float tables too */
void mc_gather16(int32_t *out, const int32_t *table, const int32_t *idx);
KV_INLINE v16i gather_i(const int32_t *table, v16i idx) { v16i in = idx, out; mc_gather16((int32_t *)&out, table, (const int32_t *)&in); return out; }
/* IEEE minimumNumber and maximumNumber (vgminps, vgmaxps): one NaN gives the other operand, -0 is below +0 */
KV_INLINE v16f minnum_f(v16f a, v16f b) { return __builtin_ia32_knc_vgminps_zzz(KV_UF, 0xFFFF, a, b, 0); }
KV_INLINE v16f maxnum_f(v16f a, v16f b) { return __builtin_ia32_knc_vgmaxps_zzz(KV_UF, 0xFFFF, a, b, 0); }
#else
/* ---------------------------------------------------------------- the host: plain C, the same results */
typedef v16i kmask;
KV_INLINE kmask k_lt_f(v16f a, v16f b) { return (v16i)(a < b); }
KV_INLINE kmask k_le_f(v16f a, v16f b) { return (v16i)(a <= b); }
KV_INLINE kmask k_eq_f(v16f a, v16f b) { return (v16i)(a == b); }
KV_INLINE kmask k_nan_f(v16f a, v16f b) { return (v16i)(a != a) | (v16i)(b != b); }
KV_INLINE kmask k_lt_i(v16i a, v16i b) { return (v16i)(a < b); }
KV_INLINE kmask k_eq_i(v16i a, v16i b) { return (v16i)(a == b); }
KV_INLINE kmask k_and(kmask a, kmask b) { return a & b; }
KV_INLINE kmask k_or(kmask a, kmask b) { return a | b; }
KV_INLINE kmask k_not(kmask a) { return ~a; }
KV_INLINE int k_any(kmask a) { int r = 0; for (int i = 0; i < 16; i++) r |= a[i]; return r != 0; }
KV_INLINE v16f sel_f(kmask m, v16f a, v16f b) { return (v16f)(((v16i)a & m) | ((v16i)b & ~m)); }
KV_INLINE v16i sel_i(kmask m, v16i a, v16i b) { return (a & m) | (b & ~m); }
KV_INLINE v16f bc_f(const float *p) { v16f r; for (int i = 0; i < 16; i++) r[i] = *p; return r; }
KV_INLINE v16i bc_i(const int32_t *p) { v16i r; for (int i = 0; i < 16; i++) r[i] = *p; return r; }
KV_INLINE v16i gather_i(const int32_t *table, v16i idx) { v16i r; for (int i = 0; i < 16; i++) r[i] = table[idx[i]]; return r; }
KV_INLINE v16f minnum_f(v16f a, v16f b)
{
    v16f r;
    for (int i = 0; i < 16; i++) {
        float x = a[i], y = b[i];
        r[i] = x != x ? y : y != y ? x : x < y ? x : y < x ? y : (__builtin_signbit(x) ? x : y);
    }
    return r;
}
KV_INLINE v16f maxnum_f(v16f a, v16f b)
{
    v16f r;
    for (int i = 0; i < 16; i++) {
        float x = a[i], y = b[i];
        r[i] = x != x ? y : y != y ? x : x > y ? x : y > x ? y : (__builtin_signbit(x) ? y : x);
    }
    return r;
}
#endif

/* ---------------------------------------------------------------- built on the helpers, one body */
KV_INLINE v16f gather_f(const float *table, v16i idx) { return (v16f)gather_i((const int32_t *)table, idx); }
/* Java's Math.min and Math.max: NaN when either operand is NaN, -0 below +0 */
KV_INLINE v16f jmin_f(v16f a, v16f b) { return sel_f(k_nan_f(a, b), a + b, minnum_f(a, b)); }
KV_INLINE v16f jmax_f(v16f a, v16f b) { return sel_f(k_nan_f(a, b), a + b, maxnum_f(a, b)); }
#endif

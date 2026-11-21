/* noise_knc.h: the helpers the noise kernels need and kncv.h does not have: float64 vector compares
 * and selects, float64 <-> int32 and float64 <-> float32 conversions, the floor of a float64, joining
 * and splitting the two halves of a 16 lane register, a 16 entry table lookup. Two bodies each, like
 * kncv.h: the card bodies name the KNC instruction (builtins of the Intel-Phi-LLVM clang, prototypes in
 * clang/include/clang/Basic/BuiltinsX86KNC.td), the host bodies are plain C with the same results on the
 * inputs the noise kernels give them.
 *
 * STATUS OF THE CARD BODIES: written from the builtin prototypes and the KNC manual, compiled to
 * assembly, NEVER RUN on the card by this front (rule 3). Every card body below needs one run on the
 * card by the coordinator, against its host body, before anything built on it is believed. What each
 * one assumes is stated at the function.
 *
 * A float64 vector holds 8 lanes (v8d). A conversion between a float64 vector and a 16 lane register
 * only fills or reads the LOW 8 lanes (the other 8 are zero on the host, unspecified or merged on the
 * card); nd_join_* puts two such halves into one 16 lane register and nd_hi_* brings the high half
 * of a 16 lane register down. A float64 mask is dmask: 8 meaningful bits on the card, a vector of
 * 0 / -1 64-bit lanes on the host. */
#ifndef NOISE_KNC_H
#define NOISE_KNC_H
#include "kncv.h"

#ifdef KNCV_CARD
typedef uint16_t dmask;
#define ND_UD ((v8d)__builtin_ia32_undef512())
/* index vectors for vpermd: result lane i takes source lane idx[i] (low 4 bits) */
static const int32_t ND_JOIN[16] __attribute__((aligned(64), unused)) = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7 };
static const int32_t ND_SWAP[16] __attribute__((aligned(64), unused)) = { 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7 };

/* a double from memory into all eight lanes (vbroadcastsd); a double must never be held as a scalar */
KV_INLINE v8d nd_bc(const double *p) { return __builtin_ia32_knc_vbroadcastsd_zm(ND_UD, 0xFF, p, 0); }
/* vcmppd predicates as for vcmpps: 1 less than, 2 less or equal; false when either operand is NaN */
KV_INLINE dmask nd_lt(v8d a, v8d b) { return __builtin_ia32_knc_vcmppd_kzzi(0xFF, a, b, 1, 0); }
KV_INLINE dmask nd_le(v8d a, v8d b) { return __builtin_ia32_knc_vcmppd_kzzi(0xFF, a, b, 2, 0); }
KV_INLINE dmask nd_and(dmask a, dmask b) { return (dmask)(a & b); }
/* m ? a : b per lane (vblendmpd takes the second source where the mask bit is set, as vblendmps in kncv.h) */
KV_INLINE v8d nd_sel(dmask m, v8d a, v8d b) { return __builtin_ia32_knc_vblendmpd_zzz(m, b, a, 0); }
/* floor of the 8 doubles as int32 in lanes 0..7 (vcvtfxpntpd2dq, rounding immediate 1 = down); exact below 2^31 in magnitude,
 * NaN and out of range give the instruction's own result (0x80000000), not Java's (0 and saturation): callers keep inputs in range */
KV_INLINE v16i nd_floor_i(v8d x) { return __builtin_ia32_knc_vcvtfxpntpd2dq_zzi(KV_UI, 0x00FF, x, 1, 0); }
/* lanes 0..7 of an int32 register as doubles (vcvtdq2pd), exact */
KV_INLINE v8d nd_cvt_i(v16i i) { return __builtin_ia32_knc_vcvtdq2pd_zz(ND_UD, 0xFF, i, 0); }
/* 8 doubles to float32 in lanes 0..7 (vcvtpd2ps): ASSUMES the instruction rounds to nearest even under the default MXCSR, as Java's d2f does */
KV_INLINE v16f nd_to_f(v8d x) { return __builtin_ia32_knc_vcvtpd2ps_zz(KV_UF, 0x00FF, x, 0); }
/* lanes 0..7 of a float32 register as doubles (vcvtps2pd), exact */
KV_INLINE v8d nd_from_f(v16f f) { return __builtin_ia32_knc_vcvtps2pd_zz(ND_UD, 0xFF, f, 0); }
/* lanes 0..7 of lo, then lanes 0..7 of hi as lanes 8..15 (one vpermd under the mask 0xFF00) */
KV_INLINE v16i nd_join_i(v16i lo, v16i hi) { return __builtin_ia32_knc_vpermd_zzz(lo, 0xFF00, *(const v16i *)ND_JOIN, hi); }
KV_INLINE v16f nd_join_f(v16f lo, v16f hi) { return (v16f)nd_join_i((v16i)lo, (v16i)hi); }
/* lanes 8..15 moved down to lanes 0..7 (the other lanes hold the old low half) */
KV_INLINE v16i nd_hi_i(v16i x) { return __builtin_ia32_knc_vpermd_zzz(KV_UI, 0xFFFF, *(const v16i *)ND_SWAP, x); }
KV_INLINE v16f nd_hi_f(v16f x) { return (v16f)nd_hi_i((v16i)x); }
/* table[h] for h in 0..15 from a 16 float table in memory (vpermd with a memory source, as mcperlin.c does) */
KV_INLINE v16f nd_pick(const float *table, v16i h) { return (v16f)__builtin_ia32_knc_vpermd_zzm((v16i){ 0 }, 0xFFFF, h, table, 0); }
/* Math.fma on doubles, only where the algorithm needs the single rounding (proven on the card as d_fma) */
KV_INLINE v8d nd_fma(v8d a, v8d b, v8d c) { return __builtin_elementwise_fma(a, b, c); }
#else
typedef v8q dmask;

KV_INLINE v8d nd_bc(const double *p) { v8d r; for (int i = 0; i < 8; i++) r[i] = *p; return r; }
KV_INLINE dmask nd_lt(v8d a, v8d b) { dmask r; for (int i = 0; i < 8; i++) r[i] = a[i] < b[i] ? -1 : 0; return r; }
KV_INLINE dmask nd_le(v8d a, v8d b) { dmask r; for (int i = 0; i < 8; i++) r[i] = a[i] <= b[i] ? -1 : 0; return r; }
KV_INLINE dmask nd_and(dmask a, dmask b) { return a & b; }
KV_INLINE v8d nd_sel(dmask m, v8d a, v8d b) { return (v8d)(((v8q)a & m) | ((v8q)b & ~m)); }
/* Math.floor then d2i: NaN is 0, out of range saturates; lanes 8..15 are 0 */
KV_INLINE v16i nd_floor_i(v8d x)
{
    v16i r = { 0 };
    for (int i = 0; i < 8; i++) {
        double d = x[i];
        if (d != d) { r[i] = 0; continue; }
        d = __builtin_floor(d);
        r[i] = d >= 2147483647.0 ? 2147483647 : d <= -2147483648.0 ? (int32_t)0x80000000u : (int32_t)d;
    }
    return r;
}
KV_INLINE v8d nd_cvt_i(v16i i) { v8d r; for (int l = 0; l < 8; l++) r[l] = (double)i[l]; return r; }
KV_INLINE v16f nd_to_f(v8d x) { v16f r = { 0 }; for (int i = 0; i < 8; i++) r[i] = (float)x[i]; return r; }
KV_INLINE v8d nd_from_f(v16f f) { v8d r; for (int i = 0; i < 8; i++) r[i] = (double)f[i]; return r; }
KV_INLINE v16i nd_join_i(v16i lo, v16i hi) { v16i r; for (int i = 0; i < 8; i++) { r[i] = lo[i]; r[i + 8] = hi[i]; } return r; }
KV_INLINE v16f nd_join_f(v16f lo, v16f hi) { v16f r; for (int i = 0; i < 8; i++) { r[i] = lo[i]; r[i + 8] = hi[i]; } return r; }
KV_INLINE v16i nd_hi_i(v16i x) { v16i r; for (int i = 0; i < 16; i++) r[i] = x[(i + 8) & 15]; return r; }
KV_INLINE v16f nd_hi_f(v16f x) { v16f r; for (int i = 0; i < 16; i++) r[i] = x[(i + 8) & 15]; return r; }
KV_INLINE v16f nd_pick(const float *table, v16i h) { v16f r; for (int i = 0; i < 16; i++) r[i] = table[h[i] & 15]; return r; }
KV_INLINE v8d nd_fma(v8d a, v8d b, v8d c) { v8d r; for (int i = 0; i < 8; i++) r[i] = __builtin_fma(a[i], b[i], c[i]); return r; }
#endif
#endif

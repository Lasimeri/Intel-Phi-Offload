/* arith_knc.h: the two operations the Knights Corner vector unit does not have, correctly rounded
 * float32 division and square root, built from the card's reciprocal and reciprocal square root
 * ESTIMATES (vrcp23ps, vrsqrt23ps, error below 1 ulp) and fused multiply-add. One body for the host
 * and the card; only the two estimate helpers have two bodies:
 *
 *   card:  the instruction, __builtin_ia32_knc_vrcp23ps_zz / vrsqrt23ps_zz (passthru, 0xFFFF, src, 0)
 *   host:  the correctly rounded value, moved by up to 2 ulp in either direction by arith_est_mode
 *          (0 exact, 1 +2, 2 -2, 3 random in -2..2, 4 random +-2, 5 +1, 6 -1), a host-only global of
 *          arith.c. The gates run every mode: the correction below must hold for any estimate within
 *          that error, not only for the one the hardware happens to give.
 *
 * Java's float division is IEEE binary32 division, and Mth.sqrt is (float) Math.sqrt((double) x),
 * which equals the correctly rounded float square root (double rounding is innocuous from 53 to 24
 * bits). So both are bit-exact targets, and denormals, infinities, zeros and NaN included.
 *
 * DIVISION a / b, lane by lane.
 *   1. Split |a| = ma * 2^ea and |b| = mb * 2^eb with ma, mb in [1, 2) (a denormal is first scaled by
 *      2^24, exact). Work on the mantissas, where nothing can overflow, underflow or lose a residual.
 *   2. y0 = estimate of 1/mb; one Newton step y1 = y0 + y0 (1 - mb y0); q0 = ma y1;
 *      q1 = q0 + (ma - q0 mb) y1, with every residual a fused multiply-add.
 *   3. Correction by sign tests, which are exact where it matters: r = ma - q1 mb (one fma). q1 is
 *      moved one ulp up when r > mb * (ulp(q1) / 2), one ulp down when r < -mb * (ulp(pred q1) / 2),
 *      else kept. A quotient of two 24-bit numbers is never exactly half way between two floats, so no
 *      tie rule is needed. r is exact whenever |r| < 2^-22 (24 significant bits), and where it is not
 *      it is far larger than the tested bound, so the sign test cannot flip.
 *   4. The result q * 2^(ea - eb) is assembled in the integer domain. A result below the normal range
 *      (rare, taken under k_any) is rounded ONCE at the denormal step 2^-149: k0 = round(q 2^s) is
 *      corrected by the exact residual rho = ma 2^s - k0 mb against mb / 2 (ties to even), s = ea - eb
 *      + 149; s = -1 and s < -1 are the compare ma > mb and zero.
 *   5. Zeros, infinities and NaN are decided on the bits.
 *
 * SQUARE ROOT. x = m' 2^(2h), m' in [1, 4); g = m' y0, h0 = y0 / 2 from the rsqrt estimate y0, one
 * coupled Newton step, then c = g1 + (m' - g1^2) h1, and the same sign-test correction with
 * r = m' - c^2 against c * ulp(c) (up) and -c * ulp(pred c) (down). The result is never denormal or
 * overflowing, so the exponent h is added in the integer domain.
 *
 * Constants are read from memory by broadcast (kncv.h: never a scalar float in a kernel). */
#ifndef ARITH_KNC_H
#define ARITH_KNC_H
#include "kncv.h"

#define KI(name, val) static const int32_t name __attribute__((unused)) = (int32_t)(val)
#define KF(name, val) static const float name __attribute__((unused)) = (val)
KI(KI_ZERO, 0);
KI(KI_ONEI, 1);
KI(KI_SIGN, 0x80000000u);
KI(KI_ABS, 0x7FFFFFFF);
KI(KI_INF, 0x7F800000);
KI(KI_EXP, 0x7F800000);
KI(KI_MAN, 0x007FFFFF);
KI(KI_ONEBITS, 0x3F800000);
KI(KI_QUIET, 0x00400000);
KI(KI_DEFNAN, 0xFFC00000u);
KI(KI_MINNORM, 0x00800000);
KI(KI_1SH, 0x00800000);          /* 1 << 23 */
KI(KI_23SH, 23 << 23);
KI(KI_24SH, 24 << 23);
KI(KI_127, 127);
KI(KI_149, 149);
KI(KI_24, 24);
KI(KI_23, 23);
KI(KI_254, 254);
KI(KI_M1, -1);
KF(KF_ZERO, 0.0f);
KF(KF_ONE, 1.0f);
KF(KF_HALF, 0.5f);
KF(KF_2P24, 16777216.0f);
KF(KF_2P23, 8388608.0f);

#ifdef KNCV_CARD
/* ---------------------------------------------------------------- the card: the estimate instructions */
KV_INLINE v16f est_rcp(v16f x) { return __builtin_ia32_knc_vrcp23ps_zz(KV_UF, 0xFFFF, x, 0); }
KV_INLINE v16f est_rsqrt(v16f x) { return __builtin_ia32_knc_vrsqrt23ps_zz(KV_UF, 0xFFFF, x, 0); }
#else
/* ---------------------------------------------------------------- the host: exact value, then moved */
#include <math.h>
#include <string.h>
extern int arith_est_mode;
extern uint32_t arith_est_seed;
static inline int32_t est_delta(uint32_t xbits)
{
    uint32_t h = (xbits * 2654435761u) ^ arith_est_seed;
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    switch (arith_est_mode) {
    case 1: return 2;
    case 2: return -2;
    case 3: return (int32_t)((h >> 8) % 5u) - 2;
    case 4: return (h >> 8) & 1u ? 2 : -2;
    case 5: return 1;
    case 6: return -1;
    default: return 0;
    }
}
static inline float est_move(float y, uint32_t xbits)
{
    uint32_t b;
    memcpy(&b, &y, 4);
    b = (uint32_t)((int32_t)b + est_delta(xbits));
    memcpy(&y, &b, 4);
    return y;
}
KV_INLINE v16f est_rcp(v16f x)
{
    v16f r;
    for (int i = 0; i < 16; i++) {
        uint32_t b;
        float xi = x[i];
        memcpy(&b, &xi, 4);
        r[i] = est_move((float)(1.0 / (double)xi), b);
    }
    return r;
}
KV_INLINE v16f est_rsqrt(v16f x)
{
    v16f r;
    for (int i = 0; i < 16; i++) {
        uint32_t b;
        float xi = x[i];
        memcpy(&b, &xi, 4);
        r[i] = est_move((float)(1.0 / sqrt((double)xi)), b);
    }
    return r;
}
#endif

#define FMA(a, b, c) __builtin_elementwise_fma((a), (b), (c))

/* |x| bits -> exponent e and mantissa m in [1, 2) with |x| = m 2^e; a denormal is scaled by 2^24 first */
KV_INLINE void arith_split(v16i absbits, v16i *e, v16f *m)
{
    kmask sub = k_lt_i(absbits, bc_i(&KI_MINNORM));
    v16i scaled = (v16i)((v16f)absbits * bc_f(&KF_2P24));
    v16i bn = sel_i(sub, scaled, absbits);
    *e = (bn >> 23) - bc_i(&KI_127) - sel_i(sub, bc_i(&KI_24), bc_i(&KI_ZERO));
    *m = (v16f)((bn & bc_i(&KI_MAN)) | bc_i(&KI_ONEBITS));
}

/* a / b, correctly rounded, IEEE binary32 */
KV_INLINE v16f arith_div(v16f a, v16f b)
{
    const v16i ia = (v16i)a, ib = (v16i)b;
    const v16i zero = bc_i(&KI_ZERO), inf = bc_i(&KI_INF), onei = bc_i(&KI_ONEI);
    const v16i sgn = (ia ^ ib) & bc_i(&KI_SIGN);
    const v16i aa = ia & bc_i(&KI_ABS), ab = ib & bc_i(&KI_ABS);
    const kmask a_nan = k_lt_i(inf, aa), b_nan = k_lt_i(inf, ab);
    const kmask a_inf = k_eq_i(aa, inf), b_inf = k_eq_i(ab, inf);
    const kmask a_zero = k_eq_i(aa, zero), b_zero = k_eq_i(ab, zero);
    const kmask special = k_or(k_or(k_or(a_nan, b_nan), k_or(a_inf, b_inf)), k_or(a_zero, b_zero));

    v16i ea, eb;
    v16f ma, mb;
    arith_split(aa, &ea, &ma);
    arith_split(ab, &eb, &mb);
    const v16i E = ea - eb;

    /* q = RN(ma / mb), in (0.5, 2) */
    const v16f one = bc_f(&KF_ONE);
    v16f y0 = est_rcp(mb);
    v16f ne = FMA(-mb, y0, one);
    v16f y1 = FMA(y0, ne, y0);
    v16f q0 = ma * y1;
    v16f r0 = FMA(-q0, mb, ma);
    v16f q1 = FMA(r0, y1, q0);
    v16f r = FMA(-q1, mb, ma);
    v16i iq = (v16i)q1;
    v16f hu = (v16f)((iq & bc_i(&KI_EXP)) - bc_i(&KI_24SH));              /* ulp(q1) / 2 */
    v16f hp = (v16f)(((iq - onei) & bc_i(&KI_EXP)) - bc_i(&KI_24SH));     /* ulp(pred q1) / 2 */
    kmask up = k_lt_f(mb * hu, r);
    kmask down = k_lt_f(r, -(mb * hp));
    iq = sel_i(up, iq + onei, sel_i(down, iq - onei, iq));

    /* the normal result: q (as [1, 2) times a power of two) assembled in the integer domain */
    kmask qlt1 = k_lt_i(iq, bc_i(&KI_ONEBITS));
    v16i iqn = sel_i(qlt1, iq + bc_i(&KI_1SH), iq);
    v16i Ep = sel_i(qlt1, E - onei, E);
    v16i expo = (iqn >> 23) + Ep;
    v16i res = (iqn & bc_i(&KI_MAN)) | (expo << 23);
    res = sel_i(k_lt_i(bc_i(&KI_254), expo), inf, res);

    /* below the normal range: one rounding at 2^-149 */
    kmask below = k_and(k_lt_i(expo, onei), k_not(special));
    if (k_any(below)) {
        v16i s = E + bc_i(&KI_149);
        v16i sc = __builtin_elementwise_min(__builtin_elementwise_max(s, zero), bc_i(&KI_23));
        v16f pw = (v16f)((sc + bc_i(&KI_127)) << 23);
        v16f w = (v16f)iq * pw;
        v16f mg = bc_f(&KF_2P23);
        v16f k0 = (w + mg) - mg;
        v16f rho = FMA(-k0, mb, ma * pw);
        v16f arho = (v16f)((v16i)rho & bc_i(&KI_ABS));
        v16f hb = mb * bc_f(&KF_HALF);
        kmask gt = k_lt_f(hb, arho);
        kmask eq = k_eq_f(hb, arho);
        kmask pos = k_lt_f(bc_f(&KF_ZERO), rho);
        v16i k0i = __builtin_convertvector(k0, v16i);
        kmask odd = k_eq_i(k0i & onei, onei);
        kmask step = k_or(gt, k_and(eq, odd));
        v16f one_s = sel_f(pos, one, -one);
        v16f kf = k0 + sel_f(step, one_s, bc_f(&KF_ZERO));
        v16i ki = __builtin_convertvector(kf, v16i);
        kmask sneg = k_lt_i(s, zero);
        kmask sm1 = k_eq_i(s, bc_i(&KI_M1));
        v16i km1 = sel_i(k_lt_f(mb, ma), onei, zero);
        ki = sel_i(sneg, sel_i(sm1, km1, zero), ki);
        res = sel_i(below, ki, res);
    }
    res = res | sgn;

    res = sel_i(k_or(a_zero, b_inf), sgn, res);
    res = sel_i(k_or(b_zero, a_inf), sgn | inf, res);
    kmask isnan = k_or(k_or(a_nan, b_nan), k_or(k_and(a_zero, b_zero), k_and(a_inf, b_inf)));
    v16i nanbits = sel_i(a_nan, ia | bc_i(&KI_QUIET), sel_i(b_nan, ib | bc_i(&KI_QUIET), bc_i(&KI_DEFNAN)));
    res = sel_i(isnan, nanbits, res);
    return (v16f)res;
}

/* (float) Math.sqrt((double) x), correctly rounded */
KV_INLINE v16f arith_sqrt(v16f x)
{
    const v16i ix = (v16i)x;
    const v16i zero = bc_i(&KI_ZERO), inf = bc_i(&KI_INF), onei = bc_i(&KI_ONEI);
    const v16i ax = ix & bc_i(&KI_ABS);
    const kmask isnan = k_lt_i(inf, ax);
    const kmask neg = k_and(k_lt_i(ix, zero), k_not(k_eq_i(ax, zero)));
    const kmask keep = k_or(k_eq_i(ax, zero), k_eq_i(ix, inf));

    v16i e;
    v16f m;
    arith_split(ax, &e, &m);
    v16i par = e & onei;
    v16i h = (e - par) >> 1;
    v16f mp = (v16f)((v16i)m + (par << 23));                              /* m' in [1, 4) */

    v16f half = bc_f(&KF_HALF);
    v16f y0 = est_rsqrt(mp);
    v16f g = mp * y0;
    v16f hh = y0 * half;
    v16f rr = FMA(-g, hh, half);
    v16f g1 = FMA(g, rr, g);
    v16f h1 = FMA(hh, rr, hh);
    v16f d = FMA(-g1, g1, mp);
    v16f c = FMA(d, h1, g1);

    v16f r2 = FMA(-c, c, mp);
    v16i ic = (v16i)c;
    v16f u = (v16f)((ic & bc_i(&KI_EXP)) - bc_i(&KI_23SH));              /* ulp(c) */
    v16f ud = (v16f)(((ic - onei) & bc_i(&KI_EXP)) - bc_i(&KI_23SH));    /* ulp(pred c) */
    kmask up = k_lt_f(c * u, r2);
    kmask down = k_le_f(r2, -(c * ud));
    ic = sel_i(up, ic + onei, sel_i(down, ic - onei, ic));
    v16i res = ic + (h << 23);

    res = sel_i(keep, ix, res);
    res = sel_i(neg, bc_i(&KI_DEFNAN), res);
    res = sel_i(isnan, ix | bc_i(&KI_QUIET), res);
    return (v16f)res;
}
#endif

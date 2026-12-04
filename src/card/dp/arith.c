/* arith.c: the elementwise density kernels, built on kncv.h and arith_knc.h only. One source for the
 * host (clang) and the card (-DKNCV_CARD). No scalar float in this file: every constant is a
 * one-element array read by a memory broadcast. docs/fronts/arith.md has the decode of every body. */
#include "arith.h"
#include "arith_knc.h"

#ifndef KNCV_CARD
int arith_est_mode;       /* host only: how far the emulated estimates stray (arith_knc.h) */
uint32_t arith_est_seed;
#endif

KF(KF_MONE, -1.0f);
KF(KF_24C, 24.0f);
KF(KF_LN2, 0.6931471805599453f);
KF(KF_P31, 2147483648.0f);
KF(KF_N31, -2147483648.0f);

#define LD(p, i) (*(const v16f *)((p) + (i)))
#define ST(p, i, x) (*(v16f *)((p) + (i)) = (x))
#define ZEROF bc_f(&KF_ZERO)
#define ONEF bc_f(&KF_ONE)
#define HALFF bc_f(&KF_HALF)
#define SIGNI bc_i(&KI_SIGN)
#define ABSI bc_i(&KI_ABS)

#define KERNEL(op) void dp_arith_##op(const struct dp_vol *v, const void *params, const float *const *in, float *out)
#define LOOP for (uint32_t i = 0; i < v->npad; i += 16)
#define CHECK(op, T) int dp_arith_##op##_check(const void *p, uint64_t len) { return p != 0 && len >= sizeof(T) ? 0 : -1; }

/* ------------------------------------------------------------------ BinaryFunction, volume forms */
KERNEL(add) { (void)params; LOOP { ST(out, i, LD(in[0], i) + LD(in[1], i)); } }
KERNEL(sub) { (void)params; LOOP { ST(out, i, LD(in[0], i) + (v16f)((v16i)LD(in[1], i) ^ SIGNI)); } }
KERNEL(mul) { (void)params; LOOP { ST(out, i, LD(in[0], i) * LD(in[1], i)); } }
KERNEL(div) { (void)params; LOOP { ST(out, i, arith_div(LD(in[0], i), LD(in[1], i))); } }
KERNEL(min) { (void)params; LOOP { v16f l = LD(in[0], i), r = LD(in[1], i); ST(out, i, sel_f(k_lt_f(r, l), r, l)); } }
KERNEL(max) { (void)params; LOOP { v16f l = LD(in[0], i), r = LD(in[1], i); ST(out, i, sel_f(k_lt_f(l, r), r, l)); } }

#define CONST_KERNEL(op, expr) \
    KERNEL(op) { const float *c = &((const struct dp_arith_##op *)params)->c; LOOP { v16f x = LD(in[0], i); v16f k = bc_f(c); ST(out, i, expr); } }
CONST_KERNEL(const_add, x + k)
CONST_KERNEL(const_sub, k - x)
CONST_KERNEL(const_mul, x * k)
CONST_KERNEL(const_div, arith_div(k, x))
CONST_KERNEL(const_min, sel_f(k_lt_f(k, x), k, x))
CONST_KERNEL(const_max, sel_f(k_lt_f(x, k), k, x))

/* ------------------------------------------------------------------ UnaryFunction */
KERNEL(abs) { (void)params; LOOP { ST(out, i, (v16f)((v16i)LD(in[0], i) & ABSI)); } }
KERNEL(square) { (void)params; LOOP { v16f x = LD(in[0], i); ST(out, i, x * x); } }
KERNEL(cube) { (void)params; LOOP { v16f x = LD(in[0], i); ST(out, i, (x * x) * x); } }
KERNEL(negate) { (void)params; LOOP { ST(out, i, (v16f)((v16i)LD(in[0], i) ^ SIGNI)); } }
KERNEL(reciprocal) { (void)params; LOOP { ST(out, i, arith_div(ONEF, LD(in[0], i))); } }
KERNEL(sqrt) { (void)params; LOOP { ST(out, i, arith_sqrt(LD(in[0], i))); } }
KERNEL(sign)
{
    (void)params;
    LOOP {
        v16f x = LD(in[0], i);
        v16f one_signed = (v16f)(bc_i(&KI_ONEBITS) | ((v16i)x & SIGNI));
        kmask same = k_or(k_eq_f(x, ZEROF), k_nan_f(x, x));
        ST(out, i, sel_f(same, x, one_signed));
    }
}
KERNEL(leakyrelu)
{
    const float *f = &((const struct dp_arith_leakyrelu *)params)->factor;
    LOOP {
        v16f x = LD(in[0], i);
        ST(out, i, sel_f(k_lt_f(ZEROF, x), x, x * bc_f(f)));
    }
}
/* Mth.clamp(v, lo, hi) = v < lo ? lo : Math.min(v, hi) */
KV_INLINE v16f clamp_f(v16f x, v16f lo, v16f hi) { return sel_f(k_lt_f(x, lo), lo, jmin_f(x, hi)); }
KERNEL(squeeze)
{
    (void)params;
    LOOP {
        v16f c = clamp_f(LD(in[0], i), bc_f(&KF_MONE), ONEF);
        v16f cube = (c * c) * c;
        ST(out, i, c * HALFF - arith_div(cube, bc_f(&KF_24C)));
    }
}
KERNEL(clamp)
{
    const struct dp_arith_clamp *p = (const struct dp_arith_clamp *)params;
    LOOP { ST(out, i, clamp_f(LD(in[0], i), bc_f(&p->lo), bc_f(&p->hi))); }
}

/* Hardware MVEX 1-cycle transcendentals: ln(x) = log2(x) * ln(2), pow(a, b) = exp2(b * log2(a)) */
KV_INLINE v16f pow_mvex(v16f a, v16f b)
{
    const v16f zero = ZEROF, one = ONEF;
    const kmask b_zero = k_eq_f(b, zero);
    const kmask a_one = k_eq_f(a, one);
    const kmask a_zero = k_eq_f(a, zero);
    const kmask a_neg = k_lt_f(a, zero);
    const v16f lg = log2_f(sel_f(k_or(a_zero, a_neg), one, a));
    v16f res = exp2_f(b * lg);
    res = sel_f(a_zero, sel_f(k_lt_f(zero, b), zero, (v16f)bc_i(&KI_INF)), res);
    res = sel_f(a_neg, (v16f)bc_i(&KI_DEFNAN), res);
    return sel_f(k_or(b_zero, a_one), one, res);
}

KERNEL(log)
{
    (void)params;
    const v16f ln2 = bc_f(&KF_LN2);
    LOOP { ST(out, i, log2_f(LD(in[0], i)) * ln2); }
}

KERNEL(pow)
{
    (void)params;
    LOOP { ST(out, i, pow_mvex(LD(in[0], i), LD(in[1], i))); }
}

KERNEL(pow_const_base)
{
    const v16f base = kv32_bc_d64_f32(&((const struct dp_arith_pow_const_base *)params)->base);
    LOOP { ST(out, i, pow_mvex(base, LD(in[0], i))); }
}

KERNEL(pow_const_exp)
{
    const v16f ex = kv32_bc_d64_f32(&((const struct dp_arith_pow_const_exp *)params)->exp);
    LOOP { ST(out, i, pow_mvex(LD(in[0], i), ex)); }
}

/* ------------------------------------------------------------------ LerpFunction: Mth.lerp(t, a, b) = a + t * (b - a) */
KV_INLINE v16f lerp3(v16f t, v16f a, v16f b)
{
    v16f l = fmadd_f(t, b - a, a);
    return sel_f(k_eq_f(t, ZEROF), a, sel_f(k_eq_f(t, ONEF), b, l));
}
KERNEL(lerp) { (void)params; LOOP { ST(out, i, lerp3(LD(in[0], i), LD(in[1], i), LD(in[2], i))); } }
KERNEL(lerp_cfirst)
{
    const float *a = &((const struct dp_arith_lerp_cfirst *)params)->first;
    LOOP { ST(out, i, lerp3(LD(in[0], i), bc_f(a), LD(in[1], i))); }
}
KERNEL(lerp_csecond)
{
    const float *b = &((const struct dp_arith_lerp_csecond *)params)->second;
    LOOP { ST(out, i, lerp3(LD(in[0], i), LD(in[1], i), bc_f(b))); }
}

/* ------------------------------------------------------------------ RangeChoice, IntervalSelect */
KV_INLINE kmask in_range(v16f v, v16f lo, v16f hi) { return k_and(k_le_f(lo, v), k_lt_f(v, hi)); }
KERNEL(rangechoice)
{
    const struct dp_arith_rangechoice *p = (const struct dp_arith_rangechoice *)params;
    LOOP { ST(out, i, sel_f(in_range(LD(in[0], i), bc_f(&p->lo), bc_f(&p->hi)), LD(in[1], i), LD(in[2], i))); }
}
KERNEL(rangechoice_const)
{
    const struct dp_arith_rangechoice_const *p = (const struct dp_arith_rangechoice_const *)params;
    LOOP { ST(out, i, sel_f(in_range(LD(in[0], i), bc_f(&p->lo), bc_f(&p->hi)), bc_f(&p->in_range), bc_f(&p->out_of_range))); }
}
KERNEL(singlethreshold)
{
    const float *t = &((const struct dp_arith_singlethreshold *)params)->threshold;
    LOOP { ST(out, i, sel_f(k_lt_f(LD(in[0], i), bc_f(t)), LD(in[1], i), LD(in[2], i))); }
}
KERNEL(intervalselect)
{
    const struct dp_arith_intervalselect *p = (const struct dp_arith_intervalselect *)params;
    const float *thr = (const float *)((const char *)params + p->thr_off);
    LOOP {
        v16f x = LD(in[0], i);
        v16f r = LD(in[p->nsamp], i);
        for (uint32_t j = p->nthr; j-- > 0;) r = sel_f(k_lt_f(x, bc_f(thr + j)), LD(in[1 + j], i), r);
        ST(out, i, r);
    }
}

KERNEL(constant)
{
    const float *c = &((const struct dp_arith_constant *)params)->value;
    (void)in;
    LOOP { ST(out, i, bc_f(c)); }
}

/* ------------------------------------------------------------------ RoundFunction */
/* toward zero for the lanes in `small` (|x| < 2^23); the others enter the convert as 0 */
KV_INLINE v16f trunc_small(v16f x, kmask small)
{
    return __builtin_convertvector(__builtin_convertvector(sel_f(small, x, ZEROF), v16i), v16f);
}
/* a zero result takes the sign of x (Java's floor, ceil and truncate of -0.0 and of -0.3) */
KV_INLINE v16f zero_sign(v16f r, v16f x)
{
    return sel_f(k_eq_f(r, ZEROF), (v16f)((v16i)r | ((v16i)x & SIGNI)), r);
}
KV_INLINE v16f round_to_integer(v16f x, int type)
{
    v16f a = (v16f)((v16i)x & ABSI);
    kmask small = k_lt_f(a, bc_f(&KF_2P23)); /* false for NaN */
    v16f t = trunc_small(x, small);
    switch (type) {
    case DP_ARITH_FLOOR: {
        v16f f = zero_sign(t - sel_f(k_lt_f(x, t), ONEF, ZEROF), x);
        return sel_f(small, f, x);
    }
    case DP_ARITH_CEIL: {
        v16f f = zero_sign(t + sel_f(k_lt_f(t, x), ONEF, ZEROF), x);
        return sel_f(small, f, x);
    }
    case DP_ARITH_TRUNCATE:
        return sel_f(small, zero_sign(t, x), x);
    default: { /* ROUND: (float) Math.round(x), the int result converted back; zero is always +0 */
        v16f fl = t - sel_f(k_lt_f(x, t), ONEF, ZEROF);
        v16f frac = x - fl;
        v16f rr = fl + sel_f(k_le_f(HALFF, frac), ONEF, ZEROF);
        rr = sel_f(k_eq_f(rr, ZEROF), ZEROF, rr);
        v16f big = sel_f(k_le_f(bc_f(&KF_P31), x), bc_f(&KF_P31), sel_f(k_le_f(x, bc_f(&KF_N31)), bc_f(&KF_N31), x));
        big = sel_f(k_nan_f(x, x), ZEROF, big);
        return sel_f(small, rr, big);
    }
    }
}
/* RoundFunction$Sampler.apply: multiple == 0 ? in : roundToInteger(in / multiple) * multiple */
KERNEL(round)
{
    const int type = ((const struct dp_arith_round *)params)->type;
    LOOP {
        v16f x = LD(in[0], i), m = LD(in[1], i);
        v16f r = round_to_integer(arith_div(x, m), type) * m;
        ST(out, i, sel_f(k_eq_f(m, ZEROF), x, r));
    }
}
KERNEL(intmult)
{
    const int type = ((const struct dp_arith_intmult *)params)->type;
    LOOP { ST(out, i, round_to_integer(LD(in[0], i), type)); }
}

/* ------------------------------------------------------------------ the checks */
#define NOCONST_CHECK(op) CHECK(op, struct dp_arith_##op)
NOCONST_CHECK(add) NOCONST_CHECK(sub) NOCONST_CHECK(mul) NOCONST_CHECK(div) NOCONST_CHECK(min) NOCONST_CHECK(max)
NOCONST_CHECK(abs) NOCONST_CHECK(square) NOCONST_CHECK(cube) NOCONST_CHECK(negate) NOCONST_CHECK(reciprocal)
NOCONST_CHECK(sign) NOCONST_CHECK(sqrt) NOCONST_CHECK(squeeze) NOCONST_CHECK(log)
NOCONST_CHECK(pow) NOCONST_CHECK(pow_const_base) NOCONST_CHECK(pow_const_exp) NOCONST_CHECK(lerp)
NOCONST_CHECK(const_add) NOCONST_CHECK(const_sub) NOCONST_CHECK(const_mul) NOCONST_CHECK(const_div)
NOCONST_CHECK(const_min) NOCONST_CHECK(const_max) NOCONST_CHECK(leakyrelu) NOCONST_CHECK(clamp)
NOCONST_CHECK(lerp_cfirst) NOCONST_CHECK(lerp_csecond) NOCONST_CHECK(rangechoice)
NOCONST_CHECK(rangechoice_const) NOCONST_CHECK(singlethreshold) NOCONST_CHECK(constant)

int dp_arith_round_check(const void *p, uint64_t len)
{
    if (p == 0 || len < sizeof(struct dp_arith_round)) return -1;
    int32_t t = ((const struct dp_arith_round *)p)->type;
    return t >= 0 && t <= 3 ? 0 : -1;
}
int dp_arith_intmult_check(const void *p, uint64_t len)
{
    if (p == 0 || len < sizeof(struct dp_arith_intmult)) return -1;
    int32_t t = ((const struct dp_arith_intmult *)p)->type;
    return t >= 0 && t <= 3 ? 0 : -1;
}
/* the thresholds table must lie inside the block, 4-aligned, and nthr <= nsamp - 1; nsamp is capped
 * because it is also a count of input registers */
int dp_arith_intervalselect_check(const void *p, uint64_t len)
{
    if (p == 0 || len < sizeof(struct dp_arith_intervalselect)) return -1;
    const struct dp_arith_intervalselect *q = (const struct dp_arith_intervalselect *)p;
    if (q->nsamp < 1 || q->nsamp > 4096 || q->nthr > q->nsamp - 1) return -1;
    if (q->thr_off < sizeof(struct dp_arith_intervalselect) || (q->thr_off & 3u) != 0) return -1;
    if ((uint64_t)q->thr_off + 4ull * q->nthr > len) return -1;
    return 0;
}

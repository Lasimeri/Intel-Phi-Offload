/* spline.c: Minecraft 26.3's cubic spline (CubicSpline$Multipoint.sample) on 16 points a register.
 * Written on kncv.h only: no scalar float, no compare operator, no divide instruction. One source,
 * built by clang for the host and by the Intel-Phi-LLVM clang (-DKNCV_CARD) for the card.
 * The arithmetic and the reading of the bytecode are in docs/fronts/spline.md; every float
 * operation below is in the order of the game's bytecode.
 *
 * Per multipoint node, per register of 16 points:
 *   1. the interval: Mth.binarySearch(0, n, i -> x < locations[i]) as the game runs it (a halving
 *      loop whose state is per lane), by gathers and masks; idx = first i with x < loc[i], 0 .. n
 *   2. lanes with idx == 0 (below the first location, or x is -inf) and idx == n (x at or above the
 *      last location, or NaN) extrapolate: v + slope * (x - loc), the slope 0 giving v
 *   3. the other lanes take the Hermite form between points idx-1 and idx
 *   4. a clamped index keeps every gather inside the node's tables for every lane, used or not */
#include "kncv.h"
#include "spline.h"

/* ---------------------------------------------------------------- constants (memory, never scalars) */
static const float K_ZERO = 0.0f;
static const float K_ONE = 1.0f;
static const float K_TWO = 2.0f;
static const float K_UP = 0x1p100f;   /* scales a tiny dividend up, exactly */
static const float K_DOWN = 0x1p-100f;
static const float K_TINYLIM = 0x1p-64f; /* below it the quotient may be a denormal */
static const int32_t K_I0 = 0;
static const int32_t K_I1 = 1;
static const int32_t K_I24 = 24;
static const int32_t K_I25 = 25;
static const int32_t K_I101 = 101;
static const int32_t K_I255 = 255;
static const int32_t K_MANT = 0x7FFFFF;
static const int32_t K_HIDDEN = 0x800000;
static const int32_t K_MAGIC = 0x7EF311C3; /* first guess of 1/b: magic - bits(b), error under 5 % */
static const int32_t LANE[16] __attribute__((aligned(64))) = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

/* ---------------------------------------------------------------- division, correctly rounded
 * Java's a / b for 0 <= a < b, 2^-60 <= b <= 2^61: the reciprocal by Newton steps
 * (plain operations), then refined with fused residuals (the one place a fused multiply-add is
 * right: it makes the residual exact, it does not stand for a game operation), then the quotient
 * by two residual corrections. Proved against the machine's own division on the host by
 * out/harness/spline/divtest (docs/fronts/spline.md). */
KV_INLINE v16f div_core(v16f a, v16f b)
{
    const v16f one = bc_f(&K_ONE), two = bc_f(&K_TWO);
    v16f y = (v16f)(bc_i(&K_MAGIC) - (v16i)b);
    y = y * (two - b * y);
    y = y * (two - b * y);
    y = y * (two - b * y);
    v16f e = __builtin_elementwise_fma(-b, y, one);
    y = __builtin_elementwise_fma(y, e, y);
    e = __builtin_elementwise_fma(-b, y, one);
    y = __builtin_elementwise_fma(y, e, y);
    v16f q = a * y;
    v16f r = __builtin_elementwise_fma(-b, q, a);
    q = __builtin_elementwise_fma(r, y, q);
    /* the nearest of q and its two neighbours by exact residual: repairs the quotients of b with an all-ones mantissa, where
     * the reciprocal's rounding leaves the last bit wrong. No tie exists: a quotient of two 24-bit floats is never exactly
     * halfway between two floats. A NaN neighbour (q = +0 gives bits - 1) never compares less, so it is never chosen. */
    v16f qu = (v16f)((v16i)q + bc_i(&K_I1)), qd = (v16f)((v16i)q - bc_i(&K_I1));
    v16f ab0 = __builtin_elementwise_abs(__builtin_elementwise_fma(-b, q, a));
    kmask useu = k_lt_f(__builtin_elementwise_abs(__builtin_elementwise_fma(-b, qu, a)), ab0);
    kmask used = k_lt_f(__builtin_elementwise_abs(__builtin_elementwise_fma(-b, qd, a)), ab0);
    /* a zero dividend over a positive divisor is the dividend itself, -0 included (the fused residual loses the sign of -0) */
    return sel_f(k_eq_f(a, bc_f(&K_ZERO)), a, sel_f(useu, qu, sel_f(used, qd, q)));
}

/* a / b for interior lanes (mask `live`): a tiny nonzero dividend (below 2^-64, the quotient can be a
 * denormal) is scaled up by 2^100, divided, and scaled back by one multiplication; a quotient the
 * single rounding of that multiplication would round twice (the scaled quotient sits exactly on a
 * midpoint of the denormal grid) is first moved one ulp toward the exact quotient. */
KV_INLINE v16f div_hermite(v16f a, v16f b, kmask live)
{
    const v16f zero = bc_f(&K_ZERO);
    kmask tiny = k_and(live, k_and(k_not(k_eq_f(a, zero)), k_lt_f(__builtin_elementwise_abs(a), bc_f(&K_TINYLIM))));
    if (!k_any(tiny)) return div_core(a, b);
    v16f as = sel_f(tiny, a * bc_f(&K_UP), a);
    v16f q = div_core(as, b);
    v16i u = (v16i)q;
    v16i e = (u >> 23) & bc_i(&K_I255);
    v16i m = (u & bc_i(&K_MANT)) | bc_i(&K_HIDDEN);
    v16i i0 = bc_i(&K_I0), i1 = bc_i(&K_I1);
    v16i sh = bc_i(&K_I101) - e;
    kmask tieable = k_and(k_lt_i(i0, sh), k_lt_i(sh, bc_i(&K_I25)));
    v16i shc = __builtin_elementwise_max(__builtin_elementwise_min(sh, bc_i(&K_I24)), i1);
    v16i low = (i1 << shc) - i1;
    v16i half = i1 << (shc - i1);
    kmask tie = k_and(tiny, k_and(tieable, k_eq_i(m & low, half)));
    v16f r = __builtin_elementwise_fma(-q, b, as);
    v16i adj = sel_i(k_lt_f(zero, r), i1, sel_i(k_lt_f(r, zero), i1 - i1 - i1, i0));
    v16f qn = (v16f)(u + sel_i(tie, adj, i0));
    return sel_f(tiny, qn * bc_f(&K_DOWN), q);
}

/* ---------------------------------------------------------------- one multipoint node, 16 points */
KV_INLINE v16f mp_eval(const uint8_t *blk, const struct dp_spline_op *o, v16f x, const float *slots, v16i lane)
{
    const float *loc = (const float *)(blk + o->loc_off);
    const float *der = (const float *)(blk + o->der_off);
    const v16f zero = bc_f(&K_ZERO), one = bc_f(&K_ONE);
    const v16i i0 = bc_i(&K_I0), i1 = bc_i(&K_I1);
    const v16i nvec = bc_i(&o->n), nm1 = nvec - i1;

    /* Mth.binarySearch(0, n, i -> x < loc[i]) with the game's own halving, one lane each */
    v16i len = nvec, mn = i0;
    for (int it = 0; it < o->iters; it++) {
        kmask act = k_lt_i(i0, len);
        v16i half = len >> 1;
        v16i mid = mn + half;
        v16f lv = gather_f(loc, __builtin_elementwise_min(mid, nm1));
        kmask lt = k_lt_f(x, lv);
        kmask goL = k_and(act, lt);
        kmask goR = k_and(act, k_not(lt));
        len = sel_i(goL, half, sel_i(goR, len - half - i1, len));
        mn = sel_i(goR, mid + i1, mn);
    }
    kmask lo = k_eq_i(mn, i0);
    kmask hi = k_eq_i(mn, nvec);
    kmask edge = k_or(lo, hi);
    v16i ic = __builtin_elementwise_max(mn - i1, i0);              /* the interval start, or the extrapolation point */
    v16i jc = __builtin_elementwise_min(ic + i1, nm1);             /* its right neighbour */
    v16f x0 = gather_f(loc, ic), x1 = gather_f(loc, jc);
    v16f d0 = gather_f(der, ic), d1 = gather_f(der, jc);
    v16f v0, v1;
    if (o->kind == DP_SPLINE_MP_CONST) {
        const float *val = (const float *)(blk + o->val_off);
        v0 = gather_f(val, ic);
        v1 = gather_f(val, jc);
    } else {
        v16i sb = bc_i((const int32_t *)&o->val_off) << 4;         /* first child slot * 16 */
        v0 = gather_f(slots, sb + (ic << 4) + lane);
        v1 = gather_f(slots, sb + (jc << 4) + lane);
    }
    /* linearExtend: slope == 0 (either zero) gives the value, any other slope (NaN too) the line */
    v16f ext = sel_f(k_eq_f(d0, zero), v0, v0 + d0 * (x - x0));
    /* the Hermite form between x0 and x1, the order of the bytecode */
    v16f dx = x1 - x0;
    v16f t = div_hermite(x - x0, dx, k_not(edge));
    v16f dv = v1 - v0;
    v16f ha = d0 * dx - dv;
    v16f hb = (-d1) * dx + dv;
    v16f l1 = v0 + t * (v1 - v0);
    v16f l2 = ha + t * (hb - ha);
    v16f herm = l1 + (t * (one - t)) * l2;
    return sel_f(edge, ext, herm);
}

void dp_spline_eval(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    const uint8_t *blk = (const uint8_t *)params;
    const struct dp_spline_head *h = (const struct dp_spline_head *)params;
    const struct dp_spline_op *ops = (const struct dp_spline_op *)(blk + h->ops_off);
    float slots[DP_SPLINE_MAXSLOTS * 16] __attribute__((aligned(64)));
    v16f *S = (v16f *)slots;
    const v16i lane = *(const v16i *)LANE;
    const uint32_t nblk = v->npad >> 4;
    const uint32_t nops = h->nops;
    for (uint32_t b = 0; b < nblk; b++) {
        for (uint32_t k = 0; k < nops; k++) {
            const struct dp_spline_op *o = &ops[k];
            if (o->kind == DP_SPLINE_SETCONST) {
                S[o->out] = (v16f)bc_i((const int32_t *)&o->constbits);
            } else {
                v16f x = ((const v16f *)in[o->coord])[b];
                S[o->out] = mp_eval(blk, o, x, slots, lane);
            }
        }
        ((v16f *)out)[b] = h->root_kind == 0 ? (v16f)bc_i((const int32_t *)&h->root_val) : S[h->root_val];
    }
}

/* ---------------------------------------------------------------- the check: integers only */
static inline uint32_t loc_key(uint32_t bits)
{
    if ((bits & 0x7FFFFFFFu) == 0) return 0x80000000u; /* -0 and +0 are one location */
    return (bits & 0x80000000u) ? ~bits : (bits | 0x80000000u);
}

static int tab_ok(uint64_t off, uint64_t count, uint64_t tab0, uint64_t tab1)
{
    return (off & 3) == 0 && off >= tab0 && off <= tab1 && count * 4 <= tab1 - off;
}

int dp_spline_eval_check(const void *params, uint64_t len)
{
    if (params == 0 || len < sizeof(struct dp_spline_head) || (len & 63) != 0 || len > 0x7FFFFFF0ull) return -1;
    const struct dp_spline_head *h = (const struct dp_spline_head *)params;
    if (h->magic != DP_SPLINE_MAGIC || h->version != DP_SPLINE_VERSION || h->len != len) return -1;
    if (h->ncoord > DP_SPLINE_MAXCOORD || h->nslots > DP_SPLINE_MAXSLOTS || h->nops > DP_SPLINE_MAXOPS || h->root_kind > 1) return -1;
    if (h->root_kind == 1 && h->root_val >= h->nslots) return -1;
    uint64_t ops0 = h->ops_off, ops1 = ops0 + (uint64_t)h->nops * sizeof(struct dp_spline_op);
    uint64_t tab0 = h->tab_off, tab1 = tab0 + (uint64_t)h->tab_len;
    if ((ops0 & 63) != 0 || ops0 < sizeof(struct dp_spline_head) || ops1 > len || tab0 > len || tab1 > len || tab0 < ops1 || (tab0 & 63) != 0)
        return -1;
    const uint8_t *blk = (const uint8_t *)params;
    const struct dp_spline_op *ops = (const struct dp_spline_op *)(blk + ops0);
    for (uint32_t k = 0; k < h->nops; k++) {
        const struct dp_spline_op *o = &ops[k];
        if (o->out < 0 || (uint32_t)o->out >= h->nslots) return -1;
        if (o->kind == DP_SPLINE_SETCONST) continue;
        if (o->kind != DP_SPLINE_MP_CONST && o->kind != DP_SPLINE_MP_MIXED) return -1;
        if (o->coord < 0 || (uint32_t)o->coord >= h->ncoord) return -1;
        if (o->n < 1 || (uint32_t)o->n > DP_SPLINE_MAXN) return -1;
        uint32_t n = (uint32_t)o->n, lg = 0;
        while ((n >> (lg + 1)) != 0) lg++;
        if ((uint32_t)o->iters != lg + 1) return -1;
        if (!tab_ok(o->loc_off, n, tab0, tab1) || !tab_ok(o->der_off, n, tab0, tab1)) return -1;
        if (o->kind == DP_SPLINE_MP_CONST) {
            if (!tab_ok(o->val_off, n, tab0, tab1)) return -1;
        } else if ((uint64_t)o->val_off + n > h->nslots) {
            return -1;
        }
        const uint32_t *loc = (const uint32_t *)(blk + o->loc_off);
        uint32_t prev = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t bits = loc[i], mag = bits & 0x7FFFFFFFu;
            if (mag >= 0x7F800000u) return -1;                             /* inf or NaN */
            if (mag != 0 && (mag < 0x2D000000u || mag > 0x5D800000u)) return -1; /* outside [2^-37, 2^60] */
            uint32_t key = loc_key(bits);
            if (i > 0 && key <= prev) return -1;                           /* not strictly ascending */
            prev = key;
        }
    }
    return 0;
}

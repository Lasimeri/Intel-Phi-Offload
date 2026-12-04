/* aquifer.c: the aquifer kernel (stage 3) and the params check, written on kncv.h only: one source for the
 * host (clang) and the card (Intel-Phi-LLVM clang, -DKNCV_CARD). No float or double scalar variable, no
 * division, no float compare, no 64-bit integer arithmetic: integers are v16i lanes, doubles are v8d lanes
 * touched only by + and *, a double is compared with zero through its bits, and every division the game does
 * (pressure terms, the similarity) is a table the host built with Java's own division. Decode notes and the
 * proof of each step: docs/fronts/aquifer.md.
 *
 * One group = 16 blocks of one column (y fastest, as in the density volume). The lanes of a v8d are pairs of
 * dwords (low, high) of a double: the "pair layout"; the permutations between the block layout (lane j = block j)
 * and the pair layout go through a 64-byte spill and gather_i. */
#include "aquifer.h"
#include "kncv.h"

#define AL64 __attribute__((aligned(64)))
#define I32(v) ((int32_t)(v))

static const int32_t K_IOTA[16] AL64 = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static const float KF_TWO = 2.0f;
static const float KF_ZERO = 0.0f;

#define SIM_POS 25   /* similarity > 0.0 exactly when (b - a) < 25 */
#define SIM_FLOW 44  /* similarity >= FLOWING_UPDATE_SIMULARITY = similarity(100, 144) exactly when (b - a) <= 44 */

static inline v16i vload_i(const int32_t *p) { return *(const v16i *)p; }
static inline v16i C(int32_t v) { int32_t t = v; return bc_i(&t); }
static inline v16i shl(v16i a, int n) { return (v16i)((v16u)a << n); }
static inline kmask k_gt_i(v16i a, v16i b) { return k_lt_i(b, a); }
static inline kmask k_ge_i(v16i a, v16i b) { return k_not(k_lt_i(a, b)); }
static inline kmask k_le_i(v16i a, v16i b) { return k_not(k_lt_i(b, a)); }
static inline kmask k_ne_i(v16i a, v16i b) { return k_not(k_eq_i(a, b)); }
static inline v16i vabs_i(v16i a) { return __builtin_elementwise_max(a, C(0) - a); }
static inline v16i vmin_i(v16i a, v16i b) { return __builtin_elementwise_min(a, b); }
static inline v16i vmax_i(v16i a, v16i b) { return __builtin_elementwise_max(a, b); }
static inline kmask no0(v16i v) { return k_lt_i(v, C(0)); }       /* 0 / -1 lanes back to a mask */

/* ---------------------------------------------------------------- the global fluid picker, on lanes */
struct gp {
    v16i lava_below, sea_level, sea_type, lava_level;
};

static inline v16i g_at(const struct gp *g, v16i yst, v16i yat)
{
    kmask lv = k_lt_i(yst, g->lava_below);
    v16i level = sel_i(lv, g->lava_level, g->sea_level);
    v16i type = sel_i(lv, C(AQ_LAVA), g->sea_type);
    return sel_i(k_lt_i(yat, level), type, C(AQ_AIR));
}

/* ---------------------------------------------------------------- pure 16-lane FP32 pressure candidate (0 FP64, 0 x87) */
/* Evaluates all 16 lanes in one pass: x = density + (sim_a * sim_b) * P > 0.0f.
 * kind: 0 P = 2.0f * (barrier_in_range + p), 1 P = 2.0f (lava against water), 2 P = 0.0f (equal levels). */
#define AQ_PF_CACHE_MAX 4096

static inline kmask cand16(v16f dd, v16f bb, v16i sia, v16i sib, v16i kind, v16i tidx, v16i inr,
                           const float *simf, const float *pf, const double *ptab, int pf_cached)
{
    const v16f two = bc_f(&KF_TWO);
    const v16f zero = bc_f(&KF_ZERO);
    const v16f s = gather_f(simf, sia) * gather_f(simf, sib);
    v16f pv;
    if (pf_cached) {
        pv = gather_f(pf, tidx);
    } else {
        int32_t idx_s[16] AL64;
        uint32_t pv_b[16] AL64;
        *(v16i *)idx_s = tidx;
        const kv32_u64a *pu = (const kv32_u64a *)ptab;
        for (int l = 0; l < 16; l++) pv_b[l] = kv32_d64_to_f32_bits(pu[idx_s[l]]);
        pv = *(const v16f *)pv_b;
    }
    const v16f bsel = sel_f(no0(inr), bb, zero);
    v16f p = two * (bsel + pv);
    p = sel_f(k_eq_i(kind, C(1)), two, p);
    p = sel_f(k_eq_i(kind, C(2)), zero, p);
    const v16f x = fmadd_f(s, p, dd);
    return k_lt_f(zero, x);
}

/* ---------------------------------------------------------------- the check */
static int in_range(uint64_t off, uint64_t bytes, uint64_t len)
{
    return (off & 63u) == 0 && off <= len && bytes <= len - off;
}

static int32_t fdiv_i(int32_t a, int32_t b)
{
    int32_t q = a / b;
    return ((a % b != 0) && ((a < 0) != (b < 0))) ? q - 1 : q;
}

int dp_aquifer_check(const void *params, uint64_t len)
{
    const struct dp_aquifer_params *p = (const struct dp_aquifer_params *)params;
    if (((uintptr_t)params & 63u) != 0 || len < sizeof(*p) || p->magic != DP_AQUIFER_MAGIC || p->size != len || (len & 63u) != 0) {
        return -1;
    }
    if (p->mode != 0 && p->mode != 1) {
        return -1;
    }
    if (p->rand_mode != 0 && p->rand_mode != 1) {
        return -1;
    }
    if (p->sx < 1 || p->sx > 64 || p->sz < 1 || p->sz > 64 || p->sy < 16 || p->sy > 8192 || (p->sy & 15) != 0) {
        return -1;
    }
    if (p->sea_type < AQ_AIR || p->sea_type > AQ_LAVA) {
        return -1;
    }
    uint64_t n = (uint64_t)p->sx * (uint64_t)p->sy * (uint64_t)p->sz;
    if (!in_range(p->off_ytab, (uint64_t)p->sy * 4u, len)) {
        return -1;
    }
    if (p->mode == 0) {
        return 0;
    }
    if (p->gsx < 2 || p->gsy < 2 || p->gsz < 2 || p->ncells != p->gsx * p->gsy * p->gsz || p->ncells <= 0 || (uint32_t)p->ncells > DP_AQUIFER_MAXCELLS) {
        return -1;
    }
    if (p->kmax < 16 || p->kmax > (1 << 20)) {
        return -1;
    }
    uint64_t tn = 2ull * (2ull * (uint64_t)p->kmax + 1ull);
    uint64_t nc = (uint64_t)p->ncells;
    if (!in_range(p->off_cells, nc * sizeof(struct dp_aquifer_cell), len) || !in_range(p->off_barrier, n * 4u, len) ||
        !in_range(p->off_p, tn * 8u, len) || !in_range(p->off_in, tn * 4u, len) || !in_range(p->off_sim, 25u * 8u, len) ||
        !in_range(p->off_cx, nc * 4u, len) || !in_range(p->off_cy, nc * 4u, len) || !in_range(p->off_cz, nc * 4u, len) ||
        !in_range(p->off_clevel, nc * 4u, len) || !in_range(p->off_ctype, nc * 4u, len)) {
        return -1;
    }
    /* every cell index the kernel can form for a block it decides must be inside the cache: x and z */
    int32_t gx0 = (p->x0 - 5) >> 4, gx1 = ((p->x0 + p->sx - 1) - 5) >> 4;
    int32_t gz0 = (p->z0 - 5) >> 4, gz1 = ((p->z0 + p->sz - 1) - 5) >> 4;
    if (gx0 < p->min_gx || gx1 + 1 > p->min_gx + p->gsx - 1 || gz0 < p->min_gz || gz1 + 1 > p->min_gz + p->gsz - 1) {
        return -1;
    }
    int32_t ytop = p->y0 + p->sy - 1;
    if (p->skip_above_y < ytop) {
        ytop = p->skip_above_y;
    }
    if (fdiv_i(p->y0 + 1, 12) - 1 < p->min_gy || fdiv_i(ytop + 1, 12) + 1 > p->min_gy + p->gsy - 1) {
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- the kernel */
void dp_aquifer_chunk(const struct dp_aquifer_params *p, const float *density, uint8_t *out)
{
    const uint8_t *base = (const uint8_t *)p;
    const int32_t *cxt = (const int32_t *)(base + p->off_cx), *cyt = (const int32_t *)(base + p->off_cy), *czt = (const int32_t *)(base + p->off_cz);
    const int32_t *clv = (const int32_t *)(base + p->off_clevel), *cty = (const int32_t *)(base + p->off_ctype);
    const int32_t *ytab = (const int32_t *)(base + p->off_ytab);
    const float *barrier = (const float *)(base + p->off_barrier);
    const double *ptab = (const double *)(base + p->off_p);
    const int32_t *intab = (const int32_t *)(base + p->off_in);
    const double *simt = (const double *)(base + p->off_sim);
    const int32_t ntab = 2 * p->kmax + 1;
    const int32_t sy = p->sy;

    /* Convert the small double LUTs once per chunk via pure-integer bit ops (0 FP64, 0 x87) */
    uint32_t simf_b[32] AL64;
    uint32_t pf_b[AQ_PF_CACHE_MAX] AL64;
    int pf_cached = 0;
    if (p->mode != 0) {
        const kv32_u64a *su = (const kv32_u64a *)simt;
        for (int i = 0; i < 25; i++) simf_b[i] = kv32_d64_to_f32_bits(su[i]);
        const uint32_t tn = (uint32_t)(2 * ntab);
        if (tn <= AQ_PF_CACHE_MAX) {
            const kv32_u64a *pu = (const kv32_u64a *)ptab;
            for (uint32_t i = 0; i < tn; i++) pf_b[i] = kv32_d64_to_f32_bits(pu[i]);
            pf_cached = 1;
        }
    }
    const float *simf = (const float *)simf_b;
    const float *pf = (const float *)pf_b;

    struct gp g;
    g.lava_level = C(p->lava_level);
    g.sea_level = C(p->sea_level);
    g.sea_type = C(p->sea_type);
    g.lava_below = C(p->lava_level < p->sea_level ? p->lava_level : p->sea_level);
    const v16i vzero = C(0), vone = C(1);

    for (int32_t z = 0; z < p->sz; z++) {
        for (int32_t x = 0; x < p->sx; x++) {
            const int32_t bx = p->x0 + x, bz = p->z0 + z;
            const int32_t gx = (bx - 5) >> 4, gz = (bz - 5) >> 4;
            for (int32_t g0 = 0; g0 < sy; g0 += 16) {
                const uint32_t i0 = (uint32_t)((x + z * p->sx) * sy + g0);
                const v16f f = *(const v16f *)(density + i0);
                const v16i y = C(p->y0 + g0) + vload_i(K_IOTA);
                kmask posd = k_lt_f((v16f)vzero, f); /* density > 0 */
                kmask rest = k_not(posd);
                v16i gcls = g_at(&g, y, y);
                v16i res = vzero, flag = vzero, unres = vzero;
                if (!k_any(rest)) {
                    /* all solid: class 0, no flag */
                } else if (p->mode == 0) {
                    res = sel_i(rest, gcls, vzero);
                } else {
                    kmask skip = k_and(rest, k_gt_i(y, C(p->skip_above_y)));
                    kmask glava = k_and(k_and(rest, k_not(skip)), k_eq_i(gcls, C(AQ_LAVA)));
                    kmask main_ = k_and(k_and(rest, k_not(skip)), k_not(glava));
                    res = sel_i(skip, gcls, res);
                    res = sel_i(glava, C(AQ_LAVA), res);
                    if (k_any(main_)) {
                        /* the 12 cells around, insertion into the 4 nearest, in the game's loop order */
                        const v16i gyl = vload_i(ytab + g0);
                        const int32_t csz = p->gsz * p->gsx;
                        v16i d0 = C(INT32_MAX), d1 = d0, d2 = d0, d3 = d0;
                        v16i k0 = vzero, k1 = vzero, k2 = vzero, k3 = vzero;
                        for (int32_t dx = 0; dx <= 1; dx++) {
                            for (int32_t dy = -1; dy <= 1; dy++) {
                                for (int32_t dz = 0; dz <= 1; dz++) {
                                    const int32_t a = (gz + dz - p->min_gz) * p->gsx + (gx + dx - p->min_gx);
                                    v16i ci = (gyl + C(dy)) * C(csz) + C(a);
                                    ci = vmin_i(vmax_i(ci, vzero), C(p->ncells - 1));
                                    v16i ex = gather_i(cxt, ci) - C(bx), ey = gather_i(cyt, ci) - y, ez = gather_i(czt, ci) - C(bz);
                                    v16i dist = ex * ex + ey * ey + ez * ez;
                                    kmask c0 = k_not(k_lt_i(d0, dist)), c1 = k_not(k_lt_i(d1, dist)), c2 = k_not(k_lt_i(d2, dist)), c3 = k_not(k_lt_i(d3, dist));
                                    v16i n3 = sel_i(c2, d2, sel_i(c3, dist, d3));
                                    v16i n2 = sel_i(c1, d1, sel_i(c2, dist, d2));
                                    v16i n1 = sel_i(c0, d0, sel_i(c1, dist, d1));
                                    v16i n0 = sel_i(c0, dist, d0);
                                    v16i m3 = sel_i(c2, k2, sel_i(c3, ci, k3));
                                    v16i m2 = sel_i(c1, k1, sel_i(c2, ci, k2));
                                    v16i m1 = sel_i(c0, k0, sel_i(c1, ci, k1));
                                    v16i m0 = sel_i(c0, ci, k0);
                                    d0 = n0; d1 = n1; d2 = n2; d3 = n3;
                                    k0 = m0; k1 = m1; k2 = m2; k3 = m3;
                                }
                            }
                        }
                        const v16i l1 = gather_i(clv, k0), l2 = gather_i(clv, k1), l3 = gather_i(clv, k2), l4 = gather_i(clv, k3);
                        const v16i t1 = gather_i(cty, k0), t2 = gather_i(cty, k1), t3 = gather_i(cty, k2), t4 = gather_i(cty, k3);
                        const v16i key1 = shl(l1, 2) + t1, key2 = shl(l2, 2) + t2, key3 = shl(l3, 2) + t3, key4 = shl(l4, 2) + t4;
                        const v16i i12 = d1 - d0, i13 = d2 - d0, i23 = d2 - d1, i14 = d3 - d0;
                        const v16i at1 = sel_i(k_lt_i(y, l1), t1, vone);
                        kmask ma = k_and(main_, k_ge_i(i12, C(SIM_POS)));
                        kmask notma = k_and(main_, k_not(ma));
                        v16i gcls_m1 = g_at(&g, y - vone, y - vone);
                        kmask mb = k_and(k_and(notma, k_eq_i(at1, C(AQ_WATER))), k_eq_i(gcls_m1, C(AQ_LAVA)));
                        kmask mc = k_and(notma, k_not(mb));
                        kmask nullc = k_lt_i(vone, vzero); /* all false */
                        v16i fl = vzero;
                        /* path A: sim12 <= 0 */
                        fl = sel_i(k_and(ma, k_and(k_le_i(i12, C(SIM_FLOW)), k_ne_i(key1, key2))), C(-1), fl);
                        /* path B: water above lava */
                        fl = sel_i(mb, C(-1), fl);
                        if (k_any(mc)) {
                            /* the three pressure candidates in pure 16-lane FP32 MVEX */
                            const v16f barr = *(const v16f *)(barrier + i0);
                            const v16i y2p1 = shl(y, 1) + vone;
                            kmask pos[3];
                            for (int c = 0; c < 3; c++) {
                                const v16i la = c == 2 ? l2 : l1, lb = c == 0 ? l2 : l3;
                                const v16i ta = c == 2 ? t2 : t1, tb = c == 0 ? t2 : t3;
                                /* similarity index of the second factor: cand 1 none (index 0 = 1.0), cand 2 sim13, cand 3 sim23 */
                                const v16i simb = c == 0 ? vzero : c == 1 ? i13 : i23;
                                const v16i a_ = sel_i(k_lt_i(y, la), ta, vone), b_ = sel_i(k_lt_i(y, lb), tb, vone);
                                kmask lw = k_and(k_eq_i(a_, C(AQ_LAVA)), k_eq_i(b_, C(AQ_WATER)));
                                kmask wl = k_and(k_eq_i(a_, C(AQ_WATER)), k_eq_i(b_, C(AQ_LAVA)));
                                kmask kind1 = k_or(lw, wl);
                                v16i dl = vabs_i(la - lb);
                                kmask kind2 = k_and(k_not(kind1), k_eq_i(dl, vzero));
                                v16i kind = sel_i(kind1, vone, sel_i(kind2, C(2), vzero));
                                v16i s = y2p1 - (la + lb);
                                v16i kq = dl - vabs_i(s);
                                kmask opos = k_gt_i(s, vzero);
                                v16i kv = sel_i(opos, kq, kq + C(6));
                                v16i ix = kv + C(p->kmax);
                                kmask oor = k_or(k_lt_i(ix, vzero), k_gt_i(ix, C(2 * p->kmax)));
                                ix = vmin_i(vmax_i(ix, vzero), C(2 * p->kmax));
                                v16i tidx = sel_i(opos, ix, ix + C(ntab));
                                v16i inr = gather_i(intab, tidx);
                                /* the first factor is sim12 for every candidate: index i12; candidate 1 has no second factor */
                                v16i sia = vmin_i(i12, C(24)), sib = vmin_i(vmax_i(simb, vzero), C(24));
                                pos[c] = cand16(f, barr, sia, sib, kind, tidx, inr, simf, pf, ptab, pf_cached);
                                /* which blocks need this candidate: path C, and for 2 and 3 the second similarity > 0 */
                                kmask need = c == 0 ? mc : k_and(mc, k_lt_i(simb, C(SIM_POS)));
                                unres = sel_i(k_and(need, k_and(oor, k_eq_i(kind, vzero))), C(AQ_UNRESOLVED), unres);
                            }
                            kmask n1 = pos[0];
                            kmask n2 = k_and(k_lt_i(i13, C(SIM_POS)), pos[1]);
                            kmask n3 = k_and(k_lt_i(i23, C(SIM_POS)), pos[2]);
                            nullc = k_and(mc, k_or(n1, k_or(n2, n3)));
                            kmask mcf = k_and(mc, k_not(nullc));
                            kmask bl1 = k_ne_i(key1, key2);
                            kmask bl2 = k_and(k_le_i(i23, C(SIM_FLOW)), k_ne_i(key2, key3));
                            kmask bl3 = k_and(k_le_i(i13, C(SIM_FLOW)), k_ne_i(key1, key3));
                            kmask bl4 = k_and(k_and(k_le_i(i13, C(SIM_FLOW)), k_le_i(i14, C(SIM_FLOW))), k_ne_i(key1, key4));
                            fl = sel_i(k_and(mcf, k_or(bl1, k_or(bl2, k_or(bl3, bl4)))), C(-1), fl);
                        }
                        res = sel_i(k_and(main_, k_not(nullc)), at1, res);
                        flag = sel_i(k_and(main_, k_not(nullc)), fl, flag);
                    }
                }
                st_u8_i(out + i0, res | sel_i(no0(flag), C(AQ_FLAG), vzero) | unres);
            }
        }
    }
}

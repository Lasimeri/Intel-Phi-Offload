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
static const int32_t K_EVEN[16] AL64 = {-1, 0, -1, 0, -1, 0, -1, 0, -1, 0, -1, 0, -1, 0, -1, 0};
static const int32_t K_ODD1[16] AL64 = {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1};
static const int32_t K_SWAP[16] AL64 = {1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14};
static const int32_t K_PAIR0[16] AL64 = {0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7};
static const int32_t K_PAIR1[16] AL64 = {8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15};
static const int32_t K_F2D0[16] AL64 = {0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23};
static const int32_t K_F2D1[16] AL64 = {8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31};
static const int32_t K_BLK[16] AL64 = {0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30};
static const double K_TWO[8] AL64 = {2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0};

#define SIM_POS 25   /* similarity > 0.0 exactly when (b - a) < 25 */
#define SIM_FLOW 44  /* similarity >= FLOWING_UPDATE_SIMULARITY = similarity(100, 144) exactly when (b - a) <= 44 */

static inline v16i vload_i(const int32_t *p) { return *(const v16i *)p; }
static inline v16i C(int32_t v) { int32_t t = v; return bc_i(&t); }
static inline v16i shl(v16i a, int n) { return (v16i)((v16u)a << n); }
static inline v16i shr(v16i a, int n) { return (v16i)((v16u)a >> n); }
static inline kmask k_gt_i(v16i a, v16i b) { return k_lt_i(b, a); }
static inline kmask k_ge_i(v16i a, v16i b) { return k_not(k_lt_i(a, b)); }
static inline kmask k_le_i(v16i a, v16i b) { return k_not(k_lt_i(b, a)); }
static inline kmask k_ne_i(v16i a, v16i b) { return k_not(k_eq_i(a, b)); }
static inline v16i vabs_i(v16i a) { return __builtin_elementwise_max(a, C(0) - a); }
static inline v16i vmin_i(v16i a, v16i b) { return __builtin_elementwise_min(a, b); }
static inline v16i vmax_i(v16i a, v16i b) { return __builtin_elementwise_max(a, b); }
static inline v16i yes(kmask m) { return sel_i(m, C(-1), C(0)); } /* a mask as 0 / -1 lanes */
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

/* ---------------------------------------------------------------- float <-> double bits, and the double test */
/* (double)f for 16 floats into two pair-layout vectors (lane 2j, 2j+1 = low, high dword of double j of that half).
 * A NaN becomes -infinity (every use is "x > 0", false for NaN and for -inf alike); a float denormal becomes a
 * signed zero (the card's float unit flushes it as well; see the notes). */
static inline void f2d(v16f f, v16i *h0, v16i *h1)
{
    int32_t tmp[32] AL64;
    v16i b = (v16i)f;
    v16i sign = b & C(I32(0x80000000u));
    v16i mag = b & C(0x7fffffff);
    v16i e = shr(mag, 23);
    v16i m = mag & C(0x7fffff);
    kmask e255 = k_eq_i(e, C(255));
    kmask isnan = k_and(e255, k_ne_i(m, C(0)));
    kmask z = k_eq_i(e, C(0));
    v16i off = sel_i(e255, C(0x70000000), C(0x38000000));
    v16i hi = sign | (shr(mag, 3) + off);
    v16i lo = shl(mag & C(7), 29);
    hi = sel_i(z, sign, hi);
    lo = sel_i(z, C(0), lo);
    hi = sel_i(isnan, C(I32(0xFFF00000u)), hi);
    lo = sel_i(isnan, C(0), lo);
    *(v16i *)(tmp) = lo;
    *(v16i *)(tmp + 16) = hi;
    *h0 = gather_i(tmp, vload_i(K_F2D0));
    *h1 = gather_i(tmp, vload_i(K_F2D1));
}

/* x > 0.0 for the 8 doubles of one pair-layout vector, the answer as 0 / -1 lanes in pair layout */
static inline v16i dpos_pair(v16i u)
{
    int32_t tmp[16] AL64;
    *(v16i *)tmp = u;
    v16i u2 = gather_i(tmp, vload_i(K_SWAP));
    kmask ev = no0(vload_i(K_EVEN));
    v16i lo = sel_i(ev, u, u2);
    v16i hi = sel_i(ev, u2, u);
    kmask nz = k_ne_i(shl(hi, 1) | lo, C(0));
    kmask sg = k_not(k_lt_i(hi, C(0)));
    return yes(k_and(sg, nz));
}

/* the two halves' pair-layout answers to block order: 0 / -1 lanes, lane j = block j */
static inline v16i dpos_block(v16i a0, v16i a1)
{
    int32_t tmp[32] AL64;
    *(v16i *)(tmp) = dpos_pair(a0);
    *(v16i *)(tmp + 16) = dpos_pair(a1);
    return gather_i(tmp, vload_i(K_BLK));
}

/* a block-order int vector into the pair layout of half h */
static inline v16i to_pair(v16i w, int h)
{
    int32_t tmp[16] AL64;
    *(v16i *)tmp = w;
    return gather_i(tmp, vload_i(h ? K_PAIR1 : K_PAIR0));
}

/* a table of doubles at an index given in pair layout */
static inline v8d dtab(const double *t, v16i pidx)
{
    return (v8d)gather_i((const int32_t *)t, shl(pidx, 1) + vload_i(K_ODD1));
}

/* One candidate of the pressure test, one half: x = density + (sim_a * sim_b) * P, as the bits of a v8d.
 * kind: 0 P = 2.0 * (barrier_in_range + p), 1 P = 2.0 (lava against water), 2 P = 0.0 (equal levels). */
static inline v16i cand_half(int h, v8d dd, v8d bb, v16i sa, v16i sb, v16i kind, v16i tidx, v16i inr, const double *simt, const double *pt)
{
    v16i psa = to_pair(sa, h), psb = to_pair(sb, h), pk = to_pair(kind, h), pt_ = to_pair(tidx, h), pin = to_pair(inr, h);
    v8d s = dtab(simt, psa) * dtab(simt, psb);
    v8d pv = dtab(pt, pt_);
    v16i bsel = sel_i(no0(pin), (v16i)bb, C(0));
    v8d two = *(const v8d *)K_TWO;
    v8d p = two * ((v8d)bsel + pv);
    v16i pb = (v16i)p;
    pb = sel_i(k_eq_i(pk, C(1)), (v16i)two, pb);
    pb = sel_i(k_eq_i(pk, C(2)), C(0), pb);
    v8d x = dd + s * (v8d)pb;
    return (v16i)x;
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
                            /* the three pressure candidates */
                            const v16f barr = *(const v16f *)(barrier + i0);
                            v16i dd0, dd1, bb0, bb1;
                            f2d(f, &dd0, &dd1);
                            f2d(barr, &bb0, &bb1);
                            const v16i y2p1 = shl(y, 1) + vone;
                            v16i pos[3];
                            for (int c = 0; c < 3; c++) {
                                const v16i la = c == 2 ? l2 : l1, lb = c == 0 ? l2 : l3;
                                const v16i ta = c == 2 ? t2 : t1, tb = c == 0 ? t2 : t3;
                                const v16i sa = c == 0 ? i12 : c == 1 ? i13 : i23;
                                /* similarity index of the second factor: cand 1 none (index 0 = 1.0), cand 2 sim13, cand 3 sim23 */
                                const v16i simb = c == 0 ? vzero : c == 1 ? i13 : i23;
                                (void)sa;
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
                                v16i xs0 = cand_half(0, (v8d)dd0, (v8d)bb0, sia, sib, kind, tidx, inr, simt, ptab);
                                v16i xs1 = cand_half(1, (v8d)dd1, (v8d)bb1, sia, sib, kind, tidx, inr, simt, ptab);
                                pos[c] = dpos_block(xs0, xs1);
                                /* which blocks need this candidate: path C, and for 2 and 3 the second similarity > 0 */
                                kmask need = c == 0 ? mc : k_and(mc, k_lt_i(simb, C(SIM_POS)));
                                unres = sel_i(k_and(need, k_and(oor, k_eq_i(kind, vzero))), C(AQ_UNRESOLVED), unres);
                            }
                            kmask n1 = no0(pos[0]);
                            kmask n2 = k_and(k_lt_i(i13, C(SIM_POS)), no0(pos[1]));
                            kmask n3 = k_and(k_lt_i(i23, C(SIM_POS)), no0(pos[2]));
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
                int32_t outv[16] AL64;
                *(v16i *)outv = res | sel_i(no0(flag), C(AQ_FLAG), vzero) | unres;
                for (int l = 0; l < 16; l++) {
                    out[i0 + (uint32_t)l] = (uint8_t)outv[l];
                }
            }
        }
    }
}

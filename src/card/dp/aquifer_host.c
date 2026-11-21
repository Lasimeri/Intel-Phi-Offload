/* aquifer_host.c: the HOST-ONLY half of the aquifer front: the position hash (Mth.getSeed, the xoroshiro and legacy
 * random sources), the per-cell fluid status (scalar double: no card form, see docs/fronts/aquifer.md) and the scalar
 * reference of the whole per-block decision. Every function follows the bytecode of
 * Aquifer$NoiseBasedAquifer in the order of its operations. Built for the host only. */
#include <stdint.h>
#include <string.h>
#include "aquifer.h"

#ifdef KNCV_CARD
#error "aquifer_host.c is host only: it holds scalar double arithmetic"
#endif

/* ---------------------------------------------------------------- Java integer helpers */
static int32_t floordiv(int32_t a, int32_t b)
{
    int32_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        q--;
    }
    return q;
}

static int32_t d2i(double d)
{
    if (d != d) {
        return 0;
    }
    if (d >= 2147483647.0) {
        return INT32_MAX;
    }
    if (d <= -2147483648.0) {
        return INT32_MIN;
    }
    return (int32_t)d;
}

static double jfloor(double d)
{
    if (d != d || d >= 4503599627370496.0 || d <= -4503599627370496.0) {
        return d;
    }
    double t = (double)(int64_t)d;
    return t > d ? t - 1.0 : t;
}

static int32_t iabs(int32_t a) { return a < 0 ? (int32_t)(0u - (uint32_t)a) : a; }

static double sbclamp(double x, double lo, double hi) /* Mth.clamp(D,D,D) */
{
    if (x < lo) {
        return lo;
    }
    return (x != x || x < hi) ? x : hi;
}

static double jlerp(double t, double a, double b) { return a + t * (b - a); }
static double jmap(double x, double a, double b, double c, double d) { return jlerp((x - a) / (b - a), c, d); }
static double jclampedlerp(double t, double a, double b) { return t < 0.0 ? a : t > 1.0 ? b : jlerp(t, a, b); }
static double jclampedmap(double x, double a, double b, double c, double d) { return jclampedlerp((x - a) / (b - a), c, d); }

/* ---------------------------------------------------------------- the position hash */
static int64_t mth_getseed(int32_t x, int32_t y, int32_t z)
{
    uint64_t l = (uint64_t)(int64_t)(int32_t)((uint32_t)x * 3129871u) ^ ((uint64_t)(int64_t)z * 116129781ull) ^ (uint64_t)(int64_t)y;
    l = l * l * 42317861ull + l * 11ull;
    return (int64_t)l >> 16;
}

struct xoro {
    uint64_t lo, hi;
};

static uint64_t rotl64(uint64_t v, int n) { return (v << n) | (v >> (64 - n)); }

static uint64_t xoro_next(struct xoro *r)
{
    uint64_t lo = r->lo, hi = r->hi;
    uint64_t res = rotl64(lo + hi, 17) + lo;
    hi ^= lo;
    r->lo = rotl64(lo, 49) ^ hi ^ (hi << 21);
    r->hi = rotl64(hi, 28);
    return res;
}

static int32_t xoro_nextint(struct xoro *r, int32_t bound)
{
    uint64_t m = (uint64_t)(uint32_t)xoro_next(r) * (uint64_t)bound;
    uint64_t low = m & 0xFFFFFFFFull;
    if (low < (uint64_t)bound) {
        uint32_t th = (0u - (uint32_t)bound) % (uint32_t)bound; /* Integer.remainderUnsigned(~bound + 1, bound) */
        while (low < th) {
            m = (uint64_t)(uint32_t)xoro_next(r) * (uint64_t)bound;
            low = m & 0xFFFFFFFFull;
        }
    }
    return (int32_t)(m >> 32);
}

static int32_t legacy_next(uint64_t *s, int bits)
{
    *s = (*s * 25214903917ull + 11ull) & 0xFFFFFFFFFFFFull;
    return (int32_t)(*s >> (48 - bits));
}

static int32_t legacy_nextint(uint64_t *s, int32_t bound)
{
    if ((bound & (bound - 1)) == 0) {
        return (int32_t)(((int64_t)bound * (int64_t)legacy_next(s, 31)) >> 31);
    }
    for (;;) {
        int32_t bits = legacy_next(s, 31);
        int32_t val = bits % bound;
        if ((int32_t)((uint32_t)bits - (uint32_t)val + (uint32_t)(bound - 1)) >= 0) {
            return val;
        }
    }
}

void dp_aquifer_center(const struct dp_aquifer_params *p, int32_t gx, int32_t gy, int32_t gz, int32_t *cx, int32_t *cy, int32_t *cz)
{
    int32_t rx, ry, rz;
    int64_t seed = mth_getseed(gx, gy, gz);
    if (p->rand_mode == 0) {
        struct xoro r;
        r.lo = (uint64_t)seed ^ (uint64_t)p->seed_lo;
        r.hi = (uint64_t)p->seed_hi;
        if ((r.lo | r.hi) == 0) {
            r.lo = 0x9E3779B97F4A7C15ull; /* -7046029254386353131 */
            r.hi = 0x6A09E667F3BCC909ull; /* 7640891576956012809 */
        }
        rx = xoro_nextint(&r, 10);
        ry = xoro_nextint(&r, 9);
        rz = xoro_nextint(&r, 10);
    } else {
        uint64_t s = ((uint64_t)seed ^ (uint64_t)p->seed_lo ^ 25214903917ull) & 0xFFFFFFFFFFFFull;
        rx = legacy_nextint(&s, 10);
        ry = legacy_nextint(&s, 9);
        rz = legacy_nextint(&s, 10);
    }
    int32_t x = (int32_t)(((uint32_t)gx << 4) + (uint32_t)rx);
    int32_t y = gy * 12 + ry;
    int32_t z = (int32_t)(((uint32_t)gz << 4) + (uint32_t)rz);
    /* BlockPos.asLong then getX/getY/getZ: 26 bit x and z, 12 bit y, sign extended */
    *cx = (int32_t)((int64_t)((uint64_t)(int64_t)x << 38) >> 38);
    *cy = (int32_t)((int64_t)((uint64_t)(int64_t)y << 52) >> 52);
    *cz = (int32_t)((int64_t)((uint64_t)(int64_t)z << 38) >> 38);
}

/* ---------------------------------------------------------------- the global fluid picker */
static void global_status(const struct dp_aquifer_params *p, int32_t y, int32_t *level, int32_t *type)
{
    int32_t m = p->lava_level < p->sea_level ? p->lava_level : p->sea_level;
    if (y < m) {
        *level = p->lava_level;
        *type = AQ_LAVA;
    } else {
        *level = p->sea_level;
        *type = p->sea_type;
    }
}

static int32_t global_at(const struct dp_aquifer_params *p, int32_t y, int32_t at_y) /* computeFluid(.., y, ..).at(at_y) */
{
    int32_t l, t;
    global_status(p, y, &l, &t);
    return at_y < l ? t : AQ_AIR;
}

/* ---------------------------------------------------------------- stage 2: the cells */
static const int32_t SURF_OFF[13][2] = {{0, 0}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {-3, 0}, {-2, 0}, {-1, 0}, {1, 0}, {-2, 1}, {-1, 1}, {0, 1}, {1, 1}};

static int32_t compute_surface_level(const struct dp_aquifer_params *p, const struct dp_aquifer_cell *c, int32_t gl, int32_t min_surf, int bl)
{
    double d7, d9;
    if ((double)c->excl > 0.0) {
        d7 = -1.0;
        d9 = -1.0;
    } else {
        int32_t i11 = (int32_t)((uint32_t)min_surf + 8u) - c->cy;
        double d13 = bl ? jclampedmap((double)i11, 0.0, 64.0, 1.0, 0.0) : 0.0;
        double d15 = sbclamp((double)c->flood, -1.0, 1.0);
        double d17 = jmap(d13, 1.0, 0.0, -0.3, 0.8);
        double d19 = jmap(d13, 1.0, 0.0, -0.8, 0.4);
        d7 = d15 - d19;
        d9 = d15 - d17;
    }
    if (d9 > 0.0) {
        return gl;
    }
    if (d7 > 0.0) {
        int32_t gy = floordiv(c->cy, 40);
        int32_t i10 = gy * 40 + 20;
        double d12 = (double)(c->spread * 10.0f);
        int32_t i14 = d2i(jfloor(d12 / 3.0)) * 3;
        int32_t i15 = (int32_t)((uint32_t)i10 + (uint32_t)i14);
        return min_surf < i15 ? min_surf : i15;
    }
    return p->way_below_min_y;
}

int dp_aquifer_prepare(void *params)
{
    struct dp_aquifer_params *p = (struct dp_aquifer_params *)params;
    uint8_t *base = (uint8_t *)params;
    struct dp_aquifer_cell *cells = (struct dp_aquifer_cell *)(base + p->off_cells);
    int32_t *cx = (int32_t *)(base + p->off_cx), *cy = (int32_t *)(base + p->off_cy), *cz = (int32_t *)(base + p->off_cz);
    int32_t *cl = (int32_t *)(base + p->off_clevel), *ct = (int32_t *)(base + p->off_ctype);
    int32_t *ytab = (int32_t *)(base + p->off_ytab);
    for (int32_t i = 0; i < p->sy; i++) {
        ytab[i] = floordiv(p->y0 + i + 1, 12) - p->min_gy;
    }
    if (p->mode == 0) {
        return 0;
    }
    for (int32_t gy = 0; gy < p->gsy; gy++) {
        for (int32_t gz = 0; gz < p->gsz; gz++) {
            for (int32_t gx = 0; gx < p->gsx; gx++) {
                int32_t idx = (gy * p->gsz + gz) * p->gsx + gx;
                struct dp_aquifer_cell *c = &cells[idx];
                dp_aquifer_center(p, p->min_gx + gx, p->min_gy + gy, p->min_gz + gz, &c->cx, &c->cy, &c->cz);
                int32_t gl, gt;
                global_status(p, c->cy, &gl, &gt);
                int32_t min_surf = INT32_MAX;
                int32_t i6 = c->cy + 12, i7 = c->cy - 12;
                int bl8 = 0, done = 0;
                int32_t lvl = 0, typ = 0;
                for (int k = 0; k < 13 && !done; k++) {
                    int32_t surf = c->surf[k];
                    int32_t adj = (int32_t)((uint32_t)surf + 8u);
                    int b17 = SURF_OFF[k][0] == 0 && SURF_OFF[k][1] == 0;
                    if (b17 && i7 > adj) {
                        lvl = gl;
                        typ = gt;
                        done = 1;
                        break;
                    }
                    int b18 = i6 > adj;
                    if (b18 || b17) {
                        int32_t gat;
                        int32_t gll, gtt;
                        global_status(p, adj, &gll, &gtt);
                        gat = adj < gll ? gtt : AQ_AIR;
                        if (gat != AQ_AIR) {
                            if (b17) {
                                bl8 = 1;
                            }
                            if (b18) {
                                lvl = gll;
                                typ = gtt;
                                done = 1;
                                break;
                            }
                        }
                    }
                    if (surf < min_surf) {
                        min_surf = surf;
                    }
                }
                if (!done) {
                    lvl = compute_surface_level(p, c, gl, min_surf, bl8);
                    typ = gt;
                    if (lvl <= -10 && lvl != p->way_below_min_y && gt != AQ_LAVA) {
                        double d12 = (double)c->lava;
                        if ((d12 < 0.0 ? -d12 : d12) > 0.3) {
                            typ = AQ_LAVA;
                        }
                    }
                }
                if (typ < AQ_AIR || typ > AQ_LAVA) {
                    return -1;
                }
                c->level = lvl;
                c->type = typ;
                cx[idx] = c->cx;
                cy[idx] = c->cy;
                cz[idx] = c->cz;
                cl[idx] = lvl;
                ct[idx] = typ;
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- stage 3 reference */
static double similarity(int32_t a, int32_t b) { return 1.0 - (double)(int32_t)((uint32_t)b - (uint32_t)a) / 25.0; }

static double pressure(int32_t y, double *mut, float barrier, int32_t la, int32_t ta, int32_t lb, int32_t tb)
{
    int32_t a = y < la ? ta : AQ_AIR, b = y < lb ? tb : AQ_AIR;
    if ((a == AQ_LAVA && b == AQ_WATER) || (a == AQ_WATER && b == AQ_LAVA)) {
        return 2.0;
    }
    int32_t d = iabs((int32_t)((uint32_t)la - (uint32_t)lb));
    if (d == 0) {
        return 0.0;
    }
    double half = 0.5 * (double)(int32_t)((uint32_t)la + (uint32_t)lb);
    double o = (double)y + 0.5 - half;
    double hd = (double)d / 2.0;
    double q = hd - (o < 0.0 ? -o : o);
    double pv, v;
    if (o > 0.0) {
        v = 0.0 + q;
        pv = v > 0.0 ? v / 1.5 : v / 2.5;
    } else {
        v = 3.0 + q;
        pv = v > 0.0 ? v / 3.0 : v / 10.0;
    }
    double bv;
    if (pv < -2.0 || pv > 2.0) {
        bv = 0.0;
    } else {
        if (*mut != *mut) {
            *mut = (double)barrier;
        }
        bv = *mut;
    }
    return 2.0 * (bv + pv);
}

static uint8_t decide(const struct dp_aquifer_params *p, const struct dp_aquifer_cell *cells, int32_t x, int32_t y, int32_t z, float dens, float barrier)
{
    double dd = (double)dens;
    if (dd > 0.0) {
        return AQ_DEFAULT;
    }
    int32_t gat = global_at(p, y, y);
    if (p->mode == 0) {
        return (uint8_t)gat;
    }
    if (y > p->skip_above_y) {
        return (uint8_t)gat;
    }
    if (gat == AQ_LAVA) {
        return AQ_LAVA;
    }
    int32_t gx = (x - 5) >> 4, gy = floordiv(y + 1, 12), gz = (z - 5) >> 4;
    int32_t d[4] = {INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX};
    int32_t ix[4] = {0, 0, 0, 0};
    for (int32_t dx = 0; dx <= 1; dx++) {
        for (int32_t dy = -1; dy <= 1; dy++) {
            for (int32_t dz = 0; dz <= 1; dz++) {
                int32_t ci = ((gy + dy - p->min_gy) * p->gsz + (gz + dz - p->min_gz)) * p->gsx + (gx + dx - p->min_gx);
                const struct dp_aquifer_cell *c = &cells[ci];
                int32_t ex = c->cx - x, ey = c->cy - y, ez = c->cz - z;
                int32_t dist = (int32_t)((uint32_t)ex * (uint32_t)ex + (uint32_t)ey * (uint32_t)ey + (uint32_t)ez * (uint32_t)ez);
                if (d[0] >= dist) {
                    d[3] = d[2]; d[2] = d[1]; d[1] = d[0]; d[0] = dist;
                    ix[3] = ix[2]; ix[2] = ix[1]; ix[1] = ix[0]; ix[0] = ci;
                } else if (d[1] >= dist) {
                    d[3] = d[2]; d[2] = d[1]; d[1] = dist;
                    ix[3] = ix[2]; ix[2] = ix[1]; ix[1] = ci;
                } else if (d[2] >= dist) {
                    d[3] = d[2]; d[2] = dist;
                    ix[3] = ix[2]; ix[2] = ci;
                } else if (d[3] >= dist) {
                    d[3] = dist;
                    ix[3] = ci;
                }
            }
        }
    }
    const struct dp_aquifer_cell *s1 = &cells[ix[0]], *s2 = &cells[ix[1]], *s3 = &cells[ix[2]], *s4 = &cells[ix[3]];
#define SAME(a, b) ((a)->level == (b)->level && (a)->type == (b)->type)
    double sim12 = similarity(d[0], d[1]);
    double flowing = similarity(100, 144);
    int32_t at1 = y < s1->level ? s1->type : AQ_AIR;
    if (sim12 <= 0.0) {
        int flag = 0;
        if (sim12 >= flowing) {
            flag = !SAME(s1, s2);
        }
        return (uint8_t)(at1 | (flag ? AQ_FLAG : 0));
    }
    if (at1 == AQ_WATER && global_at(p, y - 1, y - 1) == AQ_LAVA) {
        return (uint8_t)(at1 | AQ_FLAG);
    }
    double mut = __builtin_nan("");
    double pr12 = sim12 * pressure(y, &mut, barrier, s1->level, s1->type, s2->level, s2->type);
    if (dd + pr12 > 0.0) {
        return AQ_DEFAULT;
    }
    double sim13 = similarity(d[0], d[2]);
    if (sim13 > 0.0) {
        double pr13 = sim12 * sim13 * pressure(y, &mut, barrier, s1->level, s1->type, s3->level, s3->type);
        if (dd + pr13 > 0.0) {
            return AQ_DEFAULT;
        }
    }
    double sim23 = similarity(d[1], d[2]);
    if (sim23 > 0.0) {
        double pr23 = sim12 * sim23 * pressure(y, &mut, barrier, s2->level, s2->type, s3->level, s3->type);
        if (dd + pr23 > 0.0) {
            return AQ_DEFAULT;
        }
    }
    int bl1 = !SAME(s1, s2);
    int bl2 = sim23 >= flowing && !SAME(s2, s3);
    int bl3 = sim13 >= flowing && !SAME(s1, s3);
    int flag;
    if (bl1 || bl2 || bl3) {
        flag = 1;
    } else {
        flag = sim13 >= flowing && similarity(d[0], d[3]) >= flowing && !SAME(s1, s4);
    }
#undef SAME
    return (uint8_t)(at1 | (flag ? AQ_FLAG : 0));
}

void dp_aquifer_chunk_ref(const struct dp_aquifer_params *p, const float *density, uint8_t *out)
{
    const uint8_t *base = (const uint8_t *)p;
    const struct dp_aquifer_cell *cells = (const struct dp_aquifer_cell *)(base + p->off_cells);
    const float *barrier = (const float *)(base + p->off_barrier);
    for (int32_t z = 0; z < p->sz; z++) {
        for (int32_t x = 0; x < p->sx; x++) {
            for (int32_t y = p->sy - 1; y >= 0; y--) {
                uint32_t i = (uint32_t)(y + (x + z * p->sx) * p->sy);
                out[i] = decide(p, cells, p->x0 + x, p->y0 + y, p->z0 + z, density[i], p->mode ? barrier[i] : 0.0f);
            }
        }
    }
}

/* surface.c: the reference evaluator of the surface stage. One source for the host (clang) and the card (-DKNCV_CARD).
 * Decode notes: docs/fronts/surface.md. Contract and layout: surface.h.
 *
 * INTEGER CODE everywhere except two places:
 *   zoom_biome()      float64 on v8d lanes (+ - * only, no compare: the minimum is taken on the unsigned bit patterns of the
 *                     non-negative sums); in both builds.
 *   host_eroded(), host_frozen()   HOST ONLY (not compiled for the card): scalar double code with floor, ceil, a double compare.
 * On the card a column whose first biome is eroded badlands or frozen ocean stops the run with DPS_E_HOST_ONLY. */
#include <stddef.h>
#include "kncv.h"
#include "surface.h"

#ifndef KNCV_CARD
#include <math.h>
#endif

typedef uint64_t u64;
typedef int64_t i64;
typedef uint32_t u32;
typedef uint8_t u8;

#define NO_WATER (-2147483647 - 1)
#define MAXI 2147483647

struct S {
    const int32_t *P, *C;
    const u8 *pb, *cb;
    const struct dps_node *nodes;
    const u8 *classes;
    uint16_t *blocks;
    int32_t hm[256];
    int minY, maxY, H, nstates;
    int x, z, col, y, above, below, water, gx, gz;
    int biome;
    int err;
    struct dps_stats *st;
};

static inline const void *ptp(const struct S *s, int slot) { return s->pb + (u32)s->P[slot]; }
static inline const void *ptc(const struct S *s, int slot) { return s->cb + (u32)s->C[slot]; }

/* ------------------------------------------------------------------ blocks, heightmap */
static inline unsigned cls(const struct S *s, unsigned id) { return id < (unsigned)s->nstates ? s->classes[id] : 0u; }
#define F_AIR 1u
#define F_FLUID 2u
#define F_DEFAULT 4u
#define F_WATER 8u

static inline int get_block(const struct S *s, int y)
{
    if (y < s->minY || y > s->maxY) return s->P[DPS_P_AIR_ID];
    return s->blocks[s->col * s->H + (y - s->minY)];
}
static inline int is_stone(const struct S *s, int id) { return (cls(s, (unsigned)id) & (F_AIR | F_FLUID)) == 0; }

/* Heightmap.update for WORLD_SURFACE_WG (predicate: not air), after the block at y was replaced by id */
static void hm_update(struct S *s, int y, int id)
{
    int first = s->hm[s->col];
    if (y <= first - 2) return;
    if ((cls(s, (unsigned)id) & F_AIR) == 0) {
        if (y >= first) s->hm[s->col] = y + 1;
    } else if (first - 1 == y) {
        for (int yy = y - 1; yy >= s->minY; yy--) {
            if ((cls(s, s->blocks[s->col * s->H + (yy - s->minY)]) & F_AIR) == 0) { s->hm[s->col] = yy + 1; return; }
        }
        s->hm[s->col] = s->minY;
    }
}
static void set_block(struct S *s, int y, int id)
{
    if (y < s->minY || y > s->maxY) return;
    s->blocks[s->col * s->H + (y - s->minY)] = (uint16_t)id;
    hm_update(s, y, id);
}

/* ------------------------------------------------------------------ Xoroshiro128++ positional random */
struct rng { u64 lo, hi; };
static inline u64 rotl64(u64 v, int k) { return (v << k) | (v >> (64 - k)); }
static inline u64 next_long(struct rng *r)
{
    u64 s0 = r->lo, s1 = r->hi;
    u64 res = rotl64(s0 + s1, 17) + s0;
    s1 ^= s0;
    r->lo = rotl64(s0, 49) ^ s1 ^ (s1 << 21);
    r->hi = rotl64(s1, 28);
    return res;
}
static inline i64 mth_get_seed(int x, int y, int z)
{
    i64 l = (i64)(int32_t)((u32)x * 3129871u) ^ ((i64)z * 116129781LL) ^ (i64)y;
    l = (i64)((u64)l * (u64)l * 42317861ULL + (u64)l * 11ULL);
    return l >> 16;
}
static void rng_at(const struct S *s, int fact, int x, int y, int z, struct rng *r)
{
    const u64 *f = (const u64 *)ptp(s, DPS_P_FACT_OFF) + 2 * fact;
    r->lo = (u64)mth_get_seed(x, y, z) ^ f[0];
    r->hi = f[1];
    if ((r->lo | r->hi) == 0) { r->lo = 0x9E3779B97F4A7C15ULL; r->hi = 0x6A09E667F3BCC909ULL; } /* -7046029254386353131, 7640891576956012809 */
}
static inline u32 next24(struct rng *r) { return (u32)(next_long(r) >> 40); } /* nextFloat() == next24 * 2^-24 exactly */

/* ------------------------------------------------------------------ BiomeManager.getBiome, float64 on 8 lanes */
static inline u64 lcg(u64 seed, i64 add) { return seed * (seed * 6364136223846793005ULL + 1442695040888963407ULL) + (u64)add; }

static int zoom_biome(struct S *s, int x, int y, int z)
{
    s->st->zoom_calls++;
    int i = x - 2, j = y - 2, k = z - 2;
    int ix = i >> 2, iy = j >> 2, iz = k >> 2;
    const u64 *frac = (const u64 *)ptp(s, DPS_P_FRAC_OFF);
    const u64 *fid = (const u64 *)ptp(s, DPS_P_FIDDLE_OFF);
    u64 seed = (u64)(u32)s->P[DPS_P_ZSEED_LO] | ((u64)(u32)s->P[DPS_P_ZSEED_HI] << 32);
    union lanes { u64 u[8]; v8d v; } dx, dy, dz, fx, fy, fz, out; /* the union keeps the integer and the float64 view of one object legal */
    for (int n = 0; n < 8; n++) {
        int bx = (n & 4) != 0, by = (n & 2) != 0, bz = (n & 1) != 0;
        int cx = ix + bx, cy = iy + by, cz = iz + bz;
        dx.u[n] = frac[(i & 3) + 4 * bx];
        dy.u[n] = frac[(j & 3) + 4 * by];
        dz.u[n] = frac[(k & 3) + 4 * bz];
        u64 l = seed;
        l = lcg(l, cx); l = lcg(l, cy); l = lcg(l, cz);
        l = lcg(l, cx); l = lcg(l, cy); l = lcg(l, cz);
        fx.u[n] = fid[(u32)(l >> 24) & 1023u];
        l = lcg(l, (i64)seed);
        fy.u[n] = fid[(u32)(l >> 24) & 1023u];
        l = lcg(l, (i64)seed);
        fz.u[n] = fid[(u32)(l >> 24) & 1023u];
    }
    v8d tz = dz.v + fz.v;
    v8d ty = dy.v + fy.v;
    v8d tx = dx.v + fx.v;
    v8d sum = tz * tz;
    sum = sum + ty * ty;
    sum = sum + tx * tx;
    out.v = sum;
    int best = 0;
    u64 bestbits = 0x7FF0000000000000ULL; /* +Infinity */
    for (int n = 0; n < 8; n++) {
        if (out.u[n] < bestbits) { best = n; bestbits = out.u[n]; }
    }
    int qx = ix + ((best & 4) != 0) - s->C[DPS_C_QX0];
    int qy = iy + ((best & 2) != 0) - s->C[DPS_C_QY0];
    int qz = iz + ((best & 1) != 0) - s->C[DPS_C_QZ0];
    if ((unsigned)qx >= (unsigned)s->C[DPS_C_NQX] || (unsigned)qy >= (unsigned)s->C[DPS_C_NQY] || (unsigned)qz >= (unsigned)s->C[DPS_C_NQZ]) {
        if (!s->err) s->err = DPS_E_BIOME_GRID;
        return 0;
    }
    return ((const u8 *)ptc(s, DPS_C_BIOMES_OFF))[(qz * s->C[DPS_C_NQX] + qx) * s->C[DPS_C_NQY] + qy];
}

static int biome_here(struct S *s)
{
    if (s->biome < 0) s->biome = zoom_biome(s, s->x, s->y, s->z);
    return s->biome;
}

/* ------------------------------------------------------------------ conditions and rules */
static int eval_rule(struct S *s, int idx);

static int eval_cond(struct S *s, int idx)
{
    const struct dps_node *n = &s->nodes[idx];
    s->st->nodes_visited++;
    int surf = ((const int32_t *)ptc(s, DPS_C_DEPTH_OFF))[s->col];
    switch (n->op) {
    case DPS_K_NOT: return !eval_cond(s, idx + 1);
    case DPS_K_BIOME: {
        int b = biome_here(s);
        const u32 *set = (const u32 *)ptp(s, DPS_P_SETS_OFF) + 4 * n->a;
        return (set[(b >> 5) & 3] >> (b & 31)) & 1u;
    }
    case DPS_K_HOLE: return surf <= 0;
    case DPS_K_STEEP: return s->gx <= -4 || s->gz >= 4;
    case DPS_K_ABOVE: return s->y >= ((const int32_t *)ptc(s, DPS_C_MINSURF_OFF))[s->col];
    case DPS_K_STONE: {
        int depth = n->d ? s->below : s->above;
        int sd = n->b ? surf : 0;
        int sec = n->c < 0 ? 0 : ((const int32_t *)ptc(s, DPS_C_SEC_OFF))[n->c * 256 + s->col];
        return depth <= 1 + n->a + sd + sec;
    }
    case DPS_K_WATER:
        if (s->water == NO_WATER) return 1;
        return s->y + (n->c ? s->above : 0) >= s->water + n->a + surf * n->b;
    case DPS_K_Y: return s->y + (n->c ? s->above : 0) >= n->a + surf * n->b;
    case DPS_K_VGRAD: {
        const struct dps_vgrad *g = (const struct dps_vgrad *)ptp(s, DPS_P_VG_OFF) + n->a;
        if (s->y <= g->true_at) return 1;
        if (s->y >= g->false_at) return 0;
        struct rng r;
        rng_at(s, g->fact, s->x, s->y, s->z, &r);
        const int32_t *thr = (const int32_t *)(s->pb + (u32)g->thr_off);
        return (int32_t)next24(&r) < thr[s->y - g->true_at - 1];
    }
    case DPS_K_N2: return ((const u8 *)ptc(s, DPS_C_N2D_OFF))[n->a * 256 + s->col];
    case DPS_K_N3: {
        if (s->C[DPS_C_N3D_OFF] == 0) { if (!s->err) s->err = DPS_E_NO_3D; return 0; }
        return ((const u8 *)ptc(s, DPS_C_N3D_OFF))[(size_t)n->a * 256u * (size_t)s->H + (size_t)s->col * (size_t)s->H + (size_t)(s->y - s->minY)];
    }
    default: if (!s->err) s->err = DPS_E_BAD; return 0;
    }
}

static int eval_rule(struct S *s, int idx)
{
    const struct dps_node *n = &s->nodes[idx];
    s->st->nodes_visited++;
    switch (n->op) {
    case DPS_R_SEQ: {
        int child = idx + 1;
        for (int k = 0; k < n->a; k++) {
            int r = eval_rule(s, child);
            if (r >= 0) return r;
            child += s->nodes[child].size;
        }
        return -1;
    }
    case DPS_R_COND: {
        if (!eval_cond(s, idx + 1)) return -1;
        return eval_rule(s, idx + 1 + s->nodes[idx + 1].size);
    }
    case DPS_R_BLOCK: return n->a;
    case DPS_R_BANDS: {
        int nb = s->P[DPS_P_NBANDS];
        int off = ((const int32_t *)ptc(s, DPS_C_BAND_OFF))[s->col];
        int i = (s->y + off + nb) % nb;
        return (int)((const u32 *)ptp(s, DPS_P_BANDS_OFF))[i];
    }
    case DPS_R_VEIN: {
        const struct dps_vein *v = (const struct dps_vein *)ptp(s, DPS_P_VEIN_OFF) + n->a;
        int vh = s->C[DPS_C_VEIN_H];
        int row = s->y - s->minY;
        if (row >= vh) { if (!s->err) s->err = DPS_E_VEIN_ROWS; return -1; }
        const int32_t *vol = (const int32_t *)ptc(s, DPS_C_VEIN_OFF) + (size_t)n->a * 2u * 256u * (size_t)vh;
        size_t at = (size_t)s->col * (size_t)vh + (size_t)row;
        int32_t dthr = vol[at];
        if (dthr < 0) return -1;
        struct rng r;
        rng_at(s, v->fact, s->x, s->y, s->z, &r);
        if ((int32_t)next24(&r) > dthr) return -1;
        int32_t rthr = vol[256u * (size_t)vh + at];
        if ((int32_t)next24(&r) < rthr) return (int32_t)next24(&r) < v->raw_thr ? v->raw : v->ore;
        return v->filler;
    }
    default: if (!s->err) s->err = DPS_E_BAD; return -1;
    }
}

/* ------------------------------------------------------------------ the two column extensions, HOST ONLY */
#ifndef KNCV_CARD
static float bits_f(u32 b) { union { u32 u; float f; } v; v.u = b; return v.f; }
static double dmin(double a, double b) { if (a != a || b != b) return a + b; return a < b ? a : (b < a ? b : (signbit(a) ? a : b)); } /* Math.min(double, double) */
static int mth_floor_d(double d) { int i = (int)d; return d < (double)i ? i - 1 : i; }
static int java_next_int(struct rng *r, int bound)
{
    u32 v = (u32)next_long(r);
    u64 m = (u64)v * (u64)(u32)bound;
    u32 low = (u32)m;
    if (low < (u32)bound) {
        u32 thr = ((u32)(~bound) + 1u) % (u32)bound;
        while (low < thr) { v = (u32)next_long(r); m = (u64)v * (u64)(u32)bound; low = (u32)m; }
    }
    return (int)(m >> 32);
}
static double java_next_double(struct rng *r) { return (double)(next_long(r) >> 11) * 1.1102230246251565E-16; }

/* MaterialSystem.erodedBadlandsExtension */
static void host_eroded(struct S *s, int startY)
{
    const u32 *e = (const u32 *)ptc(s, DPS_C_EXT_OFF) + 3 * s->col;
    double x = (double)s->x, z = (double)s->z;
    (void)x; (void)z;
    float surf = bits_f(e[0]), pil = bits_f(e[1]), roof = bits_f(e[2]);
    double v8 = dmin(fabs((double)surf * 8.25), (double)(pil * 15.0f));
    if (!(v8 > 0.0)) return;
    double v14 = fabs((double)roof * 1.5);
    double v16 = 64.0 + dmin(v8 * v8 * 2.5, ceil(v14 * 50.0) + 24.0);
    int top = mth_floor_d(v16);
    if (startY > top) return;
    int y;
    for (y = top; y >= s->minY; y--) {
        unsigned f = cls(s, (unsigned)get_block(s, y));
        if (f & F_DEFAULT) break;
        if (f & F_WATER) return;
    }
    for (y = top; y >= s->minY; y--) {
        if ((cls(s, (unsigned)get_block(s, y)) & F_AIR) == 0) break;
        set_block(s, y, s->P[DPS_P_DEFAULT_ID]);
    }
}

/* MaterialSystem.frozenOceanExtension */
static void host_frozen(struct S *s, int minSurface, int startY)
{
    const u32 *e = (const u32 *)ptc(s, DPS_C_EXT_OFF) + 3 * s->col;
    int sea = s->P[DPS_P_SEALEVEL];
    float surf = bits_f(e[0]), pil = bits_f(e[1]), roof = bits_f(e[2]);
    double v10 = dmin(fabs((double)surf * 8.25), (double)(pil * 15.0f));
    if (!(v10 > 1.8)) return;
    double v18 = fabs((double)roof * 1.5);
    double v20 = dmin(v10 * v10 * 1.2, ceil(v18 * 40.0) + 14.0);
    if (((const u8 *)ptc(s, DPS_C_MELT_OFF))[s->col]) v20 = v20 - 2.0;
    if (!(v20 > 2.0)) return;
    double v12 = (double)sea - v20 - 7.0;
    v20 = v20 + (double)sea;
    double v22 = v20;
    struct rng r;
    rng_at(s, s->P[DPS_P_NOISE_FACT], s->x, 0, s->z, &r);
    int v25 = 2 + java_next_int(&r, 4);
    int v26 = sea + 18 + java_next_int(&r, 10);
    int count = 0;
    int y0 = (int)v22 + 1;
    if (startY > y0) y0 = startY;
    for (int y = y0; y >= minSurface; y--) {
        unsigned f = cls(s, (unsigned)get_block(s, y));
        int place = 0;
        if ((f & F_AIR) && y < (int)v22 && java_next_double(&r) > 0.01) place = 1;
        if (!place) {
            if (!(f & F_WATER)) continue;
            if (y <= (int)v12) continue;
            if (y >= sea) continue;
            if (!(java_next_double(&r) > 0.15)) continue;
        }
        if (count <= v25 && y > v26) { set_block(s, y, s->P[DPS_P_SNOW_ID]); count++; }
        else set_block(s, y, s->P[DPS_P_ICE_ID]);
    }
}
#endif

/* ------------------------------------------------------------------ MaterialSystem.buildSurface */
int dp_surface_run(const void *params, const void *chunk, uint16_t *blocks, int32_t *hm_out, struct dps_stats *st)
{
    struct S s;
    struct dps_stats local;
    if (!st) { local.blocks_scanned = local.blocks_evaluated = local.blocks_written = local.nodes_visited = local.zoom_calls = 0; st = &local; }
    s.P = (const int32_t *)params;
    s.C = (const int32_t *)chunk;
    s.pb = (const u8 *)params;
    s.cb = (const u8 *)chunk;
    s.nodes = (const struct dps_node *)ptp(&s, DPS_P_NODES_OFF);
    s.classes = (const u8 *)ptp(&s, DPS_P_CLASSES_OFF);
    s.blocks = blocks;
    s.minY = s.P[DPS_P_MINY];
    s.H = s.P[DPS_P_HEIGHT];
    s.maxY = s.minY + s.H - 1;
    s.nstates = s.P[DPS_P_NSTATES];
    s.st = st;
    s.err = 0;
    s.biome = -1;
    const int32_t *hm0 = (const int32_t *)ptc(&s, DPS_C_HM_OFF);
    for (int i = 0; i < 256; i++) s.hm[i] = hm0[i];
    const int eroded = s.P[DPS_P_ERODED], frozen = s.P[DPS_P_FROZEN], deep = s.P[DPS_P_DEEP_FROZEN];
    for (int xl = 0; xl < 16; xl++) {
        for (int zl = 0; zl < 16; zl++) {
            s.x = s.C[DPS_C_X0] + xl;
            s.z = s.C[DPS_C_Z0] + zl;
            s.col = zl * 16 + xl;
            int startY = s.hm[s.col];
            s.y = startY;
            int colBiome = zoom_biome(&s, s.x, startY, s.z);
            if (colBiome == eroded) {
#ifndef KNCV_CARD
                host_eroded(&s, startY);
#else
                if (!s.err) s.err = DPS_E_HOST_ONLY;
#endif
            }
            int start2 = s.hm[s.col];
            s.gx = s.hm[zl * 16 + (xl + 1 > 15 ? 15 : xl + 1)] - s.hm[zl * 16 + (xl - 1 < 0 ? 0 : xl - 1)];
            s.gz = s.hm[(zl + 1 > 15 ? 15 : zl + 1) * 16 + xl] - s.hm[(zl - 1 < 0 ? 0 : zl - 1) * 16 + xl];
            s.above = 0;
            s.water = NO_WATER;
            int lowerY = MAXI;
            for (int y = start2; y >= s.minY; y--) {
                int b = get_block(&s, y);
                unsigned f = cls(&s, (unsigned)b);
                s.st->blocks_scanned++;
                if (f & F_AIR) { s.above = 0; s.water = NO_WATER; continue; }
                if (f & F_FLUID) { if (s.water == NO_WATER) s.water = y + 1; continue; }
                if (lowerY >= y) {
                    lowerY = s.P[DPS_P_WAY_BELOW];
                    for (int y2 = y - 1; y2 >= s.minY - 1; y2--) {
                        if (!is_stone(&s, get_block(&s, y2))) { lowerY = y2 + 1; break; }
                    }
                }
                s.above++;
                s.below = y - lowerY + 1;
                s.y = y;
                s.biome = -1;
                if (y < s.minY || y > s.maxY) continue;
                s.st->blocks_evaluated++;
                int r = eval_rule(&s, 0);
                if (r >= 0) { set_block(&s, y, r); s.st->blocks_written++; }
            }
            if (colBiome == frozen || colBiome == deep) {
#ifndef KNCV_CARD
                host_frozen(&s, ((const int32_t *)ptc(&s, DPS_C_MINSURF_OFF))[s.col], startY);
#else
                if (!s.err) s.err = DPS_E_HOST_ONLY;
#endif
            }
        }
    }
    if (hm_out) for (int i = 0; i < 256; i++) hm_out[i] = s.hm[i];
    return s.err;
}

/* ------------------------------------------------------------------ the check */
static int in_range(uint64_t off, uint64_t bytes, uint64_t len) { return (off & 63u) == 0 && off <= len && bytes <= len - off; }

static int check_tree(const struct dps_node *nd, int n, int idx, int depth, int nsets, int nsec, int nvg, int nvein, int n2, int n3, int *size, int is_cond)
{
    if (depth > 64 || idx < 0 || idx >= n) return -1;
    const struct dps_node *x = &nd[idx];
    int sz;
    int op = x->op;
    if (is_cond) {
        switch (op) {
        case DPS_K_NOT: if (check_tree(nd, n, idx + 1, depth + 1, nsets, nsec, nvg, nvein, n2, n3, &sz, 1)) return -1; *size = 1 + sz; break;
        case DPS_K_BIOME: if ((unsigned)x->a >= (unsigned)nsets) return -1; *size = 1; break;
        case DPS_K_HOLE: case DPS_K_STEEP: case DPS_K_ABOVE: *size = 1; break;
        case DPS_K_STONE: if (x->c < -1 || x->c >= nsec) return -1; *size = 1; break;
        case DPS_K_WATER: case DPS_K_Y: *size = 1; break;
        case DPS_K_VGRAD: if ((unsigned)x->a >= (unsigned)nvg) return -1; *size = 1; break;
        case DPS_K_N2: if ((unsigned)x->a >= (unsigned)n2) return -1; *size = 1; break;
        case DPS_K_N3: if ((unsigned)x->a >= (unsigned)n3) return -1; *size = 1; break;
        default: return -1;
        }
    } else {
        switch (op) {
        case DPS_R_SEQ: {
            int tot = 1, c = idx + 1;
            if (x->a < 1) return -1;
            for (int k = 0; k < x->a; k++) {
                if (check_tree(nd, n, c, depth + 1, nsets, nsec, nvg, nvein, n2, n3, &sz, 0)) return -1;
                tot += sz; c += sz;
            }
            *size = tot;
            break;
        }
        case DPS_R_COND: {
            int cs, rs;
            if (check_tree(nd, n, idx + 1, depth + 1, nsets, nsec, nvg, nvein, n2, n3, &cs, 1)) return -1;
            if (check_tree(nd, n, idx + 1 + cs, depth + 1, nsets, nsec, nvg, nvein, n2, n3, &rs, 0)) return -1;
            *size = 1 + cs + rs;
            break;
        }
        case DPS_R_BLOCK: case DPS_R_BANDS: *size = 1; break;
        case DPS_R_VEIN: if ((unsigned)x->a >= (unsigned)nvein) return -1; *size = 1; break;
        default: return -1;
        }
    }
    return x->size == *size && idx + *size <= n ? 0 : -1;
}

int dp_surface_check(const void *params, uint64_t plen, const void *chunk, uint64_t clen)
{
    if (plen < DPS_P_SLOTS * 4u || clen < DPS_C_SLOTS * 4u || ((uintptr_t)params & 63u) || ((uintptr_t)chunk & 63u)) return -1;
    const int32_t *P = (const int32_t *)params, *C = (const int32_t *)chunk;
    if (P[DPS_P_MAGIC] != DPS_MAGIC_P || C[DPS_C_MAGIC] != DPS_MAGIC_C) return -1;
    int H = P[DPS_P_HEIGHT];
    if (H < 16 || H > 4096 || (H & 15)) return -1;
    int nst = P[DPS_P_NSTATES], nn = P[DPS_P_NNODES], nsets = P[DPS_P_NSETS], nsec = P[DPS_P_NSEC], nvg = P[DPS_P_NVG], nvein = P[DPS_P_NVEIN];
    int nfact = P[DPS_P_NFACT], nb = P[DPS_P_NBANDS], n2 = P[DPS_P_N2D], n3 = P[DPS_P_N3D];
    if (nst < 1 || nst > 65536 || nn < 1 || nn > 65536 || nsets < 0 || nsets > 4096 || nsec < 0 || nsec > 64 || nvg < 0 || nvg > 64 || nvein < 0 || nvein > 64) return -1;
    if (nfact < 1 || nfact > 64 || nb < 1 || nb > 4096 || n2 < 0 || n2 > 4096 || n3 < 0 || n3 > 64) return -1;
    if (P[DPS_P_NBIOMES] < 1 || P[DPS_P_NBIOMES] > 128) return -1;
    if (!in_range((u32)P[DPS_P_CLASSES_OFF], (uint64_t)nst, plen) || !in_range((u32)P[DPS_P_NODES_OFF], (uint64_t)nn * sizeof(struct dps_node), plen)
        || !in_range((u32)P[DPS_P_SETS_OFF], (uint64_t)nsets * 16u, plen) || !in_range((u32)P[DPS_P_VG_OFF], (uint64_t)nvg * sizeof(struct dps_vgrad), plen)
        || !in_range((u32)P[DPS_P_VEIN_OFF], (uint64_t)nvein * sizeof(struct dps_vein), plen) || !in_range((u32)P[DPS_P_FACT_OFF], (uint64_t)nfact * 16u, plen)
        || !in_range((u32)P[DPS_P_BANDS_OFF], (uint64_t)nb * 4u, plen) || !in_range((u32)P[DPS_P_FIDDLE_OFF], 8192u, plen)
        || !in_range((u32)P[DPS_P_FRAC_OFF], 64u, plen)) return -1;
    const struct dps_vgrad *g = (const struct dps_vgrad *)((const u8 *)params + (u32)P[DPS_P_VG_OFF]);
    for (int i = 0; i < nvg; i++) {
        if ((unsigned)g[i].fact >= (unsigned)nfact || g[i].false_at < g[i].true_at || g[i].false_at - g[i].true_at > 4096) return -1;
        if (!in_range((u32)g[i].thr_off, (uint64_t)(g[i].false_at - g[i].true_at) * 4u, plen)) return -1;
    }
    const struct dps_vein *v = (const struct dps_vein *)((const u8 *)params + (u32)P[DPS_P_VEIN_OFF]);
    for (int i = 0; i < nvein; i++) if ((unsigned)v[i].fact >= (unsigned)nfact) return -1;
    if ((unsigned)P[DPS_P_NOISE_FACT] >= (unsigned)nfact) return -1;
    const struct dps_node *nd = (const struct dps_node *)((const u8 *)params + (u32)P[DPS_P_NODES_OFF]);
    int sz;
    if (check_tree(nd, nn, 0, 0, nsets, nsec, nvg, nvein, n2, n3, &sz, 0) || sz != nn) return -1;
    /* the chunk */
    uint64_t nqx = (uint64_t)(uint32_t)C[DPS_C_NQX], nqy = (uint64_t)(uint32_t)C[DPS_C_NQY], nqz = (uint64_t)(uint32_t)C[DPS_C_NQZ];
    if (nqx < 1 || nqx > 64 || nqy < 1 || nqy > 1024 || nqz < 1 || nqz > 64) return -1;
    uint64_t vh = (uint64_t)(uint32_t)C[DPS_C_VEIN_H];
    if (vh > (uint64_t)H) return -1;
    if (!in_range((u32)C[DPS_C_BIOMES_OFF], nqx * nqy * nqz, clen) || !in_range((u32)C[DPS_C_DEPTH_OFF], 1024, clen) || !in_range((u32)C[DPS_C_MINSURF_OFF], 1024, clen)
        || !in_range((u32)C[DPS_C_SEC_OFF], (uint64_t)nsec * 1024u, clen) || !in_range((u32)C[DPS_C_N2D_OFF], (uint64_t)n2 * 256u, clen)
        || !in_range((u32)C[DPS_C_BAND_OFF], 1024, clen) || !in_range((u32)C[DPS_C_EXT_OFF], 3072, clen) || !in_range((u32)C[DPS_C_MELT_OFF], 256, clen)
        || !in_range((u32)C[DPS_C_VEIN_OFF], (uint64_t)nvein * 2u * 1024u * vh, clen) || !in_range((u32)C[DPS_C_HM_OFF], 1024, clen)) return -1;
    if (C[DPS_C_N3D_OFF] != 0 && !in_range((u32)C[DPS_C_N3D_OFF], (uint64_t)n3 * 256u * (uint64_t)H, clen)) return -1;
    return 0;
}

/* The biome id BiomeManager.getBiome gives at the top of a column, from the heightmap the game held before the stage: the value that
 * decides whether a column needs the host-only extension. Valid after dp_surface_check. */
int dp_surface_column_biome(const void *params, const void *chunk, int col)
{
    struct S s;
    struct dps_stats st = {0, 0, 0, 0, 0};
    s.P = (const int32_t *)params;
    s.C = (const int32_t *)chunk;
    s.pb = (const u8 *)params;
    s.cb = (const u8 *)chunk;
    s.st = &st;
    s.err = 0;
    int y = ((const int32_t *)ptc(&s, DPS_C_HM_OFF))[col & 255];
    return zoom_biome(&s, s.C[DPS_C_X0] + (col & 15), y, s.C[DPS_C_Z0] + ((col >> 4) & 15));
}

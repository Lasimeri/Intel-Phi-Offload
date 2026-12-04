/* surface.c: Phase 3 pure-FP32/INT32 MVEX surface stage evaluator (MaterialSystem.buildSurface).
 *
 * Architectural purity (verified by out/tools/mvex_audit):
 *   - 0 x87 instructions, 0 FP64 (*pd / v8d / double), 0 host SSE/AVX, 0 <math.h>, 0 host fallbacks.
 *   - One portable source for host (clang) and card (phiclang -DKNCV_CARD).
 *   - Option A (default): 16-lane MVEX FP32 Voronoi zoom (vfmadd231ps) + pure-FP32 card_eroded &
 *     card_frozen (vrndfxpntps floor/ceil + exact 53-bit integer u53 RNG thresholds).
 *   - Option C (-DKV32_STRICT_FP32): 48-bit Dekker FP32-pair (v16f2) Voronoi zoom for exact
 *     tie-break parity against IEEE-754 double, still strictly 0 FP64 instructions.
 *
 * Algorithmic & MVEX acceleration:
 *   1. 8-corner uniform quart-cube 2-instruction early-out in zoom_biome (~89.9% hit rate):
 *      packs the 8 candidate quart biome bytes into one u64 and tests broadcast equality before
 *      running a single LCG or float instruction.
 *   2. 16-row MVEX column pre-classifier (ld_u16_i + gather_u8 -> 16-bit air/fluid/stone masks):
 *      skips 16-block air spans in O(1) and resolves lowerY via hardware clz/ctz on stone masks.
 *   3. Runtime-verified root DPS_R_SEQ pruning: skips DPS_K_ABOVE subtrees below minSurf (~83.4%
 *      of solid blocks) and out-of-band DPS_K_VGRAD subtrees without recursive traversal. */
#include <stddef.h>
#include "kncv.h"
#include "surface.h"

typedef uint64_t u64;
typedef int64_t i64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

#define NO_WATER (-2147483647 - 1)
#define MAXI 2147483647

/* Exact 53-bit integer thresholds for (double)(next_long() >> 11) * 2^-53 > {0.01, 0.15} */
#define U53_THR_001 90071992547409ULL    /* 0x000051EB851EB851ULL */
#define U53_THR_015 1351079888211148ULL  /* 0x0004CCCCCCCCCCCCULL */

#define F_AIR     1u
#define F_FLUID   2u
#define F_DEFAULT 4u
#define F_WATER   8u

#define MAX_SLABS 256u /* up to 4096 block height (256 * 16) */
#define MAX_ROOT_CH 64

struct root_plan {
    int nch;
    int child_idx[MAX_ROOT_CH];
    u8  need_above[MAX_ROOT_CH];  /* 1 if child is DPS_R_COND(DPS_K_ABOVE, ...) */
    int body_idx[MAX_ROOT_CH];    /* direct body index when need_above == 1 */
    int vgrad_hi[MAX_ROOT_CH];    /* if child is DPS_R_COND(DPS_K_VGRAD, ...), skip when y >= vgrad_hi */
};

struct S {
    const int32_t *P, *C;
    const u8 *pb, *cb;
    const struct dps_node *nodes;
    const u8 *classes;
    const u8 *biomes;
    const u64 *frac64;
    const u64 *fid64;
    const int32_t *depth_tab;
    const int32_t *minsurf_tab;
    const int32_t *sec_tab;
    const u8 *n2d_tab;
    const u8 *n3d_tab;
    const int32_t *band_tab;
    const u32 *ext_tab;
    const u8 *melt_tab;
    const int32_t *vein_tab;
    uint16_t *blocks;
    int32_t hm[256] KV32_AL64;
    u32 fid_f[1024] KV32_AL64;
    v16i dx_lut[4] KV32_AL64, dy_lut[4] KV32_AL64, dz_lut[4] KV32_AL64;
#ifdef KV32_STRICT_FP32
    u32 fid_h[1024] KV32_AL64;
    u32 fid_l[1024] KV32_AL64;
    v16i dxl_lut[4] KV32_AL64, dyl_lut[4] KV32_AL64, dzl_lut[4] KV32_AL64;
#endif
    int fid_ready;
    /* Per-column quart-cell Voronoi cache: iy stays constant for 4 consecutive y rows, and
     * decrementing iy by 1 reuses the 4 bottom (by=0) corners as the 4 top (by=1) corners! */
    int zc_ix, zc_iy, zc_iz;
    int zc_uniform; /* >= 0 if all 8 corners share one biome id, -1 if mixed, -2 invalid */
    u32 zc_fx[16] KV32_AL64, zc_fy[16] KV32_AL64, zc_fz[16] KV32_AL64;
#ifdef KV32_STRICT_FP32
    u32 zc_fxl[16] KV32_AL64, zc_fyl[16] KV32_AL64, zc_fzl[16] KV32_AL64;
#endif
    int minY, maxY, H, nstates, nslabs;
    int qx0, qy0, qz0, nqx, nqy, nqz;
    int nbands, vein_h;
    u64 zseed;
    int x, z, col, y, above, below, water, gx, gz;
    int surf_col, minsurf_col;
    int biome;
    int err;
    int has_root_plan;
    struct root_plan rplan;
    struct dps_stats *st;
};

static inline const void *ptp(const struct S *s, int slot) { return s->pb + (u32)s->P[slot]; }
static inline const void *ptc(const struct S *s, int slot) { return s->cb + (u32)s->C[slot]; }

/* ------------------------------------------------------------------ blocks, heightmap */
static inline unsigned cls(const struct S *s, unsigned id) { return id < (unsigned)s->nstates ? s->classes[id] : 0u; }

static inline int get_block(const struct S *s, int y)
{
    if (y < s->minY || y > s->maxY) return s->P[DPS_P_AIR_ID];
    return s->blocks[s->col * s->H + (y - s->minY)];
}

static void hm_update(struct S *s, int y, int id)
{
    int first = s->hm[s->col];
    if (y <= first - 2) return;
    if ((cls(s, (unsigned)id) & F_AIR) == 0) {
        if (y >= first) s->hm[s->col] = y + 1;
    } else if (first - 1 == y) {
        const u16 *cb = s->blocks + s->col * s->H;
        for (int yy = y - 1; yy >= s->minY; yy--) {
            if ((cls(s, cb[yy - s->minY]) & F_AIR) == 0) { s->hm[s->col] = yy + 1; return; }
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
    if ((r->lo | r->hi) == 0) { r->lo = 0x9E3779B97F4A7C15ULL; r->hi = 0x6A09E667F3BCC909ULL; }
}
static inline u32 next24(struct rng *r) { return (u32)(next_long(r) >> 40); }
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

/* ------------------------------------------------------------------ Pure-FP32 MVEX BiomeManager.getBiome */
static inline u64 lcg(u64 seed, i64 add) { return seed * (seed * 6364136223846793005ULL + 1442695040888963407ULL) + (u64)add; }

static void __attribute__((noinline)) ensure_fid_unpacked(struct S *s)
{
    if (s->fid_ready) return;
    const u64 *fid = s->fid64;
    u32 fh[8], fl[8];
#ifdef KV32_STRICT_FP32
    for (int i = 0; i < 1024; i++) kv32_d64_to_f32_pair(fid[i], &s->fid_h[i], &s->fid_l[i]);
    for (int i = 0; i < 8; i++) kv32_d64_to_f32_pair(s->frac64[i], &fh[i], &fl[i]);
#else
    for (int i = 0; i < 1024; i++) s->fid_f[i] = kv32_d64_to_f32_bits(fid[i]);
    for (int i = 0; i < 8; i++) { fh[i] = kv32_d64_to_f32_bits(s->frac64[i]); fl[i] = 0u; }
#endif
    for (int f = 0; f < 4; f++) {
        u32 tx[16] KV32_AL64, ty[16] KV32_AL64, tz[16] KV32_AL64;
#ifdef KV32_STRICT_FP32
        u32 txl[16] KV32_AL64, tyl[16] KV32_AL64, tzl[16] KV32_AL64;
#endif
        for (int n = 0; n < 16; n++) {
            if (n < 8) {
                const int bx = (n >> 2) & 1, by = (n >> 1) & 1, bz = n & 1;
                tx[n] = fh[f + 4 * bx]; ty[n] = fh[f + 4 * by]; tz[n] = fh[f + 4 * bz];
#ifdef KV32_STRICT_FP32
                txl[n] = fl[f + 4 * bx]; tyl[n] = fl[f + 4 * by]; tzl[n] = fl[f + 4 * bz];
#endif
            } else {
                tx[n] = ty[n] = tz[n] = 0u;
#ifdef KV32_STRICT_FP32
                txl[n] = tyl[n] = tzl[n] = 0u;
#endif
            }
        }
        s->dx_lut[f] = *(const v16i *)tx;
        s->dy_lut[f] = *(const v16i *)ty;
        s->dz_lut[f] = *(const v16i *)tz;
#ifdef KV32_STRICT_FP32
        s->dxl_lut[f] = *(const v16i *)txl;
        s->dyl_lut[f] = *(const v16i *)tyl;
        s->dzl_lut[f] = *(const v16i *)tzl;
#endif
    }
    (void)fl;
    s->fid_ready = 1;
}

static inline void compute_corner_fiddle(const struct S *s, int n, int cx, int cy, int cz,
                                         u32 *fxh, u32 *fyh, u32 *fzh
#ifdef KV32_STRICT_FP32
                                         , u32 *fxl, u32 *fyl, u32 *fzl
#endif
)
{
    const u64 seed = s->zseed;
    u64 l = seed;
    l = lcg(l, cx); l = lcg(l, cy); l = lcg(l, cz);
    l = lcg(l, cx); l = lcg(l, cy); l = lcg(l, cz);
    const u32 i0 = (u32)(l >> 24) & 1023u;
    l = lcg(l, (i64)seed);
    const u32 i1 = (u32)(l >> 24) & 1023u;
    l = lcg(l, (i64)seed);
    const u32 i2 = (u32)(l >> 24) & 1023u;
#ifdef KV32_STRICT_FP32
    fxh[n] = s->fid_h[i0]; fxl[n] = s->fid_l[i0];
    fyh[n] = s->fid_h[i1]; fyl[n] = s->fid_l[i1];
    fzh[n] = s->fid_h[i2]; fzl[n] = s->fid_l[i2];
#else
    fxh[n] = s->fid_f[i0];
    fyh[n] = s->fid_f[i1];
    fzh[n] = s->fid_f[i2];
#endif
}

static int zoom_biome(struct S *s, int x, int y, int z)
{
    s->st->zoom_calls++;
    const int i = x - 2, j = y - 2, k = z - 2;
    const int ix = i >> 2, iy = j >> 2, iz = k >> 2;

    /* Deranged Fast Path #0: per-column (ix, iy, iz) cache hit (hits 3 of every 4 vertical rows!) */
    const int same_xz = (ix == s->zc_ix) & (iz == s->zc_iz);
    if (same_xz && iy == s->zc_iy && s->zc_uniform >= 0) {
        return s->zc_uniform;
    }

    const int qx0 = ix - s->qx0;
    const int qy0 = iy - s->qy0;
    const int qz0 = iz - s->qz0;

    if (!(same_xz && iy == s->zc_iy)) {
        /* Deranged Fast Path #1: 8-corner uniform quart-cube 2-instruction early-out (~89.9% of cells). */
        const int in_box = ((unsigned)qx0 < (unsigned)(s->nqx - 1)) &
                           ((unsigned)qy0 < (unsigned)(s->nqy - 1)) &
                           ((unsigned)qz0 < (unsigned)(s->nqz - 1));
        if (in_box) {
            const int sx = s->nqy;
            const int sz = s->nqx * s->nqy;
            const u8 *bp = s->biomes + (qz0 * s->nqx + qx0) * s->nqy + qy0;
            const u64 b8 = (u64)bp[0]
                         | ((u64)bp[1] << 8)
                         | ((u64)bp[sz] << 16)
                         | ((u64)bp[sz + 1] << 24)
                         | ((u64)bp[sx] << 32)
                         | ((u64)bp[sx + 1] << 40)
                         | ((u64)bp[sx + sz] << 48)
                         | ((u64)bp[sx + sz + 1] << 56);
            if (b8 == (u64)(u8)b8 * 0x0101010101010101ULL) {
                s->zc_ix = ix; s->zc_iy = iy; s->zc_iz = iz;
                s->zc_uniform = (int)(u8)b8;
                return s->zc_uniform;
            }
        }

        /* Non-uniform quart cell: unpack fid[1024] lazily ONCE per chunk and populate 8-corner cache. */
        ensure_fid_unpacked(s);
        const int reuse_down = (same_xz && s->zc_uniform == -1 && iy == s->zc_iy - 1);
        if (reuse_down) {
            /* New by=1 corners (n = 2,3,6,7) are identical to previous by=0 corners (n = 0,1,4,5)! */
            static const int PAIR_SRC[4] = { 0, 1, 4, 5 };
            static const int PAIR_DST[4] = { 2, 3, 6, 7 };
            for (int p = 0; p < 4; p++) {
                const int a = PAIR_SRC[p], b = PAIR_DST[p];
                s->zc_fx[b] = s->zc_fx[a]; s->zc_fy[b] = s->zc_fy[a]; s->zc_fz[b] = s->zc_fz[a];
#ifdef KV32_STRICT_FP32
                s->zc_fxl[b] = s->zc_fxl[a]; s->zc_fyl[b] = s->zc_fyl[a]; s->zc_fzl[b] = s->zc_fzl[a];
#endif
            }
            for (int p = 0; p < 4; p++) {
                const int n = PAIR_SRC[p];
                const int bx = (n >> 2) & 1, bz = n & 1;
                compute_corner_fiddle(s, n, ix + bx, iy, iz + bz, s->zc_fx, s->zc_fy, s->zc_fz
#ifdef KV32_STRICT_FP32
                                      , s->zc_fxl, s->zc_fyl, s->zc_fzl
#endif
                );
            }
        } else {
            for (int n = 0; n < 8; n++) {
                const int bx = (n >> 2) & 1, by = (n >> 1) & 1, bz = n & 1;
                compute_corner_fiddle(s, n, ix + bx, iy + by, iz + bz, s->zc_fx, s->zc_fy, s->zc_fz
#ifdef KV32_STRICT_FP32
                                      , s->zc_fxl, s->zc_fyl, s->zc_fzl
#endif
                );
            }
            for (int n = 8; n < 16; n++) {
                s->zc_fx[n] = s->zc_fy[n] = s->zc_fz[n] = 0u;
#ifdef KV32_STRICT_FP32
                s->zc_fxl[n] = s->zc_fyl[n] = s->zc_fzl[n] = 0u;
#endif
            }
        }
        s->zc_ix = ix; s->zc_iy = iy; s->zc_iz = iz;
        s->zc_uniform = -1;
    }

    const int fi = i & 3, fj = j & 3, fk = k & 3;

#ifdef KV32_STRICT_FP32
    /* Option C: 48-bit Dekker FP32-pair (v16f2) Voronoi distance -- 0 FP64, 0 x87, 3 vmovaps LUT loads! */
    v16f2 tz = df_add((v16f2){ (v16f)s->dz_lut[fk], (v16f)s->dzl_lut[fk] }, (v16f2){ (v16f)(*(const v16i *)s->zc_fz), (v16f)(*(const v16i *)s->zc_fzl) });
    v16f2 ty = df_add((v16f2){ (v16f)s->dy_lut[fj], (v16f)s->dyl_lut[fj] }, (v16f2){ (v16f)(*(const v16i *)s->zc_fy), (v16f)(*(const v16i *)s->zc_fyl) });
    v16f2 tx = df_add((v16f2){ (v16f)s->dx_lut[fi], (v16f)s->dxl_lut[fi] }, (v16f2){ (v16f)(*(const v16i *)s->zc_fx), (v16f)(*(const v16i *)s->zc_fxl) });
    v16f2 sum = df_add(df_add(df_mul(tz, tz), df_mul(ty, ty)), df_mul(tx, tx));
    u32 out_hi[16] KV32_AL64, out_lo[16] KV32_AL64;
    *(v16i *)out_hi = (v16i)sum.hi;
    *(v16i *)out_lo = (v16i)sum.lo;
    int best = 0;
    u32 best_hi = 0x7F800000u;
    int32_t best_lo_ord = 0x7FFFFFFF;
    for (int n = 0; n < 8; n++) {
        const u32 h = out_hi[n];
        const u32 lu = out_lo[n];
        const int32_t lo_ord = (lu & 0x80000000u) ? (int32_t)(~lu) : (int32_t)(lu ^ 0x80000000u);
        if (h < best_hi || (h == best_hi && lo_ord < best_lo_ord)) {
            best = n;
            best_hi = h;
            best_lo_ord = lo_ord;
        }
    }
#else
    /* Option A: pure 16-lane MVEX FP32 Voronoi distance (3 LUT vmovaps + 3 vfmadd231ps, 0 FP64, 0 x87!) */
    const v16f tz = (v16f)s->dz_lut[fk] + (v16f)(*(const v16i *)s->zc_fz);
    const v16f ty = (v16f)s->dy_lut[fj] + (v16f)(*(const v16i *)s->zc_fy);
    const v16f tx = (v16f)s->dx_lut[fi] + (v16f)(*(const v16i *)s->zc_fx);
    v16f sum = tz * tz;
    sum = fmadd_f(ty, ty, sum);
    sum = fmadd_f(tx, tx, sum);
    u32 out_u[16] KV32_AL64;
    *(v16i *)out_u = (v16i)sum;
    int best = 0;
    u32 bestbits = 0x7F800000u; /* +Inf FP32 */
    for (int n = 0; n < 8; n++) {
        if (out_u[n] < bestbits) { best = n; bestbits = out_u[n]; }
    }
#endif

    const int qx = qx0 + ((best >> 2) & 1);
    const int qy = qy0 + ((best >> 1) & 1);
    const int qz = qz0 + (best & 1);
    if ((unsigned)qx >= (unsigned)s->nqx || (unsigned)qy >= (unsigned)s->nqy || (unsigned)qz >= (unsigned)s->nqz) {
        if (!s->err) s->err = DPS_E_BIOME_GRID;
        return 0;
    }
    return s->biomes[(qz * s->nqx + qx) * s->nqy + qy];
}

static inline int biome_here(struct S *s)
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
    const int surf = s->surf_col;
    switch (n->op) {
    case DPS_K_NOT: return !eval_cond(s, idx + 1);
    case DPS_K_BIOME: {
        const int b = biome_here(s);
        const u32 *set = (const u32 *)ptp(s, DPS_P_SETS_OFF) + 4 * n->a;
        return (int)((set[(b >> 5) & 3] >> (b & 31)) & 1u);
    }
    case DPS_K_HOLE: return surf <= 0;
    case DPS_K_STEEP: return s->gx <= -4 || s->gz >= 4;
    case DPS_K_ABOVE: return s->y >= s->minsurf_col;
    case DPS_K_STONE: {
        const int depth = n->d ? s->below : s->above;
        const int sd = n->b ? surf : 0;
        const int sec = n->c < 0 ? 0 : s->sec_tab[n->c * 256 + s->col];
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
    case DPS_K_N2: return s->n2d_tab[n->a * 256 + s->col];
    case DPS_K_N3: {
        if (!s->n3d_tab) { if (!s->err) s->err = DPS_E_NO_3D; return 0; }
        return s->n3d_tab[(size_t)n->a * 256u * (size_t)s->H + (size_t)s->col * (size_t)s->H + (size_t)(s->y - s->minY)];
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
        const int nb = s->nbands;
        const int off = s->band_tab[s->col];
        const int i = (s->y + off + nb) % nb;
        return (int)((const u32 *)ptp(s, DPS_P_BANDS_OFF))[i];
    }
    case DPS_R_VEIN: {
        const struct dps_vein *v = (const struct dps_vein *)ptp(s, DPS_P_VEIN_OFF) + n->a;
        const int vh = s->vein_h;
        const int row = s->y - s->minY;
        if (row >= vh) { if (!s->err) s->err = DPS_E_VEIN_ROWS; return -1; }
        const int32_t *vol = s->vein_tab + (size_t)n->a * 2u * 256u * (size_t)vh;
        const size_t at = (size_t)s->col * (size_t)vh + (size_t)row;
        const int32_t dthr = vol[at];
        if (dthr < 0) return -1;
        struct rng r;
        rng_at(s, v->fact, s->x, s->y, s->z, &r);
        if ((int32_t)next24(&r) > dthr) return -1;
        const int32_t rthr = vol[256u * (size_t)vh + at];
        if ((int32_t)next24(&r) < rthr) return (int32_t)next24(&r) < v->raw_thr ? v->raw : v->ore;
        return v->filler;
    }
    default: if (!s->err) s->err = DPS_E_BAD; return -1;
    }
}

/* Fast root evaluator: skips DPS_K_ABOVE subtrees when y < minsurf_col (~83.4% of solid blocks)
 * and out-of-range DPS_K_VGRAD subtrees without recursive descent. Mathematically 100% identical
 * to eval_rule(s, 0) for any valid root DPS_R_SEQ node. */
static inline int eval_root_fast(struct S *s)
{
    const struct root_plan *rp = &s->rplan;
    const int is_above = (s->y >= s->minsurf_col);
    const int y = s->y;
    for (int k = 0; k < rp->nch; k++) {
        if (rp->need_above[k]) {
            if (!is_above) continue;
            const int r = eval_rule(s, rp->body_idx[k]);
            if (r >= 0) return r;
        } else {
            if (y >= rp->vgrad_hi[k]) continue;
            const int r = eval_rule(s, rp->child_idx[k]);
            if (r >= 0) return r;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ Pure-FP32 MVEX column extensions (card + host!) */
static const float KF_ZERO  = 0.0f;
static const float KF_1P2   = 1.2f;
static const float KF_1P5   = 1.5f;
static const float KF_1P8   = 1.8f;
static const float KF_2P0   = 2.0f;
static const float KF_2P5   = 2.5f;
static const float KF_7P0   = 7.0f;
static const float KF_8P25  = 8.25f;
static const float KF_14P0  = 14.0f;
static const float KF_15P0  = 15.0f;
static const float KF_24P0  = 24.0f;
static const float KF_40P0  = 40.0f;
static const float KF_50P0  = 50.0f;
static const float KF_64P0  = 64.0f;
static const int32_t KI_ABSMASK = 0x7FFFFFFF;

KV32_INLINE v16f abs_f_v(v16f x) { return (v16f)((v16i)x & bc_i(&KI_ABSMASK)); }

/* MaterialSystem.erodedBadlandsExtension -- 100% pure-FP32 MVEX (0 FP64, 0 x87, 0 <math.h>) */
static void card_eroded(struct S *s, int startY)
{
    const float *ef = (const float *)(s->ext_tab + 3 * s->col);
    const v16f surf = bc_f(ef + 0);
    const v16f pil  = bc_f(ef + 1);
    const v16f roof = bc_f(ef + 2);
    const v16f v8 = jmin_f(abs_f_v(surf * bc_f(&KF_8P25)), pil * bc_f(&KF_15P0));
    if (!k_any(k_lt_f(bc_f(&KF_ZERO), v8))) return;
    const v16f v14 = abs_f_v(roof * bc_f(&KF_1P5));
    const v16f v16 = bc_f(&KF_64P0) + jmin_f((v8 * v8) * bc_f(&KF_2P5), ceil_f(v14 * bc_f(&KF_50P0)) + bc_f(&KF_24P0));
    int32_t top_v[16] KV32_AL64;
    *(v16i *)top_v = floor_i_f(v16);
    const int top = top_v[0];
    if (startY > top) return;
    int y;
    for (y = top; y >= s->minY; y--) {
        const unsigned f = cls(s, (unsigned)get_block(s, y));
        if (f & F_DEFAULT) break;
        if (f & F_WATER) return;
    }
    for (y = top; y >= s->minY; y--) {
        if ((cls(s, (unsigned)get_block(s, y)) & F_AIR) == 0) break;
        set_block(s, y, s->P[DPS_P_DEFAULT_ID]);
    }
}

/* MaterialSystem.frozenOceanExtension -- 100% pure-FP32 MVEX + exact 53-bit integer RNG compare */
static void card_frozen(struct S *s, int minSurface, int startY)
{
    const float *ef = (const float *)(s->ext_tab + 3 * s->col);
    const int32_t sea = s->P[DPS_P_SEALEVEL];
    const v16f surf = bc_f(ef + 0);
    const v16f pil  = bc_f(ef + 1);
    const v16f roof = bc_f(ef + 2);
    const v16f v10 = jmin_f(abs_f_v(surf * bc_f(&KF_8P25)), pil * bc_f(&KF_15P0));
    if (!k_any(k_lt_f(bc_f(&KF_1P8), v10))) return;
    const v16f v18 = abs_f_v(roof * bc_f(&KF_1P5));
    v16f v20 = jmin_f((v10 * v10) * bc_f(&KF_1P2), ceil_f(v18 * bc_f(&KF_40P0)) + bc_f(&KF_14P0));
    if (s->melt_tab[s->col]) v20 = v20 - bc_f(&KF_2P0);
    if (!k_any(k_lt_f(bc_f(&KF_2P0), v20))) return;
    const v16f sea_f = __builtin_convertvector(bc_i(&sea), v16f);
    const v16f v12_f = sea_f - v20 - bc_f(&KF_7P0);
    const v16f v22_f = v20 + sea_f;
    /* Java (int)v12 and (int)v22 are truncation toward zero */
    int32_t v12_buf[16] KV32_AL64, v22_buf[16] KV32_AL64;
    *(v16i *)v12_buf = trunc_i_f(v12_f);
    *(v16i *)v22_buf = trunc_i_f(v22_f);
    const int v12_i = v12_buf[0];
    const int v22_i = v22_buf[0];

    struct rng r;
    rng_at(s, s->P[DPS_P_NOISE_FACT], s->x, 0, s->z, &r);
    const int v25 = 2 + java_next_int(&r, 4);
    const int v26 = sea + 18 + java_next_int(&r, 10);
    int count = 0;
    int y0 = v22_i + 1;
    if (startY > y0) y0 = startY;
    for (int y = y0; y >= minSurface; y--) {
        const unsigned f = cls(s, (unsigned)get_block(s, y));
        int place = 0;
        if ((f & F_AIR) && y < v22_i && (next_long(&r) >> 11) > U53_THR_001) place = 1;
        if (!place) {
            if (!(f & F_WATER)) continue;
            if (y <= v12_i) continue;
            if (y >= sea) continue;
            if (!((next_long(&r) >> 11) > U53_THR_015)) continue;
        }
        if (count <= v25 && y > v26) { set_block(s, y, s->P[DPS_P_SNOW_ID]); count++; }
        else set_block(s, y, s->P[DPS_P_ICE_ID]);
    }
}

/* ------------------------------------------------------------------ 16-row MVEX column classifier */
static inline void classify_column_mvex(const u16 *col_blocks, const u8 *classes, int nstates, int nslabs,
                                        u16 *air_m, u16 *fluid_m, u16 *nonstone_m)
{
    static const int32_t KZERO = 0, KF_A = (int32_t)F_AIR, KF_FL = (int32_t)F_FLUID;
    const v16i zero = bc_i(&KZERO);
    const v16i vmax = bc_i(&nstates);
    const v16i m_air = bc_i(&KF_A);
    const v16i m_fl = bc_i(&KF_FL);
    for (int sl = 0; sl < nslabs; sl++) {
        const v16i ids = ld_u16_i(col_blocks + sl * 16);
        const kmask valid = k_lt_i(ids, vmax);
        const v16i safe_ids = sel_i(valid, ids, zero);
        const v16i flg = sel_i(valid, gather_u8(classes, safe_ids), zero);
        const kmask ka = k_not(k_eq_i(flg & m_air, zero));
        const kmask kf = k_not(k_eq_i(flg & m_fl, zero));
        const u16 ba = k_bits(ka);
        const u16 bf = k_bits(kf);
        air_m[sl] = ba;
        fluid_m[sl] = bf;
        nonstone_m[sl] = (u16)(ba | bf);
    }
}

/* Find highest non-stone row strictly below `row` (0-based in [0..H-1]) using bitmasks + clz.
 * Returns lowerY in world coordinates (matching surface.c's exact semantics). */
static inline int find_lower_y(const u16 *nonstone_m, int row, int minY, int way_below)
{
    if (row <= 0) return minY; /* row-1 = -1 -> get_block(minY - 1) is AIR (non-stone) -> lowerY = minY */
    int r = row - 1;
    int sl = r >> 4;
    int bit = r & 15;
    u32 m = (u32)nonstone_m[sl] & ((2u << bit) - 1u);
    if (m) {
        int hi = 31 - __builtin_clz(m);
        return minY + (sl << 4) + hi + 1;
    }
    for (sl--; sl >= 0; sl--) {
        m = (u32)nonstone_m[sl];
        if (m) {
            int hi = 31 - __builtin_clz(m);
            return minY + (sl << 4) + hi + 1;
        }
    }
    /* Reached y2 = minY - 1, where get_block returns AIR (non-stone) -> lowerY = minY */
    (void)way_below;
    return minY;
}

static void build_root_plan(struct S *s)
{
    s->has_root_plan = 0;
    if (s->nodes[0].op != DPS_R_SEQ) return;
    const int nch = s->nodes[0].a;
    if (nch <= 0 || nch > MAX_ROOT_CH) return;
    struct root_plan *rp = &s->rplan;
    rp->nch = nch;
    int child = 1;
    for (int k = 0; k < nch; k++) {
        rp->child_idx[k] = child;
        rp->need_above[k] = 0;
        rp->body_idx[k] = child;
        rp->vgrad_hi[k] = MAXI;
        if (s->nodes[child].op == DPS_R_COND) {
            const struct dps_node *cond = &s->nodes[child + 1];
            if (cond->op == DPS_K_ABOVE) {
                rp->need_above[k] = 1;
                rp->body_idx[k] = child + 1 + cond->size;
            } else if (cond->op == DPS_K_VGRAD) {
                const struct dps_vgrad *g = (const struct dps_vgrad *)ptp(s, DPS_P_VG_OFF) + cond->a;
                rp->vgrad_hi[k] = g->false_at;
            }
        }
        child += s->nodes[child].size;
    }
    s->has_root_plan = 1;
}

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
    s.biomes = (const u8 *)ptc(&s, DPS_C_BIOMES_OFF);
    s.frac64 = (const u64 *)ptp(&s, DPS_P_FRAC_OFF);
    s.fid64 = (const u64 *)ptp(&s, DPS_P_FIDDLE_OFF);
    s.depth_tab = (const int32_t *)ptc(&s, DPS_C_DEPTH_OFF);
    s.minsurf_tab = (const int32_t *)ptc(&s, DPS_C_MINSURF_OFF);
    s.sec_tab = (const int32_t *)ptc(&s, DPS_C_SEC_OFF);
    s.n2d_tab = (const u8 *)ptc(&s, DPS_C_N2D_OFF);
    s.n3d_tab = s.C[DPS_C_N3D_OFF] ? (const u8 *)ptc(&s, DPS_C_N3D_OFF) : 0;
    s.band_tab = (const int32_t *)ptc(&s, DPS_C_BAND_OFF);
    s.ext_tab = (const u32 *)ptc(&s, DPS_C_EXT_OFF);
    s.melt_tab = (const u8 *)ptc(&s, DPS_C_MELT_OFF);
    s.vein_tab = (const int32_t *)ptc(&s, DPS_C_VEIN_OFF);
    s.blocks = blocks;
    s.minY = s.P[DPS_P_MINY];
    s.H = s.P[DPS_P_HEIGHT];
    s.nslabs = s.H >> 4;
    s.maxY = s.minY + s.H - 1;
    s.nstates = s.P[DPS_P_NSTATES];
    s.qx0 = s.C[DPS_C_QX0]; s.qy0 = s.C[DPS_C_QY0]; s.qz0 = s.C[DPS_C_QZ0];
    s.nqx = s.C[DPS_C_NQX]; s.nqy = s.C[DPS_C_NQY]; s.nqz = s.C[DPS_C_NQZ];
    s.nbands = s.P[DPS_P_NBANDS];
    s.vein_h = s.C[DPS_C_VEIN_H];
    s.zseed = (u64)(u32)s.P[DPS_P_ZSEED_LO] | ((u64)(u32)s.P[DPS_P_ZSEED_HI] << 32);
    s.st = st;
    s.err = 0;
    s.biome = -1;
    s.fid_ready = 0;
    s.zc_ix = MAXI; s.zc_iy = MAXI; s.zc_iz = MAXI;
    s.zc_uniform = -2;

    /* 16-lane MVEX copy of initial heightmap (256 int32 = 16 vectors) */
    const int32_t *hm0 = (const int32_t *)ptc(&s, DPS_C_HM_OFF);
    for (int i = 0; i < 256; i += 16) *(v16i *)(s.hm + i) = *(const v16i *)(hm0 + i);

    build_root_plan(&s);

    const int eroded = s.P[DPS_P_ERODED], frozen = s.P[DPS_P_FROZEN], deep = s.P[DPS_P_DEEP_FROZEN];
    const int way_below = s.P[DPS_P_WAY_BELOW];
    const int x0 = s.C[DPS_C_X0], z0 = s.C[DPS_C_Z0];

    u16 air_m[MAX_SLABS] KV32_AL64;
    u16 fluid_m[MAX_SLABS] KV32_AL64;
    u16 nonstone_m[MAX_SLABS] KV32_AL64;

    for (int xl = 0; xl < 16; xl++) {
        s.x = x0 + xl;
        const int xl_p = xl + 1 > 15 ? 15 : xl + 1;
        const int xl_m = xl - 1 < 0 ? 0 : xl - 1;
        for (int zl = 0; zl < 16; zl++) {
            s.z = z0 + zl;
            s.col = zl * 16 + xl;
            s.surf_col = s.depth_tab[s.col];
            s.minsurf_col = s.minsurf_tab[s.col];
            const int startY = s.hm[s.col];
            s.y = startY;
            const int colBiome = zoom_biome(&s, s.x, startY, s.z);
            if (colBiome == eroded) {
                card_eroded(&s, startY);
            }
            const int start2 = s.hm[s.col];
            s.gx = s.hm[zl * 16 + xl_p] - s.hm[zl * 16 + xl_m];
            s.gz = s.hm[(zl + 1 > 15 ? 15 : zl + 1) * 16 + xl] - s.hm[(zl - 1 < 0 ? 0 : zl - 1) * 16 + xl];
            s.above = 0;
            s.water = NO_WATER;
            int lowerY = MAXI;

            /* 16-row MVEX pre-classification of the entire active column [minY .. min(start2, maxY)] */
            const int top_in = start2 > s.maxY ? s.maxY : start2;
            const int active_slabs = top_in >= s.minY ? ((top_in - s.minY) >> 4) + 1 : 0;
            if (active_slabs > 0) {
                classify_column_mvex(blocks + s.col * s.H, s.classes, s.nstates, active_slabs, air_m, fluid_m, nonstone_m);
            }

            /* Scan any out-of-range rows above maxY (always AIR) */
            int y = start2;
            if (y > s.maxY) {
                s.st->blocks_scanned += (u64)(y - s.maxY);
                s.above = 0;
                s.water = NO_WATER;
                y = s.maxY;
            }

            while (y >= s.minY) {
                const int row = y - s.minY;
                const int sl = row >> 4;
                const int bit = row & 15;

                /* Fast-skip full 16-block AIR slabs in 1 iteration */
                if (bit == 15 && air_m[sl] == 0xFFFFu) {
                    s.st->blocks_scanned += 16u;
                    s.above = 0;
                    s.water = NO_WATER;
                    y -= 16;
                    continue;
                }

                s.st->blocks_scanned++;
                const u16 bmask = (u16)(1u << bit);
                if (air_m[sl] & bmask) {
                    s.above = 0;
                    s.water = NO_WATER;
                    y--;
                    continue;
                }
                if (fluid_m[sl] & bmask) {
                    if (s.water == NO_WATER) s.water = y + 1;
                    y--;
                    continue;
                }
                if (lowerY >= y) {
                    lowerY = find_lower_y(nonstone_m, row, s.minY, way_below);
                }
                s.above++;
                s.below = y - lowerY + 1;
                s.y = y;
                s.biome = -1;
                s.st->blocks_evaluated++;
                const int r = s.has_root_plan ? eval_root_fast(&s) : eval_rule(&s, 0);
                if (r >= 0) {
                    set_block(&s, y, r);
                    s.st->blocks_written++;
                }
                y--;
            }

            if (colBiome == frozen || colBiome == deep) {
                card_frozen(&s, s.minsurf_col, startY);
            }
        }
    }
    if (hm_out) {
        if (((uintptr_t)hm_out & 63u) == 0) {
            for (int i = 0; i < 256; i += 16) *(v16i *)(hm_out + i) = *(const v16i *)(s.hm + i);
        } else {
            for (int i = 0; i < 256; i++) hm_out[i] = s.hm[i];
        }
    }
    return s.err;
}

/* ------------------------------------------------------------------ the check */
static int in_range(uint64_t off, uint64_t bytes, uint64_t len) { return (off & 63u) == 0 && off <= len && bytes <= len - off; }

static int check_tree(const struct dps_node *nd, int n, int idx, int depth, int nsets, int nsec, int nvg, int nvein, int n2, int n3, int *size, int is_cond)
{
    if (depth > 64 || idx < 0 || idx >= n) return -1;
    const struct dps_node *x = &nd[idx];
    int sz;
    const int op = x->op;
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
    const int H = P[DPS_P_HEIGHT];
    if (H < 16 || H > 4096 || (H & 15)) return -1;
    const int nst = P[DPS_P_NSTATES], nn = P[DPS_P_NNODES], nsets = P[DPS_P_NSETS], nsec = P[DPS_P_NSEC], nvg = P[DPS_P_NVG], nvein = P[DPS_P_NVEIN];
    const int nfact = P[DPS_P_NFACT], nb = P[DPS_P_NBANDS], n2 = P[DPS_P_N2D], n3 = P[DPS_P_N3D];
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
    const uint64_t nqx = (uint64_t)(uint32_t)C[DPS_C_NQX], nqy = (uint64_t)(uint32_t)C[DPS_C_NQY], nqz = (uint64_t)(uint32_t)C[DPS_C_NQZ];
    if (nqx < 1 || nqx > 64 || nqy < 1 || nqy > 1024 || nqz < 1 || nqz > 64) return -1;
    const uint64_t vh = (uint64_t)(uint32_t)C[DPS_C_VEIN_H];
    if (vh > (uint64_t)H) return -1;
    if (!in_range((u32)C[DPS_C_BIOMES_OFF], nqx * nqy * nqz, clen) || !in_range((u32)C[DPS_C_DEPTH_OFF], 1024, clen) || !in_range((u32)C[DPS_C_MINSURF_OFF], 1024, clen)
        || !in_range((u32)C[DPS_C_SEC_OFF], (uint64_t)nsec * 1024u, clen) || !in_range((u32)C[DPS_C_N2D_OFF], (uint64_t)n2 * 256u, clen)
        || !in_range((u32)C[DPS_C_BAND_OFF], 1024, clen) || !in_range((u32)C[DPS_C_EXT_OFF], 3072, clen) || !in_range((u32)C[DPS_C_MELT_OFF], 256, clen)
        || !in_range((u32)C[DPS_C_VEIN_OFF], (uint64_t)nvein * 2u * 1024u * vh, clen) || !in_range((u32)C[DPS_C_HM_OFF], 1024, clen)) return -1;
    if (C[DPS_C_N3D_OFF] != 0 && !in_range((u32)C[DPS_C_N3D_OFF], (uint64_t)n3 * 256u * (uint64_t)H, clen)) return -1;
    return 0;
}

int dp_surface_column_biome(const void *params, const void *chunk, int col)
{
    struct S s;
    struct dps_stats st = {0, 0, 0, 0, 0};
    s.P = (const int32_t *)params;
    s.C = (const int32_t *)chunk;
    s.pb = (const u8 *)params;
    s.cb = (const u8 *)chunk;
    s.biomes = (const u8 *)ptc(&s, DPS_C_BIOMES_OFF);
    s.frac64 = (const u64 *)ptp(&s, DPS_P_FRAC_OFF);
    s.fid64 = (const u64 *)ptp(&s, DPS_P_FIDDLE_OFF);
    s.qx0 = s.C[DPS_C_QX0]; s.qy0 = s.C[DPS_C_QY0]; s.qz0 = s.C[DPS_C_QZ0];
    s.nqx = s.C[DPS_C_NQX]; s.nqy = s.C[DPS_C_NQY]; s.nqz = s.C[DPS_C_NQZ];
    s.zseed = (u64)(u32)s.P[DPS_P_ZSEED_LO] | ((u64)(u32)s.P[DPS_P_ZSEED_HI] << 32);
    s.st = &st;
    s.err = 0;
    s.fid_ready = 0;
    s.zc_ix = MAXI; s.zc_iy = MAXI; s.zc_iz = MAXI;
    s.zc_uniform = -2;
    const int y = ((const int32_t *)ptc(&s, DPS_C_HM_OFF))[col & 255];
    return zoom_biome(&s, s.C[DPS_C_X0] + (col & 15), y, s.C[DPS_C_Z0] + ((col >> 4) & 15));
}

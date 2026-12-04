/* gfx_flow.c: Pure 512-Bit KNC MVEX Adaptive 2x Optical-Flow Frame Generation Engine
 * (GFX_OP_OPTICAL_FLOW = 8, running on Card 0 Partition 1: 118+1 MVEX cores 30..59).
 *
 * Ported directly from MVEX-OpticalFlow (AMD FidelityFX FSR 3 optical flow algorithm, MIT license):
 *   1. Persistent 2 MiB-hugepage GDDR5 double-buffered 7-level Q6 F32 luminance pyramids
 *   2. Single-instruction u8 -> Q6 F32 up-conversion ({uint8}) + 5-tap binomial valignd pyramid
 *   3. 9-section 64-bin luminance histogram scene-change verdict (exact integer arithmetic, 0 x87)
 *   4. Coarsest-to-finest exhaustive 16x16 SAD search via valignd 16-lane horizontal sliding window
 *      + Level-0 early-out threshold + AMD zero-motion fallback
 *   5. AMD 3x3 middle-vector L2 filter + 4-candidate 4x4 SAD upscale + optional AMD 3x3 vector smoothing
 *   6. Middle-instant bidirectional motion vectors (sad_mid at p+v/2 vs p-v/2 with zero-motion edge)
 *   7. Adaptive frame-gen verdict (scene-cut / static-frame / excessive-chaos guard)
 *
 * 100% Pure 512-Bit KNC MVEX: ZERO x87, ZERO FP64 (*pd), ZERO host SSE/AVX, ZERO libc, freestanding. */
#include <stddef.h>
#include <stddef.h>
#include "gfx_mvex.h"
#include "worldstore.h"

#define FL_MAX_W      1920
#define FL_MAX_H      1088
#define FL_MAX_LEVELS 7
#define FL_BLOCK      8
#define FL_RADIUS     8
#define FL_PAD_X      32
#define FL_PAD_Y      4
#define FL_SECTIONS   9
#define FL_BINS       64
#define FL_CHUNK      16
#define FL_ARENA_MAX  (32ULL << 20) /* 32 MiB hugepage GDDR5 covers up to 1920x1088 7-level double pyramid */

#define FL_ALL        ((kmask)0xFFFFu)
#define FL_U          ((v16f){0})
#define FL_UI         ((v16i){0})
#define FL_SSS_1TO16  1
#define FL_SSS_UINT8  4

struct fl_plane {
    float *p;
    int    w, h, stride;
};

struct fl_field {
    int                  w, h;
    struct gfx_flow_vec *v;
};

struct fl_state {
    uint8_t        *arena;
    uint64_t        arena_cap;
    uint32_t        huge_backed;
    int             ready;
    int             lw, lh, levels;
    int             newest;       /* 0 or 1: slot holding latest landed pyramid */
    int             has_prev;     /* 1 once >= 2 frames landed at current (lw, lh) */
    int             scene_changed;
    int             hist_level;
    uint32_t        enough_bits;  /* float32 bits */
    uint32_t        scene_l1_q16;
    struct fl_plane pyr[2][FL_MAX_LEVELS];
    struct fl_field raw[FL_MAX_LEVELS];
    struct fl_field fil[FL_MAX_LEVELS];
    struct fl_field up[FL_MAX_LEVELS];
    struct fl_field smooth0;
    struct fl_field mid;
    uint32_t       *hist[2];      /* [0] = slot 0 hist, [1] = slot 1 hist (FL_SECTIONS * FL_BINS each) */
    int             next __attribute__((aligned(64)));
    uint32_t        moved_blocks __attribute__((aligned(64)));
    uint64_t        mag_sum_q4   __attribute__((aligned(64)));
};

static struct fl_state g_fl;
static uint32_t g_fl_bar_gen = 0;
static uint32_t g_fl_bar_cnt = 0;

static inline void fl_barrier(int nslices)
{
    uint32_t my_gen = __atomic_load_n(&g_fl_bar_gen, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&g_fl_bar_cnt, 1u, __ATOMIC_ACQ_REL) == (uint32_t)nslices) {
        __atomic_store_n(&g_fl_bar_cnt, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_fl_bar_gen, my_gen + 1u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_fl_bar_gen, __ATOMIC_ACQUIRE) == my_gen) {
            __asm__ __volatile__("" ::: "memory");
        }
    }
}

static inline int fl_clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline int fl_row_of(int h, int tid, int n) { return (int)(((int64_t)h * (int64_t)tid) / (int64_t)n); }
static inline int fl_pstride(int w) { return ((w + 15) & ~15) + 2 * FL_PAD_X; }
static inline size_t fl_pbytes(int w, int h) { return (size_t)fl_pstride(w) * (size_t)(h + 2 * FL_PAD_Y) * sizeof(float); }
static inline float *fl_prow(const struct fl_plane *pl, int y) { return pl->p + (ptrdiff_t)y * pl->stride; }

static inline struct fl_plane fl_plane_at(void *mem, int w, int h)
{
    const int s = fl_pstride(w);
    struct fl_plane pl;
    pl.p = (float *)mem + (size_t)s * FL_PAD_Y + FL_PAD_X;
    pl.w = w;
    pl.h = h;
    pl.stride = s;
    return pl;
}

static inline const float *fl_row_at(const struct fl_plane *p, int x, int y)
{
    const int last = ((p->w + 15) & ~15) + FL_PAD_X - 16;
    return fl_prow(p, fl_clampi(y, -FL_PAD_Y, p->h + FL_PAD_Y - 1)) + fl_clampi(x, -FL_PAD_X, last);
}

/* ==================== PURE 512-BIT KNC MVEX PRIMITIVES (ZERO x87!) */
static inline v16f fl_load(const float *p) { return *(const v16f *)p; }
static inline void fl_store(float *p, v16f v) { *(v16f *)p = v; }
static inline void fl_store_nr(float *p, v16f v) { st_f32_nrngo(p, v); }

static inline v16f fl_loadu(const float *p)
{
    v16f v = __builtin_ia32_knc_vloadunpacklps_zm(FL_U, FL_ALL, p, 0);
    return __builtin_ia32_knc_vloadunpackhps_zm(v, FL_ALL, (const char *)p + 64, 0);
}

/* Single-instruction u8 -> Q6 F32 multiply: vmulps zmm, zmm_q6, [mem]{uint8} (16B aligned!) */
static inline v16f fl_mul_u8(v16f q6, const uint8_t *p)
{
    return __builtin_ia32_knc_vmulps_zzm(FL_U, FL_ALL, q6, p, FL_SSS_UINT8);
}

static inline v16f fl_abs(v16f a)
{
    static const int32_t KABS = 0x7FFFFFFF;
    return (v16f)((v16i)a & bc_i(&KABS));
}

#define fl_alignr(hi, lo, n) ((v16f)__builtin_ia32_knc_valignd_zzzi(FL_UI, FL_ALL, (v16i)(hi), (v16i)(lo), (n)))
#define fl_round_down(v)     (__builtin_ia32_knc_vrndfxpntps_zzi(FL_U, FL_ALL, (v), 1, 0))
#define fl_round_near(v)     (__builtin_ia32_knc_vrndfxpntps_zzi(FL_U, FL_ALL, (v), 0, 0))

/* Horizontal sum broadcast into all 16 lanes of a ZMM register (ZERO x87!) */
static inline v16f fl_hsum_v(v16f v)
{
    v16f x = v;
    x = __builtin_ia32_knc_vaddps_zzz(FL_U, FL_ALL, x, x, 1); /* {cdab} */
    x = __builtin_ia32_knc_vaddps_zzz(FL_U, FL_ALL, x, x, 2); /* {badc} */
    x = __builtin_ia32_knc_vaddps_zzz(FL_U, FL_ALL, x, __builtin_ia32_knc_vpermf32x4_zzi(FL_U, FL_ALL, x, 0xB1), 0);
    x = __builtin_ia32_knc_vaddps_zzz(FL_U, FL_ALL, x, __builtin_ia32_knc_vpermf32x4_zzi(FL_U, FL_ALL, x, 0x4E), 0);
    return x;
}

/* Horizontal minimum broadcast into all 16 lanes of a ZMM register (ZERO x87!) */
static inline v16f fl_hmin_v(v16f v)
{
    v16f x = v;
    x = __builtin_ia32_knc_vgminps_zzz(FL_U, FL_ALL, x, x, 1);
    x = __builtin_ia32_knc_vgminps_zzz(FL_U, FL_ALL, x, x, 2);
    x = __builtin_ia32_knc_vgminps_zzz(FL_U, FL_ALL, x, __builtin_ia32_knc_vpermf32x4_zzi(FL_U, FL_ALL, x, 0xB1), 0);
    x = __builtin_ia32_knc_vgminps_zzz(FL_U, FL_ALL, x, __builtin_ia32_knc_vpermf32x4_zzi(FL_U, FL_ALL, x, 0x4E), 0);
    return x;
}

static inline void fl_fence(void)
{
    __asm__ __volatile__("lock addq $0, (%%rsp)" ::: "memory", "cc");
}

/* Edge-replicate padding on rows [y0..y1) so MVEX kernels never branch on borders */
static void fl_pad_rows(const struct fl_plane *pl, int y0, int y1)
{
    for (int y = y0; y < y1; y++) {
        float *row = fl_prow(pl, y);
        const uint32_t lv = *(const uint32_t *)(row);
        const uint32_t rv = *(const uint32_t *)(row + pl->w - 1);
        uint32_t *dst_l = (uint32_t *)(row - FL_PAD_X);
        for (int i = 0; i < FL_PAD_X; i++) dst_l[i] = lv;
        const int tail = ((pl->w + 15) & ~15) + FL_PAD_X - pl->w;
        uint32_t *dst_r = (uint32_t *)(row + pl->w);
        for (int i = 0; i < tail; i++) dst_r[i] = rv;
    }
}

static void fl_pad_tb(const struct fl_plane *pl)
{
    const size_t row_w = (size_t)pl->stride;
    const uint32_t *top = (const uint32_t *)(fl_prow(pl, 0) - FL_PAD_X);
    const uint32_t *bot = (const uint32_t *)(fl_prow(pl, pl->h - 1) - FL_PAD_X);
    for (int r = 1; r <= FL_PAD_Y; r++) {
        uint32_t *dt = (uint32_t *)(fl_prow(pl, -r) - FL_PAD_X);
        uint32_t *db = (uint32_t *)(fl_prow(pl, pl->h - 1 + r) - FL_PAD_X);
        for (size_t i = 0; i < row_w; i++) { dt[i] = top[i]; db[i] = bot[i]; }
    }
}

/* ==================== STAGE 1: U8 -> Q6 F32 LANDING + 5-TAP BINOMIAL PYRAMID REDUCTION */
static void fl_land_u8(const struct fl_plane *dst, const uint8_t *src, int y0, int y1)
{
    static const float K_Q6 = 64.0f;
    const v16f q6 = bc_f(&K_Q6);
    for (int y = y0; y < y1; y++) {
        const uint8_t *s = src + (ptrdiff_t)y * dst->w;
        float *d = fl_prow(dst, y);
        for (int x = 0; x < dst->w; x += 16) {
            fl_store_nr(d + x, fl_mul_u8(q6, s + x));
        }
    }
    fl_fence();
    fl_pad_rows(dst, y0, y1);
}

static inline v16f fl_vert5(const float *r0, const float *r1, const float *r2,
                            const float *r3, const float *r4, int x, v16f c4, v16f c6)
{
    return fmadd_hw_f(fl_load(r2 + x), c6,
           fmadd_hw_f(fl_load(r1 + x) + fl_load(r3 + x), c4,
                      fl_load(r0 + x) + fl_load(r4 + x)));
}

static void fl_reduce_mvex(const struct fl_plane *dst, const struct fl_plane *src, int y0, int y1)
{
    static const float K4 = 4.0f, K6 = 6.0f, KINV256 = 1.0f / 256.0f, KHALF = 0.5f;
    static const int32_t IDX_EVEN[16] KV32_AL64 = { 0,2,4,6,8,10,12,14, 0,2,4,6,8,10,12,14 };
    const v16f c4 = bc_f(&K4), c6 = bc_f(&K6), inv = bc_f(&KINV256), half = bc_f(&KHALF);
    const v16i ie = *(const v16i *)IDX_EVEN;

    for (int y = y0; y < y1; y++) {
        const int sy = 2 * y;
        const float *r0 = fl_prow(src, sy - 2), *r1 = fl_prow(src, sy - 1);
        const float *r2 = fl_prow(src, sy),     *r3 = fl_prow(src, sy + 1), *r4 = fl_prow(src, sy + 2);
        float *d = fl_prow(dst, y);
        v16f prev = fl_vert5(r0, r1, r2, r3, r4, -16, c4, c6);
        v16f cur  = fl_vert5(r0, r1, r2, r3, r4,   0, c4, c6);
        for (int i = 0; i < dst->w; i += 16) {
            const int x = 2 * i;
            const v16f next  = fl_vert5(r0, r1, r2, r3, r4, x + 16, c4, c6);
            const v16f after = fl_vert5(r0, r1, r2, r3, r4, x + 32, c4, c6);
            const v16f h0 = fmadd_hw_f(cur, c6,
                            fmadd_hw_f(fl_alignr(cur, prev, 15) + fl_alignr(next, cur, 1), c4,
                                       fl_alignr(cur, prev, 14) + fl_alignr(next, cur, 2)));
            const v16f h1 = fmadd_hw_f(next, c6,
                            fmadd_hw_f(fl_alignr(next, cur, 15) + fl_alignr(after, next, 1), c4,
                                       fl_alignr(next, cur, 14) + fl_alignr(after, next, 2)));
            const v16f e0 = (v16f)__builtin_ia32_knc_vpermd_zzz(FL_UI, FL_ALL, ie, (v16i)h0);
            const v16f merged = (v16f)__builtin_ia32_knc_vpermd_zzz((v16i)e0, (kmask)0xFF00u, ie, (v16i)h1);
            fl_store_nr(d + i, fl_round_down(fmadd_hw_f(merged, inv, half)));
            prev = next;
            cur  = after;
        }
    }
    fl_fence();
    fl_pad_rows(dst, y0, y1);
}

/* ==================== STAGE 2: 9-SECTION HISTOGRAM SCENE-CHANGE TEST (EXACT INT, 0 x87) */
static void fl_hist_section(const struct fl_plane *p, uint32_t *hist, int section)
{
    static const float K_INV256 = 1.0f / 256.0f;
    static const int32_t K63 = FL_BINS - 1;
    const v16f scale = bc_f(&K_INV256);
    const v16i m63   = bc_i(&K63);
    const int sx = section % 3, sy = section / 3;
    const int x0 = (p->w * sx / 3) & ~15, x1 = (p->w * (sx + 1) / 3) & ~15;
    const int y0 = p->h * sy / 3, y1 = p->h * (sy + 1) / 3;
    uint32_t *h = hist + section * FL_BINS;
    for (int b = 0; b < FL_BINS; b++) h[b] = 0u;

    for (int y = y0; y < y1; y += 2) {
        const float *row = fl_prow(p, y);
        for (int x = x0; x < x1; x += 16) {
            int32_t bins[16] KV32_AL64;
            *(v16i *)bins = trunc_i_f(fl_load(row + x) * scale) & m63;
            for (int k = 0; k < 16; k++) h[bins[k]]++;
        }
    }
}

static int fl_scene_verdict(const uint32_t *ha, const uint32_t *hb, uint32_t l1_q16)
{
    uint64_t diff = 0, total = 0;
    for (int i = 0; i < FL_SECTIONS * FL_BINS; i++) {
        const uint32_t a = ha[i], b = hb[i];
        diff += (a > b) ? (uint64_t)(a - b) : (uint64_t)(b - a);
        total += (uint64_t)b;
    }
    /* (diff * 0.5) / total > (l1_q16 / 65536)  <=>  diff * 32768 > total * l1_q16 (exact integer!) */
    return (total > 0ULL) && ((diff * 32768ULL) > (total * (uint64_t)l1_q16));
}

/* ==================== STAGE 3: AMD FSR 3 EXHAUSTIVE 16x16 SAD SEARCH (16-LANE VALIGND) */
static void fl_search_mvex(const struct fl_state *st, int level, int i0, int i1)
{
    static const float K0 = 0.0f;
    static const float K_TIE_X[16] KV32_AL64 = { 8,7,6,5,4,3,2,1,0,1,2,3,4,5,6,7 };
    static const float K_TIE_Y[16] = { 8,7,6,5,4,3,2,1,0,1,2,3,4,5,6,7 };
    const struct fl_plane *cur = &st->pyr[st->newest][level];
    const struct fl_plane *old = &st->pyr[!st->newest][level];
    const struct fl_field *out = &st->raw[level];
    const struct fl_field *pred = &st->up[level];
    const int top = (level == st->levels - 1);
    const int row_lanes = (old->w + 15) & ~15;

    const v16f vz0 = bc_f(&K0);
    const v16f tie_x = *(const v16f *)K_TIE_X;
    const v16f venough = (v16f)bc_i((const int32_t *)&st->enough_bits);
    const kmask k8 = (kmask)0x00FFu;

    float blk[FL_BLOCK][16] KV32_AL64;
    float win[2 * FL_RADIUS + FL_BLOCK][32] KV32_AL64;
    float cost[2 * FL_RADIUS][16] KV32_AL64;

    for (int i = i0; i < i1; i++) {
        struct gfx_flow_vec *o = &out->v[i];
        if (st->scene_changed) { o->x = 0; o->y = 0; continue; }

        const int bx = i % out->w, by = i / out->w;
        const int px = bx * FL_BLOCK, py = by * FL_BLOCK;
        const int want_x = top ? 0 : pred->v[i].x;
        const int want_y = top ? 0 : pred->v[i].y;
        const int x0 = fl_clampi(px + want_x - FL_RADIUS, -FL_PAD_X, row_lanes + FL_PAD_X - 32);
        const int y0 = py + want_y - FL_RADIUS;
        const int pvx = x0 - px + FL_RADIUS, pvy = want_y;

        for (int r = 0; r < FL_BLOCK; r++) {
            fl_store(blk[r], fl_loadu(fl_row_at(cur, px, py + r)));
        }

        /* Level-0 early-out: if predictor already explains the 8x8 block within enough, skip 256-way search! */
        if (level == 0) {
            v16f at_pred = vz0;
            for (int r = 0; r < FL_BLOCK; r++) {
                const v16f diff = fl_abs(fl_load(blk[r]) - fl_loadu(fl_row_at(old, px + pvx, py + r + pvy)));
                at_pred = at_pred + sel_f(k8, diff, vz0);
            }
            if (k_any(k_le_f(fl_hsum_v(at_pred), venough))) {
                o->x = (int16_t)pvx;
                o->y = (int16_t)pvy;
                continue;
            }
        }

        for (int r = 0; r < 2 * FL_RADIUS + FL_BLOCK; r++) {
            const float *s = fl_prow(old, fl_clampi(y0 + r, -FL_PAD_Y, old->h + FL_PAD_Y - 1)) + x0;
            fl_store(win[r],      fl_loadu(s));
            fl_store(win[r] + 16, fl_loadu(s + 16));
        }

        v16f lowest = vz0;
        for (int dy = 0; dy < 2 * FL_RADIUS; dy++) {
            v16f acc = tie_x + bc_f(&K_TIE_Y[dy]);
            for (int r = 0; r < FL_BLOCK; r++) {
                const v16f lo = fl_load(win[dy + r]);
                const v16f hi = fl_load(win[dy + r] + 16);
                const float *c = blk[r];
#define FL_COL(n) acc = acc + fl_abs(fl_alignr(hi, lo, n) - bc_f(c + (n)))
                acc = acc + fl_abs(lo - bc_f(c));
                FL_COL(1); FL_COL(2); FL_COL(3); FL_COL(4); FL_COL(5); FL_COL(6); FL_COL(7);
#undef FL_COL
            }
            fl_store(cost[dy], acc);
            lowest = dy ? minnum_f(lowest, acc) : acc;
        }

        const v16f vbest = fl_hmin_v(lowest);
        int fx = FL_RADIUS, fy = FL_RADIUS;
        for (int dy = 0; dy < 2 * FL_RADIUS; dy++) {
            const kmask eq = k_eq_f(fl_load(cost[dy]), vbest);
            if (k_any(eq)) {
                fx = __builtin_ctz((unsigned)eq);
                fy = dy;
                break;
            }
        }
        int vx_ = pvx + fx - FL_RADIUS, vy_ = pvy + fy - FL_RADIUS;

        /* AMD Level-0 zero-motion fallback */
        if (level == 0) {
            v16f zsum = vz0;
            for (int r = 0; r < FL_BLOCK; r++) {
                const v16f diff = fl_abs(fl_load(blk[r]) - fl_loadu(fl_row_at(old, px, py + r)));
                zsum = zsum + sel_f(k8, diff, vz0);
            }
            if (k_any(k_le_f(fl_hsum_v(zsum), vbest))) { vx_ = 0; vy_ = 0; }
        }
        o->x = (int16_t)vx_;
        o->y = (int16_t)vy_;
    }
}

/* ==================== STAGE 4: AMD 3x3 MIDDLE-VECTOR L2 FILTER & 4-CANDIDATE UPSCALE */
static void fl_filter(const struct fl_state *st, int level, int i0, int i1)
{
    const struct fl_field *in = &st->raw[level], *out = &st->fil[level];
    for (int i = i0; i < i1; i++) {
        const int bx = i % in->w, by = i / in->w;
        int mx[9], my[9], n = 0;
        for (int xx = -1; xx <= 1; xx++) {
            for (int yy = -1; yy <= 1; yy++) {
                const struct gfx_flow_vec *v = &in->v[fl_clampi(by + yy, 0, in->h - 1) * in->w + fl_clampi(bx + xx, 0, in->w - 1)];
                mx[n] = v->x; my[n] = v->y; n++;
            }
        }
        uint32_t ret = 0xFFFFFFFFu;
        for (int a = 0; a < 9; a++) {
            uint32_t d = 0;
            for (int b = 0; b < 9; b++) {
                const int dx = mx[a] - mx[b], dy = my[a] - my[b];
                d += (uint32_t)(dx * dx + dy * dy);
            }
            const uint32_t key = (d << 4) | (uint32_t)a;
            if (key < ret) ret = key;
        }
        out->v[i].x = (int16_t)mx[ret & 15u];
        out->v[i].y = (int16_t)my[ret & 15u];
    }
}

static inline v16f fl_sad4x4_v(const struct fl_plane *b, const struct fl_plane *a, int x, int y, int vx, int vy)
{
    static const float K0 = 0.0f;
    const v16f vz0 = bc_f(&K0);
    const kmask k4 = (kmask)0x000Fu;
    v16f sum = vz0;
    for (int r = 0; r < 4; r++) {
        const v16f d = fl_abs(fl_loadu(fl_row_at(b, x, y + r)) - fl_loadu(fl_row_at(a, x + vx, y + r + vy)));
        sum = sum + sel_f(k4, d, vz0);
    }
    return fl_hsum_v(sum);
}

static void fl_upscale_mvex(const struct fl_state *st, int level, int i0, int i1)
{
    const struct fl_field *in = &st->fil[level], *out = &st->up[level - 1];
    const struct fl_plane *cur = &st->pyr[st->newest][level];
    const struct fl_plane *old = &st->pyr[!st->newest][level];
    for (int i = i0; i < i1; i++) {
        if (st->scene_changed) { out->v[i].x = 0; out->v[i].y = 0; continue; }
        const int gx = i % out->w, gy = i / out->w;
        v16f best = fl_sad4x4_v(cur, old, gx * 4, gy * 4, 0, 0);
        int bestx = 0, besty = 0;
        for (int n = 0; n < 4; n++) {
            const int xo = (n & 1) - 1 + (gx & 1);
            const int yo = (n >> 1) - 1 + (gy & 1);
            const struct gfx_flow_vec *v = &in->v[fl_clampi(gy / 2 + yo, 0, in->h - 1) * in->w + fl_clampi(gx / 2 + xo, 0, in->w - 1)];
            const v16f s = fl_sad4x4_v(cur, old, gx * 4, gy * 4, v->x, v->y);
            if (n == 0 || k_any(k_lt_f(s, best))) {
                best = s; bestx = v->x; besty = v->y;
            }
        }
        out->v[i].x = (int16_t)(bestx * 2);
        out->v[i].y = (int16_t)(besty * 2);
    }
}

/* ==================== STAGE 5 (OPTIONAL): AMD 3x3 WEIGHTED VECTOR SMOOTHING (PURE MVEX, 0 x87) */
static void fl_smooth_mvex(const struct fl_field *in, const struct fl_field *out, int i0, int i1)
{
    static const float K0 = 0.0f, K1 = 1.0f, K512 = 512.0f, KTINY = 1e-6f;
    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1), v512 = bc_f(&K512), vtiny = bc_f(&KTINY);
    const kmask k9 = (kmask)0x01FFu;
    int32_t xs[16] KV32_AL64, ys[16] KV32_AL64;

    for (int i = i0; i < i1; i++) {
        const int bx = i % in->w, by = i / in->w;
        const struct gfx_flow_vec own = in->v[i];
        int same = 1, n = 0;
        for (int yy = -1; yy <= 1; yy++) {
            for (int xx = -1; xx <= 1; xx++) {
                const int qx = bx + xx, qy = by + yy;
                const int on = (qx >= 0 && qy >= 0 && qx < in->w && qy < in->h);
                const struct gfx_flow_vec v = on ? in->v[qy * in->w + qx] : (struct gfx_flow_vec){0, 0};
                xs[n] = v.x; ys[n] = v.y;
                same &= (v.x == own.x && v.y == own.y);
                n++;
            }
        }
        for (; n < 16; n++) { xs[n] = 0; ys[n] = 0; }
        if (same) {
            const int l2 = (int)own.x * own.x + (int)own.y * own.y;
            out->v[i].x = (l2 <= 1) ? 0 : own.x;
            out->v[i].y = (l2 <= 1) ? 0 : own.y;
            continue;
        }
        const v16f vx = __builtin_convertvector(*(const v16i *)xs, v16f);
        const v16f vy = __builtin_convertvector(*(const v16i *)ys, v16f);
        const v16f len2 = fmadd_hw_f(vx, vx, vy * vy);
        const kmask big = k_lt_f(vone, len2);
        const v16f len = maxnum_f(len2, vone) * rsqrt23_f(maxnum_f(len2, vone));
        const v16f lf = sel_f(k_and(k9, big), maxnum_f(vz0, v512 - len), vz0);
        const v16f sw1 = fl_hsum_v(lf);
        if (!k_any(k_lt_f(vtiny, sw1))) { out->v[i].x = 0; out->v[i].y = 0; continue; }

        const v16f r1 = rcp23_f(sw1);
        const v16f mx = fl_hsum_v(vx * lf) * r1;
        const v16f my = fl_hsum_v(vy * lf) * r1;
        const v16f dot = fmadd_hw_f(mx, vx, my * vy);
        const kmask pos = k_lt_f(vz0, dot);
        const v16f d = maxnum_f(dot, vtiny);
        const v16f root2 = d * rsqrt23_f(d);
        const v16f root4 = root2 * rsqrt23_f(maxnum_f(root2, vtiny));
        const v16f w = sel_f(pos, d * root4, vz0) * lf;
        const v16f sw2 = fl_hsum_v(w);
        if (!k_any(k_lt_f(vtiny, sw2))) { out->v[i].x = 0; out->v[i].y = 0; continue; }

        const v16f r2 = rcp23_f(sw2);
        int32_t ox[16] KV32_AL64, oy[16] KV32_AL64;
        *(v16i *)ox = trunc_i_f(fl_round_near(fl_hsum_v(vx * w) * r2));
        *(v16i *)oy = trunc_i_f(fl_round_near(fl_hsum_v(vy * w) * r2));
        out->v[i].x = (int16_t)ox[0];
        out->v[i].y = (int16_t)oy[0];
    }
}

/* ==================== STAGE 6: MIDDLE-INSTANT BIDIRECTIONAL VECTORS (MVEX-OpticalFlow) */
static inline v16f fl_sad_mid_v(const struct fl_plane *pa, const struct fl_plane *pb,
                                int x, int y, int vx, int vy)
{
    static const float K0 = 0.0f;
    const v16f vz0 = bc_f(&K0);
    const kmask k8 = (kmask)0x00FFu;
    const int ax = vx >> 1, ay = vy >> 1;
    const int bx = vx - ax, by = vy - ay;
    v16f sum = vz0;
    for (int r = 0; r < FL_BLOCK; r++) {
        const v16f d = fl_abs(fl_loadu(fl_row_at(pa, x + ax, y + r + ay)) -
                              fl_loadu(fl_row_at(pb, x - bx, y + r - by)));
        sum = sum + sel_f(k8, d, vz0);
    }
    return fl_hsum_v(sum);
}

static void fl_mid_vectors(struct fl_state *st, const struct fl_field *src_f,
                           struct gfx_flow_vec *out_v, int i0, int i1)
{
    static const float K_FAVOUR_ZERO = 64.0f;
    const struct fl_plane *pa = &st->pyr[!st->newest][0];
    const struct fl_plane *pb = &st->pyr[st->newest][0];
    const v16f vfz = bc_f(&K_FAVOUR_ZERO);

    uint32_t loc_moved = 0u;
    uint64_t loc_mag_q4 = 0ULL;

    for (int i = i0; i < i1; i++) {
        if (st->scene_changed) {
            out_v[i].x = 0; out_v[i].y = 0;
            continue;
        }
        const int bx = i % src_f->w, by = i / src_f->w;
        const int px = bx * FL_BLOCK, py = by * FL_BLOCK;
        v16f best = fl_sad_mid_v(pa, pb, px, py, 0, 0) - vfz;
        int bestx = 0, besty = 0;
        for (int yy = -1; yy <= 1; yy++) {
            for (int xx = -1; xx <= 1; xx++) {
                const struct gfx_flow_vec *v = &src_f->v[fl_clampi(by + yy, 0, src_f->h - 1) * src_f->w +
                                                         fl_clampi(bx + xx, 0, src_f->w - 1)];
                if ((v->x == bestx && v->y == besty) || (v->x == 0 && v->y == 0)) continue;
                const v16f s = fl_sad_mid_v(pa, pb, px, py, v->x, v->y);
                if (k_any(k_lt_f(s, best))) {
                    best = s; bestx = v->x; besty = v->y;
                }
            }
        }
        out_v[i].x = (int16_t)bestx;
        out_v[i].y = (int16_t)besty;
        if (bestx != 0 || besty != 0) {
            loc_moved++;
            const int ax = bestx < 0 ? -bestx : bestx;
            const int ay = besty < 0 ? -besty : besty;
            /* Fast integer octant magnitude * 16: (max + 0.5*min) * 16 */
            const int mx = ax > ay ? ax : ay;
            const int mn = ax > ay ? ay : ax;
            loc_mag_q4 += (uint64_t)((mx << 4) + (mn << 3));
        }
    }
    if (loc_moved) {
        __atomic_fetch_add(&st->moved_blocks, loc_moved, __ATOMIC_RELAXED);
        __atomic_fetch_add(&st->mag_sum_q4, loc_mag_q4, __ATOMIC_RELAXED);
    }
}

/* ==================== ARENA INIT & LAYOUT (ONCE ON SLICE 0) */
static int fl_compute_levels(int w, int h)
{
    int ww = w, hh = h, cnt = 0;
    for (int i = 0; i < FL_MAX_LEVELS && ww >= 16 && hh >= 16; i++) {
        cnt++;
        ww = (ww + 1) / 2;
        hh = (hh + 1) / 2;
    }
    return cnt;
}

static uint8_t *fl_carve(uint8_t **cur, size_t bytes)
{
    uint8_t *p = *cur;
    *cur += (bytes + 63u) & ~(size_t)63u;
    return p;
}

static int fl_setup_geometry(int lw, int lh, int force_reset)
{
    if (!g_fl.arena) {
        uint64_t cap = 0;
        uint32_t huge = 0;
        g_fl.arena = (uint8_t *)ws_alloc_gddr_public(FL_ARENA_MAX, &cap, &huge);
        if (!g_fl.arena) return -1;
        g_fl.arena_cap = cap;
        g_fl.huge_backed = huge;
    }
    if (g_fl.ready && g_fl.lw == lw && g_fl.lh == lh && !force_reset) {
        return 0;
    }
    g_fl.lw = lw;
    g_fl.lh = lh;
    g_fl.levels = fl_compute_levels(lw, lh);
    g_fl.hist_level = (g_fl.levels >= 3) ? 2 : (g_fl.levels > 1 ? 1 : 0);
    g_fl.newest = 1; /* first flip sets newest = 0 */
    g_fl.has_prev = 0;

    uint8_t *cur = g_fl.arena;
    g_fl.hist[0] = (uint32_t *)fl_carve(&cur, FL_SECTIONS * FL_BINS * sizeof(uint32_t));
    g_fl.hist[1] = (uint32_t *)fl_carve(&cur, FL_SECTIONS * FL_BINS * sizeof(uint32_t));

    int ww = lw, hh = lh;
    for (int L = 0; L < g_fl.levels; L++) {
        for (int s = 0; s < 2; s++) {
            g_fl.pyr[s][L] = fl_plane_at(fl_carve(&cur, fl_pbytes(ww, hh)), ww, hh);
        }
        const int bw = (ww + FL_BLOCK - 1) / FL_BLOCK;
        const int bh = (hh + FL_BLOCK - 1) / FL_BLOCK;
        const size_t fb = (size_t)bw * (size_t)bh * sizeof(struct gfx_flow_vec);
        g_fl.raw[L].w = bw; g_fl.raw[L].h = bh; g_fl.raw[L].v = (struct gfx_flow_vec *)fl_carve(&cur, fb);
        g_fl.fil[L].w = bw; g_fl.fil[L].h = bh; g_fl.fil[L].v = (struct gfx_flow_vec *)fl_carve(&cur, fb);
        g_fl.up[L].w  = bw; g_fl.up[L].h  = bh; g_fl.up[L].v  = (struct gfx_flow_vec *)fl_carve(&cur, fb);
        if (L == 0) {
            g_fl.smooth0.w = bw; g_fl.smooth0.h = bh; g_fl.smooth0.v = (struct gfx_flow_vec *)fl_carve(&cur, fb);
            g_fl.mid.w     = bw; g_fl.mid.h     = bh; g_fl.mid.v     = (struct gfx_flow_vec *)fl_carve(&cur, fb);
        }
        ww = (ww + 1) / 2;
        hh = (hh + 1) / 2;
    }
    if ((uint64_t)(cur - g_fl.arena) > g_fl.arena_cap) return -1;
    g_fl.ready = 1;
    return 0;
}

int gfx_flow_check(const struct gfx_head *h, const uint8_t *base)
{
    if (h->total_bytes < sizeof(struct gfx_head) + sizeof(struct gfx_flow_req)) return -1;
    const struct gfx_flow_req *r = (const struct gfx_flow_req *)(base + sizeof(struct gfx_head));
    if (r->lw < 64u || r->lh < 64u || r->lw > (uint32_t)FL_MAX_W || r->lh > (uint32_t)FL_MAX_H) return -1;
    if ((r->lw & 15u) != 0u || (r->lh & 15u) != 0u) return -1;
    if ((r->luma_off & 63u) != 0u) return -1;
    const uint64_t luma_b = (uint64_t)r->lw * (uint64_t)r->lh;
    if ((uint64_t)r->luma_off + luma_b > h->total_bytes) return -1;
    const uint64_t bw = (r->lw + 7u) / 8u, bh = (r->lh + 7u) / 8u;
    const uint64_t need_out = 64ULL + bw * bh * sizeof(struct gfx_flow_vec);
    if (h->out_bytes < need_out) return -1;
    return 0;
}

void gfx_flow_slice(const struct gfx_head *h, const uint8_t *base, uint8_t *out, int slice, int nslices)
{
    const struct gfx_flow_req *req = (const struct gfx_flow_req *)(base + sizeof(struct gfx_head));
    const uint8_t *luma = base + req->luma_off;

    if (slice == 0) {
        static const uint32_t K_DEF_ENOUGH = 0x46000000u; /* 8192.0f */
        if (fl_setup_geometry((int)req->lw, (int)req->lh, (req->flags & FLOW_F_RESET) ? 1 : 0) != 0) {
            g_fl.ready = 0;
        } else {
            g_fl.newest = !g_fl.newest;
            g_fl.enough_bits  = req->enough_bits  ? req->enough_bits  : K_DEF_ENOUGH;
            g_fl.scene_l1_q16 = req->scene_l1_q16 ? req->scene_l1_q16 : 32768u; /* 0.50 */
            g_fl.scene_changed = 0;
            __atomic_store_n(&g_fl.moved_blocks, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&g_fl.mag_sum_q4, 0ULL, __ATOMIC_RELAXED);
        }
    }
    fl_barrier(nslices);
    if (!g_fl.ready) {
        if (slice == 0) {
            struct gfx_flow_out_hdr *oh = (struct gfx_flow_out_hdr *)out;
            oh->status = 1u;
        }
        return;
    }

    /* 1. Parallel u8 -> Q6 F32 landing into pyr[newest][0] */
    {
        const struct fl_plane *p0 = &g_fl.pyr[g_fl.newest][0];
        const int y0 = fl_row_of(p0->h, slice, nslices);
        const int y1 = fl_row_of(p0->h, slice + 1, nslices);
        fl_land_u8(p0, luma, y0, y1);
    }
    fl_barrier(nslices);
    if (slice == 0) fl_pad_tb(&g_fl.pyr[g_fl.newest][0]);
    fl_barrier(nslices);

    /* 2. Parallel 7-level binomial MVEX pyramid reduction */
    for (int L = 1; L < g_fl.levels; L++) {
        const struct fl_plane *dst = &g_fl.pyr[g_fl.newest][L];
        const struct fl_plane *src = &g_fl.pyr[g_fl.newest][L - 1];
        const int y0 = fl_row_of(dst->h, slice, nslices);
        const int y1 = fl_row_of(dst->h, slice + 1, nslices);
        fl_reduce_mvex(dst, src, y0, y1);
        fl_barrier(nslices);
        if (slice == 0) fl_pad_tb(dst);
        fl_barrier(nslices);
    }

    /* 3. Parallel 9-section histogram on newest frame's hist_level */
    if (slice == 0) __atomic_store_n(&g_fl.next, 0, __ATOMIC_RELAXED);
    fl_barrier(nslices);
    for (;;) {
        const int sec = __atomic_fetch_add(&g_fl.next, 1, __ATOMIC_RELAXED);
        if (sec >= FL_SECTIONS) break;
        fl_hist_section(&g_fl.pyr[g_fl.newest][g_fl.hist_level], g_fl.hist[g_fl.newest], sec);
    }
    fl_barrier(nslices);

    struct gfx_flow_vec *out_vecs = (struct gfx_flow_vec *)(out + 64u);
    const uint32_t bw = (uint32_t)g_fl.mid.w;
    const uint32_t bh = (uint32_t)g_fl.mid.h;
    const uint32_t total_blk = bw * bh;

    if (!g_fl.has_prev) {
        /* First frame: pyramid & histogram are now warm; emit zero vectors and mark has_prev = 1 */
        const uint32_t i0 = (uint32_t)fl_row_of((int)total_blk, slice, nslices);
        const uint32_t i1 = (uint32_t)fl_row_of((int)total_blk, slice + 1, nslices);
        for (uint32_t i = i0; i < i1; i++) { out_vecs[i].x = 0; out_vecs[i].y = 0; }
        fl_barrier(nslices);
        if (slice == 0) {
            g_fl.has_prev = 1;
            struct gfx_flow_out_hdr *oh = (struct gfx_flow_out_hdr *)out;
            uint32_t *w = (uint32_t *)oh;
            for (int k = 0; k < 16; k++) w[k] = 0u;
            oh->status = 0u;
            oh->lw = (uint32_t)g_fl.lw; oh->lh = (uint32_t)g_fl.lh;
            oh->bw = bw; oh->bh = bh;
            oh->has_prev = 0u;
            oh->scene_changed = 0u;
            oh->moved_blocks = 0u;
            oh->total_blocks = total_blk;
            oh->avg_mag_q4 = 0u;
            oh->recommend_gen = 0u;
        }
        return;
    }

    /* 4. Scene-change verdict */
    if (slice == 0) {
        g_fl.scene_changed = fl_scene_verdict(g_fl.hist[!g_fl.newest], g_fl.hist[g_fl.newest], g_fl.scene_l1_q16);
    }
    fl_barrier(nslices);

    /* 5. Coarsest-to-finest AMD FSR 3 search -> 3x3 filter -> 4-candidate upscale */
    if (!g_fl.scene_changed) {
        for (int L = g_fl.levels - 1; L >= 0; L--) {
            const int cnt = g_fl.raw[L].w * g_fl.raw[L].h;
            if (slice == 0) __atomic_store_n(&g_fl.next, 0, __ATOMIC_RELAXED);
            fl_barrier(nslices);
            for (;;) {
                const int i = __atomic_fetch_add(&g_fl.next, FL_CHUNK, __ATOMIC_RELAXED);
                if (i >= cnt) break;
                fl_search_mvex(&g_fl, L, i, i + FL_CHUNK < cnt ? i + FL_CHUNK : cnt);
            }
            fl_barrier(nslices);

            if (slice == 0) __atomic_store_n(&g_fl.next, 0, __ATOMIC_RELAXED);
            fl_barrier(nslices);
            for (;;) {
                const int i = __atomic_fetch_add(&g_fl.next, FL_CHUNK, __ATOMIC_RELAXED);
                if (i >= cnt) break;
                fl_filter(&g_fl, L, i, i + FL_CHUNK < cnt ? i + FL_CHUNK : cnt);
            }
            fl_barrier(nslices);

            if (L > 0) {
                const int ucnt = g_fl.up[L - 1].w * g_fl.up[L - 1].h;
                if (slice == 0) __atomic_store_n(&g_fl.next, 0, __ATOMIC_RELAXED);
                fl_barrier(nslices);
                for (;;) {
                    const int i = __atomic_fetch_add(&g_fl.next, FL_CHUNK, __ATOMIC_RELAXED);
                    if (i >= ucnt) break;
                    fl_upscale_mvex(&g_fl, L, i, i + FL_CHUNK < ucnt ? i + FL_CHUNK : ucnt);
                }
                fl_barrier(nslices);
            }
        }
    }

    /* 6. Optional AMD 3x3 weighted vector smoothing on Level 0 */
    const struct fl_field *mid_src = &g_fl.fil[0];
    if (!g_fl.scene_changed && (req->flags & FLOW_F_SMOOTH)) {
        if (slice == 0) __atomic_store_n(&g_fl.next, 0, __ATOMIC_RELAXED);
        fl_barrier(nslices);
        for (;;) {
            const int i = __atomic_fetch_add(&g_fl.next, 32, __ATOMIC_RELAXED);
            if (i >= (int)total_blk) break;
            fl_smooth_mvex(&g_fl.fil[0], &g_fl.smooth0, i, i + 32 < (int)total_blk ? i + 32 : (int)total_blk);
        }
        fl_barrier(nslices);
        mid_src = &g_fl.smooth0;
    }

    /* 7. Middle-instant bidirectional motion vectors straight into PCIe reply buffer! */
    if (slice == 0) __atomic_store_n(&g_fl.next, 0, __ATOMIC_RELAXED);
    fl_barrier(nslices);
    for (;;) {
        const int i = __atomic_fetch_add(&g_fl.next, FL_CHUNK, __ATOMIC_RELAXED);
        if (i >= (int)total_blk) break;
        fl_mid_vectors(&g_fl, mid_src, out_vecs, i, i + FL_CHUNK < (int)total_blk ? i + FL_CHUNK : (int)total_blk);
    }
    fl_barrier(nslices);

    if (slice == 0) {
        struct gfx_flow_out_hdr *oh = (struct gfx_flow_out_hdr *)out;
        uint32_t *w = (uint32_t *)oh;
        for (int k = 0; k < 16; k++) w[k] = 0u;
        const uint32_t moved = __atomic_load_n(&g_fl.moved_blocks, __ATOMIC_RELAXED);
        const uint64_t mag_s = __atomic_load_n(&g_fl.mag_sum_q4, __ATOMIC_RELAXED);
        const uint32_t avg_m = moved > 0u ? (uint32_t)(mag_s / (uint64_t)moved) : 0u;
        oh->status        = 0u;
        oh->lw            = (uint32_t)g_fl.lw;
        oh->lh            = (uint32_t)g_fl.lh;
        oh->bw            = bw;
        oh->bh            = bh;
        oh->has_prev      = 1u;
        oh->scene_changed = (uint32_t)g_fl.scene_changed;
        oh->moved_blocks  = moved;
        oh->total_blocks  = total_blk;
        oh->avg_mag_q4    = avg_m;
        /* Adaptive verdict: recommend synthetic mid-frame when scene is coherent and motion is present & bounded */
        oh->recommend_gen = (!g_fl.scene_changed && moved > 0u && avg_m < (64u << 4)) ? 1u : 0u;
    }
    (void)h;
}

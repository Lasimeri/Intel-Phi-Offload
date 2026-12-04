/* carve.c: Phase 3 16-lane pure-FP32 MVEX cave & canyon ellipsoid carver.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "carve.h"
#include "kncv.h"

static const int32_t CARVE_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
static const float KF_HALF_C = 0.5f;
static const float KF_ONE_C  = 1.0f;

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

int dp_carve_check(const void *params, uint64_t len)
{
    if (!params || !aligned64((uintptr_t)params) || len < sizeof(struct dp_carve_params) || !aligned64(len)) return -1;
    const struct dp_carve_params *p = (const struct dp_carve_params *)params;
    if (p->magic != DP_CARVE_MAGIC || p->version != DP_CARVE_VERSION || p->size != len) return -1;
    if (p->height < 16u || p->height > 4096u || (p->height & 15u)) return -1;
    if (p->n_ellip > DP_CARVE_MAX_ELLIP || p->nstates < 1u || p->nstates > 65536u) return -1;
    if (p->cave_air_id >= p->nstates || p->lava_id >= p->nstates) return -1;
    if (!span_ok(p->classes_off, p->nstates, len)) return -1;
    if (p->n_ellip > 0u && !span_ok(p->ellip_off, (uint64_t)p->n_ellip * sizeof(struct dp_carve_ellip), len)) return -1;
    return 0;
}

/* 16-row MVEX water-halo check: returns 1 if any fluid block exists in the expanded bounding box. */
static int has_water_mvex(const uint16_t *blocks, const uint8_t *classes, int32_t nstates, int32_t H,
                          const struct dp_carve_ellip *e)
{
    static const int32_t KZERO = 0, KFL = (int32_t)DP_CF_FLUID;
    const v16i zero = bc_i(&KZERO);
    const v16i vmax = bc_i(&nstates);
    const v16i mfl  = bc_i(&KFL);
    const v16i iota = *(const v16i *)CARVE_IOTA;

    int32_t x0 = e->min_lx > 0 ? e->min_lx - 1 : 0;
    int32_t x1 = e->max_lx < 15 ? e->max_lx + 1 : 15;
    int32_t z0 = e->min_lz > 0 ? e->min_lz - 1 : 0;
    int32_t z1 = e->max_lz < 15 ? e->max_lz + 1 : 15;
    int32_t y0 = e->min_ly > 0 ? e->min_ly - 1 : 0;
    int32_t y1 = e->max_ly + 1 < H ? e->max_ly + 1 : H - 1;
    if (x0 > x1 || z0 > z1 || y0 > y1) return 0;

    const v16i vy0 = bc_i(&y0);
    const v16i vy1 = bc_i(&y1);
    const int32_t sl0 = y0 & ~15;

    for (int32_t lz = z0; lz <= z1; lz++) {
        for (int32_t lx = x0; lx <= x1; lx++) {
            const uint16_t *col = blocks + (lz * 16 + lx) * H;
            for (int32_t row = sl0; row <= y1; row += 16) {
                const v16i rvec = bc_i(&row) + iota;
                const kmask in_y = k_and(k_not(k_lt_i(rvec, vy0)), k_not(k_lt_i(vy1, rvec)));
                const v16i ids = ld_u16_i(col + row);
                const kmask ok = k_and(in_y, k_lt_i(ids, vmax));
                const v16i flg = sel_i(ok, gather_u8(classes, sel_i(ok, ids, zero)), zero);
                if (k_any(k_not(k_eq_i(flg & mfl, zero)))) return 1;
            }
        }
    }
    return 0;
}

int dp_carve_chunk(const void *params, uint16_t *blocks, struct dp_carve_stats *st)
{
    if (!params || !blocks || !aligned64((uintptr_t)params) || !aligned64((uintptr_t)blocks)) return -3;
    const struct dp_carve_params *p = (const struct dp_carve_params *)params;
    const uint8_t *base = (const uint8_t *)params;
    const uint8_t *classes = base + p->classes_off;
    const struct dp_carve_ellip *ellips = (const struct dp_carve_ellip *)(base + p->ellip_off);

    static const int32_t KZERO = 0, KCARV = (int32_t)DP_CF_CARVABLE;
    const v16i zero  = bc_i(&KZERO);
    const v16i mcarv = bc_i(&KCARV);
    const v16i iota  = *(const v16i *)CARVE_IOTA;
    const v16f half  = bc_f(&KF_HALF_C);
    const v16f one   = bc_f(&KF_ONE_C);

    const int32_t H = (int32_t)p->height;
    const int32_t nstates = (int32_t)p->nstates;
    const int32_t min_y = p->min_y;
    const int32_t cave_air = (int32_t)p->cave_air_id;
    const int32_t lava_id = (int32_t)p->lava_id;
    const int32_t lava_lvl = p->lava_level;
    const v16i vmax = bc_i(&nstates);
    const v16i vcave = bc_i(&cave_air);
    const v16i vlava = bc_i(&lava_id);
    const v16i vllvl = bc_i(&lava_lvl);

    uint64_t n_run = 0, n_skip = 0, n_carved = 0;

    for (uint32_t ei = 0; ei < p->n_ellip; ei++) {
        const struct dp_carve_ellip *e = &ellips[ei];
        int32_t x0 = e->min_lx < 0 ? 0 : e->min_lx;
        int32_t x1 = e->max_lx > 15 ? 15 : e->max_lx;
        int32_t z0 = e->min_lz < 0 ? 0 : e->min_lz;
        int32_t z1 = e->max_lz > 15 ? 15 : e->max_lz;
        int32_t y0 = e->min_ly < 0 ? 0 : e->min_ly;
        int32_t y1 = e->max_ly >= H ? H - 1 : e->max_ly;
        if (x0 > x1 || z0 > z1 || y0 > y1) continue;

        n_run++;
        if (has_water_mvex(blocks, classes, nstates, H, e)) {
            n_skip++;
            continue;
        }

        const v16f vcx = bc_f(&e->cx);
        const v16f vcy = bc_f(&e->cy);
        const v16f vcz = bc_f(&e->cz);
        const v16f virx = bc_f(&e->inv_rx);
        const v16f viry = bc_f(&e->inv_ry);
        const v16f virz = bc_f(&e->inv_rz);
        const v16f vflr = bc_f(&e->floor_y);
        const v16f vysc = bc_f(&e->y_scale);
        const v16i vy0 = bc_i(&y0);
        const v16i vy1 = bc_i(&y1);
        const int32_t sl0 = y0 & ~15;

        for (int32_t lz = z0; lz <= z1; lz++) {
            const int32_t wz = p->z0 + lz;
            const v16f dz = (__builtin_convertvector(bc_i(&wz), v16f) + half - vcz) * virz;
            const v16f dz2 = dz * dz;
            for (int32_t lx = x0; lx <= x1; lx++) {
                const int32_t wx = p->x0 + lx;
                const v16f dx = (__builtin_convertvector(bc_i(&wx), v16f) + half - vcx) * virx;
                const v16f xz2 = fmadd_f(dx, dx, dz2);
                if (!k_any(k_lt_f(xz2, one))) continue; /* column outside horizontal ellipse */

                uint16_t *col = blocks + (lz * 16 + lx) * H;
                for (int32_t row = sl0; row <= y1; row += 16) {
                    const v16i rvec = bc_i(&row) + iota;
                    const kmask in_y = k_and(k_not(k_lt_i(rvec, vy0)), k_not(k_lt_i(vy1, rvec)));
                    const v16i wy = rvec + bc_i(&min_y);
                    const v16f dy = (__builtin_convertvector(wy, v16f) + half - vcy) * viry;
                    const v16f dys = dy * vysc;
                    const v16f d2 = fmadd_f(dys, dys, xz2);
                    const kmask inside = k_and(in_y, k_and(k_lt_f(d2, one), k_lt_f(vflr, dy)));
                    if (!k_any(inside)) continue;

                    const v16i ids = ld_u16_i(col + row);
                    const kmask valid = k_and(inside, k_lt_i(ids, vmax));
                    const v16i flg = sel_i(valid, gather_u8(classes, sel_i(valid, ids, zero)), zero);
                    const kmask hit = k_and(valid, k_not(k_eq_i(flg & mcarv, zero)));
                    if (!k_any(hit)) continue;

                    const kmask is_lava = k_not(k_lt_i(vllvl, wy));
                    const v16i repl = sel_i(is_lava, vlava, vcave);
                    const v16i out_ids = sel_i(hit, repl, ids);
                    st_u16_i(col + row, out_ids);
                    n_carved += k_popcnt(hit);
                }
            }
        }
    }

    if (st) {
        st->ellipsoids_run += n_run;
        st->ellipsoids_water_skipped += n_skip;
        st->blocks_carved += n_carved;
    }
    return 0;
}

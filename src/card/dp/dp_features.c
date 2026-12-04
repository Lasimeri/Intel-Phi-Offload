/* features.c: Phase 4 16-lane MVEX ellipsoid ore blobs & 16-column feature masks.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "dp_features.h"
#include "kncv32.h"

static const int32_t FEAT_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
static const float KF_HALF_F = 0.5f;
static const float KF_ONE_F  = 1.0f;

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

int dp_feat_check(const void *params, uint64_t len)
{
    if (!params || !aligned64((uintptr_t)params) || len < sizeof(struct dp_feat_params) || !aligned64(len)) return -1;
    const struct dp_feat_params *p = (const struct dp_feat_params *)params;
    if (p->magic != DP_FEAT_MAGIC || p->version != DP_FEAT_VERSION || p->size != len) return -1;
    if (p->height < 16u || p->height > 4096u || (p->height & 15u)) return -1;
    if (p->n_blobs > DP_FEAT_MAX_BLOBS || p->n_veg > 256u || p->nstates < 1u || p->nstates > 65536u) return -1;
    if (!span_ok(p->classes_off, p->nstates, len)) return -1;
    if (p->n_blobs > 0u && !span_ok(p->blobs_off, (uint64_t)p->n_blobs * sizeof(struct dp_ore_blob), len)) return -1;
    if (p->n_veg > 0u) {
        if (!span_ok(p->veg_off, (uint64_t)p->n_veg * sizeof(struct dp_veg_rule), len)) return -1;
        if (!span_ok(p->biomes_off, 256u, len) || !span_ok(p->hm_off, 1024u, len)) return -1;
    }
    return 0;
}

int dp_feat_run(const void *params, uint16_t *blocks, struct dp_feat_out_hdr *hdr,
                int32_t *out_pos, int32_t *out_state, int32_t *out_veg_pos, int32_t *out_veg_id)
{
    if (!params || !blocks || !hdr || !aligned64((uintptr_t)params) || !aligned64((uintptr_t)blocks)) return -3;
    const struct dp_feat_params *p = (const struct dp_feat_params *)params;
    const uint8_t *base = (const uint8_t *)params;
    const uint8_t *classes = base + p->classes_off;
    const struct dp_ore_blob *blobs = (const struct dp_ore_blob *)(base + p->blobs_off);

    static const int32_t KZERO = 0, KDEEP = (int32_t)DP_FF_DEEP_ORE_REPL;
    const v16i zero  = bc_i(&KZERO);
    const v16i mdeep = bc_i(&KDEEP);
    const v16i iota  = *(const v16i *)FEAT_IOTA;
    const v16f half  = bc_f(&KF_HALF_F);
    const v16f one   = bc_f(&KF_ONE_F);

    const int32_t H = (int32_t)p->height;
    const int32_t nstates = (int32_t)p->nstates;
    const int32_t min_y = p->min_y;
    const v16i vmax = bc_i(&nstates);

    uint32_t n_ore = 0, overflow = 0;
    const uint32_t cap = p->max_edits;

    /* ---- Stage A: 16-Lane MVEX Ellipsoid Ore Blobs + VPACKSTORELD Edit Compaction ---- */
    for (uint32_t bi = 0; bi < p->n_blobs; bi++) {
        const struct dp_ore_blob *b = &blobs[bi];
        int32_t x0 = b->min_lx < 0 ? 0 : b->min_lx;
        int32_t x1 = b->max_lx > 15 ? 15 : b->max_lx;
        int32_t z0 = b->min_lz < 0 ? 0 : b->min_lz;
        int32_t z1 = b->max_lz > 15 ? 15 : b->max_lz;
        int32_t y0 = b->min_ly < 0 ? 0 : b->min_ly;
        int32_t y1 = b->max_ly >= H ? H - 1 : b->max_ly;
        if (x0 > x1 || z0 > z1 || y0 > y1) continue;

        const v16f vcx  = bc_f(&b->cx),     vcy  = bc_f(&b->cy),     vcz  = bc_f(&b->cz);
        const v16f virx = bc_f(&b->inv_rx), viry = bc_f(&b->inv_ry), virz = bc_f(&b->inv_rz);
        const int32_t tmask = (int32_t)b->target_mask;
        const int32_t os_id = (int32_t)b->ore_stone_id;
        const int32_t od_id = (int32_t)b->ore_deep_id;
        const v16i vtmask = bc_i(&tmask);
        const v16i vos    = bc_i(&os_id);
        const v16i vod    = bc_i(&od_id);
        const v16i vy0    = bc_i(&y0), vy1 = bc_i(&y1);
        const int32_t sl0 = y0 & ~15;

        for (int32_t lz = z0; lz <= z1; lz++) {
            const int32_t wz = p->z0 + lz;
            const v16f dz = (__builtin_convertvector(bc_i(&wz), v16f) + half - vcz) * virz;
            const v16f dz2 = dz * dz;
            for (int32_t lx = x0; lx <= x1; lx++) {
                const int32_t wx = p->x0 + lx;
                const v16f dx = (__builtin_convertvector(bc_i(&wx), v16f) + half - vcx) * virx;
                const v16f xz2 = fmadd_f(dx, dx, dz2);
                if (!k_any(k_lt_f(xz2, one))) continue;

                uint16_t *col = blocks + (lz * 16 + lx) * H;
                const int32_t xz_bits = lx | (lz << 4);
                const v16i vxz = bc_i(&xz_bits);
                for (int32_t row = sl0; row <= y1; row += 16) {
                    const v16i rvec = bc_i(&row) + iota;
                    const kmask in_y = k_and(k_not(k_lt_i(rvec, vy0)), k_not(k_lt_i(vy1, rvec)));
                    const v16i wy = rvec + bc_i(&min_y);
                    const v16f dy = (__builtin_convertvector(wy, v16f) + half - vcy) * viry;
                    const v16f d2 = fmadd_f(dy, dy, xz2);
                    const kmask inside = k_and(in_y, k_lt_f(d2, one));
                    if (!k_any(inside)) continue;

                    const v16i ids = ld_u16_i(col + row);
                    const kmask valid = k_and(inside, k_lt_i(ids, vmax));
                    const v16i flg = sel_i(valid, gather_u8(classes, sel_i(valid, ids, zero)), zero);
                    const kmask hit = k_and(valid, k_not(k_eq_i(flg & vtmask, zero)));
                    if (!k_any(hit)) continue;

                    const kmask is_deep = k_not(k_eq_i(flg & mdeep, zero));
                    const v16i repl = sel_i(is_deep, vod, vos);
                    st_u16_i(col + row, sel_i(hit, repl, ids));

                    const uint32_t cnt = k_popcnt(hit);
                    if (out_pos && out_state) {
                        if (n_ore + cnt <= cap) {
                            const v16i packed_pos = vxz | (rvec << 8);
                            (void)packstore_i32(out_pos + n_ore, hit, packed_pos);
                            (void)packstore_i32(out_state + n_ore, hit, repl);
                        } else {
                            overflow = 1u;
                        }
                    }
                    n_ore += cnt;
                }
            }
        }
    }

    /* ---- Stage B: 16-Column Lockstep MVEX Biome/Height/Surface Feature Eligibility Masks ---- */
    uint32_t n_veg = 0;
    if (p->n_veg > 0u) {
        const struct dp_veg_rule *rules = (const struct dp_veg_rule *)(base + p->veg_off);
        const uint8_t *biomes = base + p->biomes_off;
        const int32_t *hm = (const int32_t *)(base + p->hm_off);
        static const int32_t K1 = 1, K31 = 31, K3 = 3, KAIR = (int32_t)DP_FF_AIR;
        const v16i vone = bc_i(&K1), v31 = bc_i(&K31), v3 = bc_i(&K3), mair = bc_i(&KAIR);

        for (uint32_t ri = 0; ri < p->n_veg; ri++) {
            const struct dp_veg_rule *r = &rules[ri];
            const v16i vmin_y = bc_i(&r->min_y), vmax_y = bc_i(&r->max_y);
            const int32_t smask = (int32_t)r->soil_mask;
            const v16i vsmask = bc_i(&smask);
            const uint32_t c24 = r->chance_u24;
            const v16u vc24 = bc_u(&c24);
            const int32_t fid = (int32_t)r->feature_id;
            const v16i vfid = bc_i(&fid);

            int32_t bmask4[16] KV32_AL64;
            for (int k = 0; k < 16; k++) bmask4[k] = (int32_t)r->biome_mask[k & 3];
            const v16i vbmask = *(const v16i *)bmask4;

            /* Process 16 columns per row lz = 0..15 in full 16-lane MVEX lockstep! */
            for (int32_t lz = 0; lz < 16; lz++) {
                const int32_t wz = p->z0 + lz;
                const v16i wx = bc_i(&p->x0) + iota;
                const v16i vwz = bc_i(&wz);
                const v16i y_surf = *(const v16i *)(hm + lz * 16);
                const v16i row_surf = y_surf - bc_i(&min_y);
                const v16i row_soil = row_surf - vone;

                /* Height + valid-soil-row + biome 128-bit bitmask test across 16 columns */
                kmask ok = k_and(k_not(k_lt_i(y_surf, vmin_y)), k_not(k_lt_i(vmax_y, y_surf)));
                ok = k_and(ok, k_and(k_not(k_lt_i(row_soil, zero)), k_lt_i(row_surf, bc_i(&H))));
                const v16i b16 = ld_u8_i(biomes + lz * 16);
                const v16i word = perm_i((b16 >> 5) & v3, vbmask);
                const v16i bit  = vone << (b16 & v31);
                ok = k_and(ok, k_not(k_eq_i(word & bit, zero)));
                if (!k_any(ok)) continue;

                /* Check soil block at (lx, row_soil, lz) and air headroom at (lx, row_surf, lz) */
                int32_t rsoil_a[16] KV32_AL64, rsurf_a[16] KV32_AL64;
                *(v16i *)rsoil_a = sel_i(ok, row_soil, zero);
                *(v16i *)rsurf_a = sel_i(ok, row_surf, zero);
                int32_t soil_ids_a[16] KV32_AL64, head_ids_a[16] KV32_AL64;
                for (int lx = 0; lx < 16; lx++) {
                    const uint16_t *col = blocks + (lz * 16 + lx) * H;
                    soil_ids_a[lx] = (int32_t)col[rsoil_a[lx]];
                    head_ids_a[lx] = (int32_t)col[rsurf_a[lx]];
                }
                const v16i sids = *(const v16i *)soil_ids_a;
                const v16i hids = *(const v16i *)head_ids_a;
                const v16i sflg = sel_i(k_lt_i(sids, vmax), gather_u8(classes, sel_i(k_lt_i(sids, vmax), sids, zero)), zero);
                const v16i hflg = sel_i(k_lt_i(hids, vmax), gather_u8(classes, sel_i(k_lt_i(hids, vmax), hids, zero)), zero);
                ok = k_and(ok, k_not(k_eq_i(sflg & vsmask, zero)));
                ok = k_and(ok, k_not(k_eq_i(hflg & mair, zero)));
                if (!k_any(ok)) continue;

                /* 16-lane Xoroshiro128++ positional roll */
                xoro16_t rng = xoro16_at(wx, y_surf, vwz, r->seed_lo, r->seed_hi);
                const v16u64 rv = xoro16_next(&rng);
                const v16u r24 = rv.hi >> 8; /* top 24 bits of 64-bit next_long */
                ok = k_and(ok, k_lt_u(r24, vc24));
                if (!k_any(ok)) continue;

                const uint32_t cnt = k_popcnt(ok);
                if (out_veg_pos && out_veg_id) {
                    if (n_veg + cnt <= cap) {
                        const int32_t lz_sh = lz << 4;
                        const v16i packed = iota | bc_i(&lz_sh) | (row_surf << 8);
                        (void)packstore_i32(out_veg_pos + n_veg, ok, packed);
                        (void)packstore_i32(out_veg_id + n_veg, ok, vfid);
                    } else {
                        overflow = 1u;
                    }
                }
                n_veg += cnt;
            }
        }
    }

    for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)hdr)[z] = 0u;
    hdr->n_ore_edits = n_ore;
    hdr->n_veg_spots = n_veg;
    hdr->overflow = overflow;
    return 0;
}

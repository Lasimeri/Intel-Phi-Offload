/* sim_fluid.c: Phase 4 16-Voxel Contiguous MVEX Water & Lava Fluid Physics Engine.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "sim_fluid.h"

static const int32_t FLD_IOTA[16] KV32_AL64  = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
static const int32_t FLD_ROTL1[16] KV32_AL64 = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,0 };
static const int32_t FLD_ROTL2[16] KV32_AL64 = { 2,3,4,5,6,7,8,9,10,11,12,13,14,15,0,1 };
static const int32_t FLD_R14[16] KV32_AL64   = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

int sim_fluid_check(const struct sim_fluid_req *req, uint64_t bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_FLUID_MAGIC || req->version != SIM_FLUID_VERSION) return -1;
    if (!span_ok(req->off_solid, SIM_FLUID_GRID_BYTES, bytes)) return -1;
    if (!span_ok(req->off_water, SIM_FLUID_GRID_BYTES, bytes)) return -1;
    if (!span_ok(req->off_lava,  SIM_FLUID_GRID_BYTES, bytes)) return -1;
    return 0;
}

/* Load interior [1..16], -X [0..15], +X [2..17] from a 32-byte-aligned row with ZERO unaligned loads! */
KV32_INLINE void load_row_neighbors(const uint8_t *row, v16i *out_xm, v16i *out_c, v16i *out_xp)
{
    static const int32_t K15 = 15, K14 = 14;
    const v16i iota  = *(const v16i *)FLD_IOTA;
    const v16i rot1  = *(const v16i *)FLD_ROTL1;
    const v16i rot2  = *(const v16i *)FLD_ROTL2;
    const v16i r14   = *(const v16i *)FLD_R14;
    const kmask m15  = k_eq_i(iota, bc_i(&K15));
    const kmask m145 = k_not(k_lt_i(iota, bc_i(&K14)));

    const v16i lo = ld_u8_i(row + 0);   /* bytes 0..15  (32B-aligned) */
    const v16i hi = ld_u8_i(row + 16);  /* bytes 16..31 (16B-aligned) */
    static const int32_t K0 = 0;
    *out_xm = lo;
    *out_c  = sel_i(m15,  perm_i(bc_i(&K0), hi), perm_i(rot1, lo));
    *out_xp = sel_i(m145, perm_i(r14, hi), perm_i(rot2, lo)); /* lane 14=hi[0]=byte16, lane 15=hi[1]=byte17 */
}

/* Load interior [1..16] only from a 32-byte-aligned row */
KV32_INLINE v16i load_row_mid(const uint8_t *row)
{
    static const int32_t K0 = 0, K15 = 15;
    const v16i iota = *(const v16i *)FLD_IOTA;
    const v16i rot1 = *(const v16i *)FLD_ROTL1;
    const kmask m15 = k_eq_i(iota, bc_i(&K15));
    const v16i lo = ld_u8_i(row + 0);
    const v16i hi = ld_u8_i(row + 16);
    return sel_i(m15, perm_i(bc_i(&K0), hi), perm_i(rot1, lo));
}

KV32_INLINE v16i vmax_i(v16i a, v16i b) { return sel_i(k_lt_i(a, b), b, a); }

/* Exact Minecraft FlowingFluid.getNewLiquid() across 16 contiguous voxels in pure MVEX INT32 */
KV32_INLINE v16i fluid_new_liquid16(v16i cur_raw, v16i xm, v16i xp, v16i zm, v16i zp,
                                    v16i above_raw, v16i below_raw, v16i below_solid,
                                    kmask is_solid, int32_t drop_off, int32_t inf_source)
{
    static const int32_t K0 = 0, K1 = 1, K2 = 2, K8 = 8, K15 = 15, KFALL = FLD_FALLING, KSRC_F = FLD_SOURCE | FLD_FALLING;
    const v16i zero = bc_i(&K0), one = bc_i(&K1), two = bc_i(&K2);
    const v16i v8 = bc_i(&K8), v15 = bc_i(&K15), vfall = bc_i(&KFALL);
    const v16i vdrop = bc_i(&drop_off);

    const v16i cur_l = cur_raw & v15;
    const kmask is_src = k_and(k_eq_i(cur_l, v8), k_eq_i(cur_raw & vfall, zero));

    /* Horizontal neighbor levels (0..8) and source counts */
    const v16i lxm = xm & v15, lxp = xp & v15, lzm = zm & v15, lzp = zp & v15;
    const v16i max_h = vmax_i(vmax_i(lxm, lxp), vmax_i(lzm, lzp));

    /* Count adjacent horizontal sources (level == 8 and not falling) */
    v16i src_cnt = zero;
    src_cnt += sel_i(k_and(k_eq_i(lxm, v8), k_eq_i(xm & vfall, zero)), one, zero);
    src_cnt += sel_i(k_and(k_eq_i(lxp, v8), k_eq_i(xp & vfall, zero)), one, zero);
    src_cnt += sel_i(k_and(k_eq_i(lzm, v8), k_eq_i(zm & vfall, zero)), one, zero);
    src_cnt += sel_i(k_and(k_eq_i(lzp, v8), k_eq_i(zp & vfall, zero)), one, zero);

    /* Infinite source conversion: >= 2 horizontal sources AND (below is solid OR below is source) */
    const kmask below_ok = k_or(k_not(k_eq_i(below_solid, zero)),
                                k_and(k_eq_i(below_raw & v15, v8), k_eq_i(below_raw & vfall, zero)));
    const kmask make_src = inf_source ? k_and(k_not(k_lt_i(src_cnt, two)), below_ok) : k_zero();

    /* Falling fluid from above: any fluid above (level > 0) turns this cell into 8 | FALLING */
    const kmask from_above = k_lt_i(zero, above_raw & v15);

    /* Normal horizontal spread decay: max(0, max_h - drop_off) */
    v16i decayed = vmax_i(max_h - vdrop, zero);

    /* Priority: solid -> 0; existing source or make_src -> 8; from_above -> 8|FALLING; else decayed */
    v16i res = sel_i(from_above, bc_i(&KSRC_F), decayed);
    res = sel_i(k_or(is_src, make_src), v8, res);
    res = sel_i(is_solid, zero, res);
    return res;
}

int sim_fluid_step(const struct sim_fluid_req *req, const uint8_t *in_buf,
                   uint8_t *next_water, uint8_t *next_lava,
                   struct sim_fluid_out_hdr *hdr, int32_t *out_pos, int32_t *out_val)
{
    if (!req || !in_buf || !hdr || !aligned64((uintptr_t)in_buf)) return -3;
    const uint8_t *solid = in_buf + req->off_solid;
    const uint8_t *water = in_buf + req->off_water;
    const uint8_t *lava  = in_buf + req->off_lava;

    const int32_t inf_water = (req->flags & FLD_F_INFINITE_WATER) ? 1 : 0;
    const int32_t lava_drop = (req->flags & FLD_F_NETHER_LAVA) ? 1 : 2;

    static const int32_t K0 = 0, K8 = 8, K15 = 15, KFALL = FLD_FALLING;
    static const int32_t R_OBS = FLD_REACT_OBSIDIAN, R_COB = FLD_REACT_COBBLESTONE, R_STN = FLD_REACT_STONE;
    const v16i zero = bc_i(&K0), v8 = bc_i(&K8), v15 = bc_i(&K15), vfall = bc_i(&KFALL);
    const v16i iota = *(const v16i *)FLD_IOTA;

    uint32_t n_deltas = 0, n_wc = 0, n_lc = 0, n_react = 0, overflow = 0;
    const uint32_t cap = req->max_deltas;

    for (uint32_t y = 1u; y <= 16u; y++) {
        for (uint32_t z = 1u; z <= 16u; z++) {
            const uint32_t r_cur = (y * 18u + z) * SIM_FLUID_ROW_STRIDE;
            const uint32_t r_zm  = (y * 18u + (z - 1u)) * SIM_FLUID_ROW_STRIDE;
            const uint32_t r_zp  = (y * 18u + (z + 1u)) * SIM_FLUID_ROW_STRIDE;
            const uint32_t r_ym  = ((y - 1u) * 18u + z) * SIM_FLUID_ROW_STRIDE;
            const uint32_t r_yp  = ((y + 1u) * 18u + z) * SIM_FLUID_ROW_STRIDE;

            const v16i s_mid = load_row_mid(solid + r_cur);
            const v16i s_blw = load_row_mid(solid + r_ym);
            const kmask is_sol = k_not(k_eq_i(s_mid, zero));

            /* Water neighbors & next state */
            v16i wxm, wc, wxp;
            load_row_neighbors(water + r_cur, &wxm, &wc, &wxp);
            const v16i wzm = load_row_mid(water + r_zm);
            const v16i wzp = load_row_mid(water + r_zp);
            const v16i wyp = load_row_mid(water + r_yp);
            const v16i wym = load_row_mid(water + r_ym);
            v16i nw = fluid_new_liquid16(wc, wxm, wxp, wzm, wzp, wyp, wym, s_blw, is_sol, 1, inf_water);

            /* Lava neighbors & next state */
            v16i lxm, lc, lxp;
            load_row_neighbors(lava + r_cur, &lxm, &lc, &lxp);
            const v16i lzm = load_row_mid(lava + r_zm);
            const v16i lzp = load_row_mid(lava + r_zp);
            const v16i lyp = load_row_mid(lava + r_yp);
            const v16i lym = load_row_mid(lava + r_ym);
            v16i nl = fluid_new_liquid16(lc, lxm, lxp, lzm, lzp, lyp, lym, s_blw, is_sol, lava_drop, 0);

            /* Water + Lava interaction rules (exact MC):
             * - Lava cell adjacent to water (or receiving water):
             *     * water from above onto lava -> STONE
             *     * lava source adjacent to water -> OBSIDIAN
             *     * flowing lava adjacent to water -> COBBLESTONE
             * Reaction clears both fluid levels at that voxel! */
            const kmask has_lava = k_lt_i(zero, nl & v15);
            const kmask wat_above = k_lt_i(zero, wyp & v15);
            const v16i wat_adj_or = (nw & v15) | (wxm & v15) | (wxp & v15) | (wzm & v15) | (wzp & v15);
            const kmask wat_touch = k_lt_i(zero, wat_adj_or);
            const kmask react = k_and(has_lava, k_or(wat_above, wat_touch));

            v16i rcode = zero;
            if (k_any(react)) {
                const kmask lava_src = k_and(k_eq_i(nl & v15, v8), k_eq_i(nl & vfall, zero));
                const v16i non_stone = sel_i(lava_src, bc_i(&R_OBS), bc_i(&R_COB));
                rcode = sel_i(react, sel_i(wat_above, bc_i(&R_STN), non_stone), zero);
                nw = sel_i(react, zero, nw);
                nl = sel_i(react, zero, nl);
            }

            if (next_water) {
                int32_t tmp[16] KV32_AL64;
                *(v16i *)tmp = nw;
                uint8_t *dst = next_water + r_cur + 1u;
                for (int k = 0; k < 16; k++) dst[k] = (uint8_t)tmp[k];
            }
            if (next_lava) {
                int32_t tmp[16] KV32_AL64;
                *(v16i *)tmp = nl;
                uint8_t *dst = next_lava + r_cur + 1u;
                for (int k = 0; k < 16; k++) dst[k] = (uint8_t)tmp[k];
            }

            const kmask wchg = k_not(k_eq_i(nw, wc));
            const kmask lchg = k_not(k_eq_i(nl, lc));
            const kmask any_chg = k_or(k_or(wchg, lchg), react);
            if (k_any(any_chg)) {
                n_wc += k_popcnt(wchg);
                n_lc += k_popcnt(lchg);
                n_react += k_popcnt(react);
                const uint32_t cnt = k_popcnt(any_chg);
                if (out_pos && out_val) {
                    if (n_deltas + cnt <= cap) {
                        const int32_t yz_bits = (int32_t)(((z - 1u) << 4) | ((y - 1u) << 8));
                        const v16i pos = iota | bc_i(&yz_bits);
                        const v16i val = nw | (nl << 8) | (rcode << 16);
                        (void)packstore_i32(out_pos + n_deltas, any_chg, pos);
                        (void)packstore_i32(out_val + n_deltas, any_chg, val);
                    } else {
                        overflow = 1u;
                    }
                }
                n_deltas += cnt;
            }
        }
    }

    for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)hdr)[z] = 0u;
    hdr->n_deltas = n_deltas;
    hdr->n_water_changes = n_wc;
    hdr->n_lava_changes = n_lc;
    hdr->n_reactions = n_react;
    hdr->overflow = overflow;
    return 0;
}

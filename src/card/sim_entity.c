/* sim_entity.c: Phase 4 16-Entity Padded-FP16 -> FP32 MVEX Physics & AABB Collision Kernel.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "sim_entity.h"

static const float KF_ZERO_E  = 0.0f;
static const float KF_EPS_E   = 0.003f;   /* MC LivingEntity zero-velocity cutoff */
static const float KF_MIN_E   = 0.0099999998f; /* MC cramming min separation 0.01f */
static const float KF_GRAV_A  = -0.08f;   /* MC air gravity */
static const float KF_GRAV_F  = -0.02f;   /* MC water/lava gravity */
static const float KF_DRAG_Y  = 0.98f;    /* MC Y air drag */
static const float KF_DRAG_XZ = 0.91f;    /* MC XZ air drag multiplier */
static const float KF_DRAG_W  = 0.80f;    /* MC water drag */
static const float KF_DRAG_L  = 0.50f;    /* MC lava drag */
static const float KF_TERM_Y  = -3.92f;   /* MC terminal downward velocity */
static const float KF_PUSH_K  = 0.05f;    /* MC entity push scale */
static const float KF_ONE_E   = 1.0f;
static const float KF_SKIN_E  = 0.001f;
static const int32_t KI_ABSM  = 0x7FFFFFFF;
static const int32_t ENT_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

KV32_INLINE v16f abs_f_e(v16f x) { return (v16f)((v16i)x & bc_i(&KI_ABSM)); }

int sim_ent_check(const struct sim_ent_req *req, uint64_t state_bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_ENT_MAGIC || req->version != SIM_ENT_VERSION) return -1;
    if (req->n_ent == 0u || req->n_ent > SIM_ENT_MAX) return -1;
    if (req->npad_f16 != KV32_PAD_F16(req->n_ent) || req->npad_i32 != KV32_PAD_F32(req->n_ent)) return -1;
    const uint64_t fb = (uint64_t)req->npad_f16 * 2u;
    const uint64_t ib = (uint64_t)req->npad_i32 * 4u;
    if (!span_ok(req->off_x, fb, state_bytes) || !span_ok(req->off_y, fb, state_bytes) || !span_ok(req->off_z, fb, state_bytes)) return -1;
    if (!span_ok(req->off_vx, fb, state_bytes) || !span_ok(req->off_vy, fb, state_bytes) || !span_ok(req->off_vz, fb, state_bytes)) return -1;
    if (!span_ok(req->off_hw, fb, state_bytes) || !span_ok(req->off_hh, fb, state_bytes) || !span_ok(req->off_slip, fb, state_bytes)) return -1;
    if (!span_ok(req->off_flags, ib, state_bytes)) return -1;
    return 0;
}

/* Sample 16-lane voxel solidity at integer block coords (bx, by, bz) via gather_u8. */
KV32_INLINE kmask sample_solid16(const struct sim_voxel_grid *g, const uint8_t *solid, v16i bx, v16i by, v16i bz)
{
    static const int32_t K0 = 0;
    const v16i zero = bc_i(&K0);
    if (!g || !solid) {
        /* Default infinite flat floor at y < oy (or y < 0 when g == NULL) */
        const int32_t floor_y = g ? g->oy : 0;
        return k_lt_i(by, bc_i(&floor_y));
    }
    const v16i lx = bx - bc_i(&g->ox);
    const v16i ly = by - bc_i(&g->oy);
    const v16i lz = bz - bc_i(&g->oz);
    const v16i vnx = bc_i(&g->nx), vny = bc_i(&g->ny), vnz = bc_i(&g->nz);
    const kmask in = k_and(k_and(k_not(k_lt_i(lx, zero)), k_lt_i(lx, vnx)),
                           k_and(k_and(k_not(k_lt_i(ly, zero)), k_lt_i(ly, vny)),
                                 k_and(k_not(k_lt_i(lz, zero)), k_lt_i(lz, vnz))));
    const v16i idx = sel_i(in, (lz * vnx + lx) * vny + ly, zero);
    const v16i val = sel_i(in, gather_u8(solid, idx), zero);
    return k_not(k_eq_i(val, zero));
}

int sim_ent_step(const struct sim_ent_req *req, uint8_t *state_buf,
                 const struct sim_voxel_grid *grid, const uint8_t *grid_base,
                 struct sim_ent_out_hdr *hdr, int32_t *out_pairs, uint32_t max_pairs)
{
    if (!req || !state_buf || !hdr || !aligned64((uintptr_t)state_buf)) return -3;
    f16_t *px   = (f16_t *)(state_buf + req->off_x);
    f16_t *py   = (f16_t *)(state_buf + req->off_y);
    f16_t *pz   = (f16_t *)(state_buf + req->off_z);
    f16_t *pvx  = (f16_t *)(state_buf + req->off_vx);
    f16_t *pvy  = (f16_t *)(state_buf + req->off_vy);
    f16_t *pvz  = (f16_t *)(state_buf + req->off_vz);
    const f16_t *phw  = (const f16_t *)(state_buf + req->off_hw);
    const f16_t *phh  = (const f16_t *)(state_buf + req->off_hh);
    const f16_t *pslp = (const f16_t *)(state_buf + req->off_slip);
    uint32_t *pflg    = (uint32_t *)(state_buf + req->off_flags);
    const uint8_t *solid = (grid && grid_base && grid->solid_off) ? (grid_base + grid->solid_off) : 0;

    static const int32_t K0 = 0;
    static const uint32_t F_GND = ENT_F_ON_GROUND, F_WAT = ENT_F_IN_WATER, F_LAV = ENT_F_IN_LAVA;
    static const uint32_t F_NOG = ENT_F_NO_GRAVITY, F_NOC = ENT_F_NO_CLIP, F_PSH = ENT_F_PUSHABLE;
    static const uint32_t F_CH  = ENT_F_COLLIDED_HORIZ, F_CV = ENT_F_COLLIDED_VERT;
    static const uint32_t F_CLR = ~(ENT_F_ON_GROUND | ENT_F_COLLIDED_HORIZ | ENT_F_COLLIDED_VERT);

    const v16f zero  = bc_f(&KF_ZERO_E);
    const v16f eps   = bc_f(&KF_EPS_E);
    const v16f one   = bc_f(&KF_ONE_E);
    const v16f skin  = bc_f(&KF_SKIN_E);
    const v16f gravA = bc_f(&KF_GRAV_A);
    const v16f gravF = bc_f(&KF_GRAV_F);
    const v16f dragY = bc_f(&KF_DRAG_Y);
    const v16f dragX = bc_f(&KF_DRAG_XZ);
    const v16f dragW = bc_f(&KF_DRAG_W);
    const v16f dragL = bc_f(&KF_DRAG_L);
    const v16f termY = bc_f(&KF_TERM_Y);
    const v16i izero = bc_i(&K0);
    const v16i iota  = *(const v16i *)ENT_IOTA;

    const uint32_t n = req->n_ent;
    const int32_t n_i32 = (int32_t)n;
    const v16i vn = bc_i(&n_i32);
    uint32_t grounded_cnt = 0;

    /* ---- Pass 1: 16-Entity Padded-FP16 -> FP32 Integration + Axis-Separated Voxel AABB Sweep ---- */
    for (uint32_t i = 0; i < n; i += 16u) {
        const int32_t i32 = (int32_t)i;
        const kmask live = k_lt_i(bc_i(&i32) + iota, vn);

        v16f x  = ld_f16(px + i);
        v16f y  = ld_f16(py + i);
        v16f z  = ld_f16(pz + i);
        v16f vx = ld_f16(pvx + i);
        v16f vy = ld_f16(pvy + i);
        v16f vz = ld_f16(pvz + i);
        const v16f hw   = ld_f16(phw + i);
        const v16f hh   = ld_f16(phh + i);
        const v16f slip = ld_f16(pslp + i);
        v16u flg = *(const v16u *)(pflg + i);

        /* Zero-velocity deadzone: |v| < 0.003f -> 0 */
        vx = sel_f(k_lt_f(abs_f_e(vx), eps), zero, vx);
        vy = sel_f(k_lt_f(abs_f_e(vy), eps), zero, vy);
        vz = sel_f(k_lt_f(abs_f_e(vz), eps), zero, vz);

        const kmask was_gnd = k_not(k_eq_i((v16i)(flg & bc_u(&F_GND)), izero));
        const kmask in_wat  = k_not(k_eq_i((v16i)(flg & bc_u(&F_WAT)), izero));
        const kmask in_lav  = k_not(k_eq_i((v16i)(flg & bc_u(&F_LAV)), izero));
        const kmask no_grav = k_not(k_eq_i((v16i)(flg & bc_u(&F_NOG)), izero));
        const kmask no_clip = k_not(k_eq_i((v16i)(flg & bc_u(&F_NOC)), izero));
        const kmask in_fld  = k_or(in_wat, in_lav);

        /* Axis-separated Y -> X -> Z sweep against voxel grid */
        v16f ny = y + vy;
        kmask hit_y = k_zero();
        kmask now_gnd = k_zero();
        if (!k_any(no_clip) || k_any(k_not(no_clip))) {
            const kmask active = k_and(live, k_not(no_clip));
            const kmask down = k_lt_f(vy, zero);
            const v16f probe_y = sel_f(down, ny, ny + hh);
            const v16i bx0 = floor_i_f(x - hw), bx1 = floor_i_f(x + hw);
            const v16i bz0 = floor_i_f(z - hw), bz1 = floor_i_f(z + hw);
            const v16i by  = floor_i_f(probe_y);
            /* Test all 4 AABB horizontal corners at target Y plane in parallel */
            kmask s00 = sample_solid16(grid, solid, bx0, by, bz0);
            kmask s10 = sample_solid16(grid, solid, bx1, by, bz0);
            kmask s01 = sample_solid16(grid, solid, bx0, by, bz1);
            kmask s11 = sample_solid16(grid, solid, bx1, by, bz1);
            hit_y = k_and(active, k_or(k_or(s00, s10), k_or(s01, s11)));
            const v16f by_f = __builtin_convertvector(by, v16f);
            const v16f snap_y = sel_f(down, by_f + one, by_f - hh - skin);
            ny = sel_f(hit_y, snap_y, ny);
            now_gnd = k_and(hit_y, down);
            vy = sel_f(hit_y, zero, vy);
        }
        y = ny;

        /* X sweep */
        v16f nx = x + vx;
        kmask hit_x = k_zero();
        {
            const kmask active = k_and(live, k_not(no_clip));
            const kmask pos_x = k_lt_f(zero, vx);
            const v16i bx  = floor_i_f(sel_f(pos_x, nx + hw, nx - hw));
            const v16i by0 = floor_i_f(y + skin), by1 = floor_i_f(y + hh - skin);
            const v16i bz0 = floor_i_f(z - hw),   bz1 = floor_i_f(z + hw);
            kmask c0 = sample_solid16(grid, solid, bx, by0, bz0);
            kmask c1 = sample_solid16(grid, solid, bx, by0, bz1);
            kmask c2 = sample_solid16(grid, solid, bx, by1, bz0);
            kmask c3 = sample_solid16(grid, solid, bx, by1, bz1);
            hit_x = k_and(active, k_or(k_or(c0, c1), k_or(c2, c3)));
            const v16f bx_f = __builtin_convertvector(bx, v16f);
            const v16f snap_x = sel_f(pos_x, bx_f - hw - skin, bx_f + one + hw + skin);
            nx = sel_f(hit_x, snap_x, nx);
            vx = sel_f(hit_x, zero, vx);
        }
        x = nx;

        /* Z sweep */
        v16f nz = z + vz;
        kmask hit_z = k_zero();
        {
            const kmask active = k_and(live, k_not(no_clip));
            const kmask pos_z = k_lt_f(zero, vz);
            const v16i bz  = floor_i_f(sel_f(pos_z, nz + hw, nz - hw));
            const v16i by0 = floor_i_f(y + skin), by1 = floor_i_f(y + hh - skin);
            const v16i bx0 = floor_i_f(x - hw),   bx1 = floor_i_f(x + hw);
            kmask c0 = sample_solid16(grid, solid, bx0, by0, bz);
            kmask c1 = sample_solid16(grid, solid, bx1, by0, bz);
            kmask c2 = sample_solid16(grid, solid, bx0, by1, bz);
            kmask c3 = sample_solid16(grid, solid, bx1, by1, bz);
            hit_z = k_and(active, k_or(k_or(c0, c1), k_or(c2, c3)));
            const v16f bz_f = __builtin_convertvector(bz, v16f);
            const v16f snap_z = sel_f(pos_z, bz_f - hw - skin, bz_f + one + hw + skin);
            nz = sel_f(hit_z, snap_z, nz);
            vz = sel_f(hit_z, zero, vz);
        }
        z = nz;

        /* Gravity + medium drag (exact MC travel order: gravity then drag) */
        const v16f grav = sel_f(no_grav, zero, sel_f(in_fld, gravF, gravA));
        vy = jmax_f(vy + grav, termY);
        const v16f xz_drag = sel_f(in_lav, dragL, sel_f(in_wat, dragW, sel_f(was_gnd, slip * dragX, dragX)));
        const v16f y_drag  = sel_f(in_lav, dragL, sel_f(in_wat, dragW, dragY));
        vx = vx * xz_drag;
        vy = vy * y_drag;
        vz = vz * xz_drag;

        /* Update flags */
        flg = flg & bc_u(&F_CLR);
        flg = sel_u(now_gnd, flg | bc_u(&F_GND), flg);
        flg = sel_u(hit_y, flg | bc_u(&F_CV), flg);
        flg = sel_u(k_or(hit_x, hit_z), flg | bc_u(&F_CH), flg);
        grounded_cnt += k_popcnt(k_and(live, now_gnd));

        st_f16_nrngo(px + i, x);
        st_f16_nrngo(py + i, y);
        st_f16_nrngo(pz + i, z);
        st_f16_nrngo(pvx + i, vx);
        st_f16_nrngo(pvy + i, vy);
        st_f16_nrngo(pvz + i, vz);
        *(v16u *)(pflg + i) = flg;
    }
    kv32_fence();

    /* ---- Pass 2: 16-Way Entity-vs-Entity AABB Overlap + Minecraft Cramming Push ---- */
    uint32_t npairs = 0;
    const v16f min_sep = bc_f(&KF_MIN_E);
    const v16f push_k  = bc_f(&KF_PUSH_K);
    for (uint32_t a = 0; a < n; a++) {
        if (!(pflg[a] & ENT_F_PUSHABLE)) continue;
        const v16f ax  = bc_f16(px + a);
        const v16f ay  = bc_f16(py + a);
        const v16f az  = bc_f16(pz + a);
        const v16f ahw = bc_f16(phw + a);
        const v16f ahh = bc_f16(phh + a);
        v16f dvx_acc = zero, dvz_acc = zero;
        const int32_t a_sh = (int32_t)(a << 16);
        const v16i va_sh = bc_i(&a_sh);

        for (uint32_t b0 = (a + 1u) & ~15u; b0 < n; b0 += 16u) {
            const int32_t b0_i = (int32_t)b0;
            const v16i vb = bc_i(&b0_i) + iota;
            const int32_t a_i = (int32_t)a;
            kmask valid = k_and(k_lt_i(bc_i(&a_i), vb), k_lt_i(vb, vn));
            const v16u bflg = *(const v16u *)(pflg + b0);
            valid = k_and(valid, k_not(k_eq_i((v16i)(bflg & bc_u(&F_PSH)), izero)));
            if (!k_any(valid)) continue;

            const v16f bx  = ld_f16(px + b0);
            const v16f by  = ld_f16(py + b0);
            const v16f bz  = ld_f16(pz + b0);
            const v16f bhw = ld_f16(phw + b0);
            const v16f bhh = ld_f16(phh + b0);

            const v16f dx = bx - ax;
            const v16f dz = bz - az;
            const v16f sum_hw = ahw + bhw;
            /* 3D AABB overlap check across 16 candidate entities in parallel */
            kmask ov = k_and(k_lt_f(abs_f_e(dx), sum_hw), k_lt_f(abs_f_e(dz), sum_hw));
            ov = k_and(ov, k_and(k_lt_f(ay, by + bhh), k_lt_f(by, ay + ahh)));
            ov = k_and(valid, ov);
            if (!k_any(ov)) continue;

            /* MC Entity.push(Entity): max_d = max(|dx|, |dz|); if >= 0.01: scale = 0.05 / sqrt(max_d) */
            const v16f md = jmax_f(abs_f_e(dx), abs_f_e(dz));
            const kmask push_ok = k_and(ov, k_not(k_lt_f(md, min_sep)));
            if (k_any(push_ok)) {
                const v16f safe_md = sel_f(push_ok, md, one);
                const v16f inv_d = rcp23_f(safe_md);
                const v16f scale = jmin_f(inv_d, one) * push_k * inv_d;
                const v16f pdx = sel_f(push_ok, dx * scale, zero);
                const v16f pdz = sel_f(push_ok, dz * scale, zero);
                /* Apply +p to b lanes, accumulate -p for a */
                st_f16(pvx + b0, ld_f16(pvx + b0) + pdx);
                st_f16(pvz + b0, ld_f16(pvz + b0) + pdz);
                dvx_acc = dvx_acc - pdx;
                dvz_acc = dvz_acc - pdz;
            }

            const uint32_t cnt = k_popcnt(ov);
            if (out_pairs && npairs + cnt <= max_pairs) {
                (void)packstore_i32(out_pairs + npairs, ov, va_sh | vb);
            }
            npairs += cnt;
        }
        /* Reduce dvx_acc / dvz_acc across 16 lanes and apply to entity a */
        float sx_a[16] KV32_AL64, sz_a[16] KV32_AL64;
        *(v16f *)sx_a = dvx_acc;
        *(v16f *)sz_a = dvz_acc;
        v16f acc_x = bc_f16(pvx + a), acc_z = bc_f16(pvz + a);
        for (int k = 0; k < 16; k++) {
            acc_x = acc_x + bc_f(sx_a + k);
            acc_z = acc_z + bc_f(sz_a + k);
        }
        /* Store lane 0 back to pvx[a] / pvz[a] via aligned 16-lane helper (no scalar float!) */
        f16_t tx[32] KV32_AL64, tz[32] KV32_AL64;
        st_f16(tx, acc_x);
        st_f16(tz, acc_z);
        pvx[a] = tx[0];
        pvz[a] = tz[0];
    }

    for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)hdr)[z] = 0u;
    hdr->n_stepped = n;
    hdr->n_pairs = npairs;
    hdr->n_grounded = grounded_cnt;
    return 0;
}

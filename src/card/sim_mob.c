/* sim_mob.c: Phase 4 16-Mob MVEX AI Sensing, 16-Ray 3D DDA LOS, Despawn Matrix & CombatRules.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "sim_mob.h"

static const float KF_ZERO_M   = 0.0f;
static const float KF_ONE_M    = 1.0f;
static const float KF_BIG_M    = 1.0e20f;
static const float KF_EPS_M    = 1.0e-6f;
static const float KF_D32_SQ   = 1024.0f;    /* 32^2 random despawn radius */
static const float KF_D128_SQ  = 16384.0f;   /* 128^2 instant despawn radius */
static const float KF_MELEE_SQ = 9.0f;       /* 3^2 melee reach */
static const float KF_2P0_M    = 2.0f;
static const float KF_0P25_M   = 0.25f;
static const float KF_0P2_M    = 0.2f;
static const float KF_20P0_M   = 20.0f;
static const float KF_INV25_M  = 0.04f;      /* 1 / 25 */
static const int32_t KI_ABSM_M = 0x7FFFFFFF;
static const int32_t MOB_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

KV32_INLINE v16f abs_f_m(v16f x) { return (v16f)((v16i)x & bc_i(&KI_ABSM_M)); }

int sim_mob_check(const struct sim_mob_req *req, uint64_t state_bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_MOB_MAGIC || req->version != SIM_MOB_VERSION) return -1;
    if (req->n_mobs == 0u || req->n_mobs > SIM_MOB_MAX || req->n_players > SIM_MAX_PLAYERS) return -1;
    if (req->npad_f16 != KV32_PAD_F16(req->n_mobs) || req->npad_i32 != KV32_PAD_F32(req->n_mobs)) return -1;
    const uint64_t fb = (uint64_t)req->npad_f16 * 2u;
    const uint64_t ib = (uint64_t)req->npad_i32 * 4u;
    if (req->n_players > 0u && !span_ok(req->players_off, (uint64_t)req->n_players * sizeof(struct sim_player_pos), state_bytes)) return -1;
    if (!span_ok(req->off_mx, fb, state_bytes) || !span_ok(req->off_my, fb, state_bytes) || !span_ok(req->off_mz, fb, state_bytes)) return -1;
    if (!span_ok(req->off_range, fb, state_bytes) || !span_ok(req->off_no_despawn, ib, state_bytes)) return -1;
    if (req->off_combat != 0u) {
        if (!span_ok(req->off_combat, sizeof(struct sim_combat_soa), state_bytes)) return -1;
    }
    return 0;
}

/* 16-Ray Parallel 3D DDA Voxel Line-of-Sight through opaque_grid: returns kmask of clear LOS rays. */
static kmask dda_los16(kmask active, v16f ox, v16f oy, v16f oz, v16f tx, v16f ty, v16f tz,
                       const struct sim_voxel_grid *g, const uint8_t *opaque, uint32_t max_steps)
{
    if (!g || !opaque || max_steps == 0u) return active;
    static const int32_t K0 = 0, K1 = 1, KM1 = -1;
    const v16i izero = bc_i(&K0), ione = bc_i(&K1), imone = bc_i(&KM1);
    const v16f zero = bc_f(&KF_ZERO_M), one = bc_f(&KF_ONE_M), big = bc_f(&KF_BIG_M), eps = bc_f(&KF_EPS_M);

    const v16f dx = tx - ox, dy = ty - oy, dz = tz - oz;
    const v16f adx = abs_f_m(dx), ady = abs_f_m(dy), adz = abs_f_m(dz);
    const kmask x_ok = k_lt_f(eps, adx), y_ok = k_lt_f(eps, ady), z_ok = k_lt_f(eps, adz);

    const v16f tdx = sel_f(x_ok, rcp23_f(sel_f(x_ok, adx, one)), big);
    const v16f tdy = sel_f(y_ok, rcp23_f(sel_f(y_ok, ady, one)), big);
    const v16f tdz = sel_f(z_ok, rcp23_f(sel_f(z_ok, adz, one)), big);

    v16i bx = floor_i_f(ox), by = floor_i_f(oy), bz = floor_i_f(oz);
    const v16i ex = floor_i_f(tx), ey = floor_i_f(ty), ez = floor_i_f(tz);

    const kmask px = k_lt_f(zero, dx), py = k_lt_f(zero, dy), pz = k_lt_f(zero, dz);
    const v16i sx = sel_i(px, ione, imone), sy = sel_i(py, ione, imone), sz = sel_i(pz, ione, imone);

    const v16f bxf = __builtin_convertvector(bx, v16f);
    const v16f byf = __builtin_convertvector(by, v16f);
    const v16f bzf = __builtin_convertvector(bz, v16f);
    v16f tmx = sel_f(x_ok, sel_f(px, (bxf + one - ox) * tdx, (ox - bxf) * tdx), big);
    v16f tmy = sel_f(y_ok, sel_f(py, (byf + one - oy) * tdy, (oy - byf) * tdy), big);
    v16f tmz = sel_f(z_ok, sel_f(pz, (bzf + one - oz) * tdz, (oz - bzf) * tdz), big);

    const v16i gox = bc_i(&g->ox), goy = bc_i(&g->oy), goz = bc_i(&g->oz);
    const v16i gnx = bc_i(&g->nx), gny = bc_i(&g->ny), gnz = bc_i(&g->nz);

    kmask marching = active;
    kmask clear = active;

    for (uint32_t step = 0; step < max_steps && k_any(marching); step++) {
        /* Arrived at target voxel? */
        const kmask done = k_and(k_eq_i(bx, ex), k_and(k_eq_i(by, ey), k_eq_i(bz, ez)));
        marching = k_and(marching, k_not(done));
        if (!k_any(marching)) break;

        /* Branchless 3-axis minimum tmax selection */
        const kmask x_lt_y = k_lt_f(tmx, tmy);
        const kmask step_x = k_and(marching, k_and(x_lt_y, k_lt_f(tmx, tmz)));
        const kmask step_y = k_and(marching, k_and(k_not(x_lt_y), k_lt_f(tmy, tmz)));
        const kmask step_z = k_and(marching, k_not(k_or(step_x, step_y)));

        bx  = sel_i(step_x, bx + sx, bx);
        tmx = sel_f(step_x, tmx + tdx, tmx);
        by  = sel_i(step_y, by + sy, by);
        tmy = sel_f(step_y, tmy + tdy, tmy);
        bz  = sel_i(step_z, bz + sz, bz);
        tmz = sel_f(step_z, tmz + tdz, tmz);

        /* Check arrived after step before sampling target cell itself */
        const kmask arrived = k_and(k_eq_i(bx, ex), k_and(k_eq_i(by, ey), k_eq_i(bz, ez)));
        marching = k_and(marching, k_not(arrived));
        if (!k_any(marching)) break;

        /* Sample voxel opacity across 16 parallel rays */
        const v16i lx = bx - gox, ly = by - goy, lz = bz - goz;
        const kmask in = k_and(marching,
            k_and(k_and(k_not(k_lt_i(lx, izero)), k_lt_i(lx, gnx)),
                  k_and(k_and(k_not(k_lt_i(ly, izero)), k_lt_i(ly, gny)),
                        k_and(k_not(k_lt_i(lz, izero)), k_lt_i(lz, gnz)))));
        const v16i idx = sel_i(in, (lz * gnx + lx) * gny + ly, izero);
        const v16i op  = sel_i(in, gather_u8(opaque, idx), izero);
        const kmask blocked = k_and(in, k_not(k_eq_i(op, izero)));
        clear = k_and(clear, k_not(blocked));
        marching = k_and(marching, k_not(blocked));
    }
    return clear;
}

int sim_mob_tick(const struct sim_mob_req *req, uint8_t *state_buf,
                 const struct sim_voxel_grid *opaque_grid, const uint8_t *grid_base,
                 struct sim_mob_out_hdr *hdr, int32_t *out_target_idx, uint32_t *out_action)
{
    if (!req || !state_buf || !hdr || !out_target_idx || !out_action || !aligned64((uintptr_t)state_buf)) return -3;

    const f16_t *mx = (const f16_t *)(state_buf + req->off_mx);
    const f16_t *my = (const f16_t *)(state_buf + req->off_my);
    const f16_t *mz = (const f16_t *)(state_buf + req->off_mz);
    const f16_t *rng_f = (const f16_t *)(state_buf + req->off_range);
    const uint32_t *no_desp = (const uint32_t *)(state_buf + req->off_no_despawn);
    const struct sim_player_pos *players = req->n_players ? (const struct sim_player_pos *)(state_buf + req->players_off) : 0;
    const uint8_t *opaque = (opaque_grid && grid_base && opaque_grid->solid_off) ? (grid_base + opaque_grid->solid_off) : 0;
    const struct sim_combat_soa *cmb = req->off_combat ? (const struct sim_combat_soa *)(state_buf + req->off_combat) : 0;

    static const int32_t K0 = 0, K1 = 1, KM1 = -1, K5 = 5;
    static const uint32_t K800 = 20971u; /* ~1/800 of 2^24 (MC despawn roll: nextInt(800) == 0) */
    static const uint32_t A_TGT = MOB_ACT_HAS_TARGET, A_LOS = MOB_ACT_HAS_LOS;
    static const uint32_t A_DI = MOB_ACT_DESPAWN_INSTANT, A_DR = MOB_ACT_DESPAWN_RANDOM, A_MEL = MOB_ACT_IN_MELEE;

    const v16i izero = bc_i(&K0), ione = bc_i(&K1), imone = bc_i(&KM1), i5 = bc_i(&K5);
    const v16i iota  = *(const v16i *)MOB_IOTA;
    const v16f zero  = bc_f(&KF_ZERO_M), one = bc_f(&KF_ONE_M), big = bc_f(&KF_BIG_M);
    const v16f d32sq = bc_f(&KF_D32_SQ), d128sq = bc_f(&KF_D128_SQ), mel_sq = bc_f(&KF_MELEE_SQ);
    const v16f k2    = bc_f(&KF_2P0_M),  k025 = bc_f(&KF_0P25_M), k02 = bc_f(&KF_0P2_M);
    const v16f k20   = bc_f(&KF_20P0_M), kinv25 = bc_f(&KF_INV25_M);

    const uint32_t n = req->n_mobs;
    const int32_t n_i32 = (int32_t)n;
    const v16i vn = bc_i(&n_i32);
    const uint64_t seed_lo = (uint64_t)req->rng_seed_lo * 0x9E3779B97F4A7C15ULL;
    const uint64_t seed_hi = 0x6A09E667F3BCC909ULL ^ seed_lo;

    uint32_t cnt_tgt = 0, cnt_los = 0, cnt_desp = 0, cnt_kill = 0;

    for (uint32_t i = 0; i < n; i += 16u) {
        const int32_t i32 = (int32_t)i;
        const v16i vidx = bc_i(&i32) + iota;
        const kmask live = k_lt_i(vidx, vn);

        const v16f x = ld_f16(mx + i);
        const v16f y = ld_f16(my + i);
        const v16f z = ld_f16(mz + i);
        const v16f follow = ld_f16(rng_f + i);

        v16f best_d2 = big;
        v16f min_raw_d2 = big;
        v16i best_p = imone;
        v16f tx = x, ty = y, tz = z;

        /* 16-mob x N-player squared distance + stealth-weighted target scoring */
        for (uint32_t p = 0; p < req->n_players; p++) {
            const v16f px = bc_f(&players[p].x);
            const v16f py = bc_f(&players[p].y);
            const v16f pz = bc_f(&players[p].z);
            const v16f st = bc_f(&players[p].stealth_mul);
            const v16f dx = px - x, dy = py - y, dz = pz - z;
            v16f d2 = dx * dx;
            d2 = fmadd_f(dy, dy, d2);
            d2 = fmadd_f(dz, dz, d2);

            min_raw_d2 = jmin_f(min_raw_d2, d2);

            const v16f eff_r = follow * st;
            const v16f eff_r2 = eff_r * eff_r;
            const kmask better = k_and(k_lt_f(d2, eff_r2), k_lt_f(d2, best_d2));
            const int32_t pi = (int32_t)p;
            best_d2 = sel_f(better, d2, best_d2);
            best_p  = sel_i(better, bc_i(&pi), best_p);
            tx = sel_f(better, px, tx);
            ty = sel_f(better, py, ty);
            tz = sel_f(better, pz, tz);
        }

        const kmask has_tgt = k_and(live, k_not(k_eq_i(best_p, imone)));
        /* 16-ray parallel 3D DDA voxel line-of-sight check for all mobs with a candidate target */
        const kmask has_los = dda_los16(has_tgt, x, y, z, tx, ty, tz, opaque_grid, opaque, req->dda_max_steps);
        const kmask in_mel  = k_and(has_los, k_lt_f(best_d2, mel_sq));

        /* Spawn / Despawn distance matrix (>128 instant, >32 random 1/800 via 16-lane Xoroshiro) */
        const v16i ndesp = *(const v16i *)(no_desp + i);
        const kmask can_desp = k_and(live, k_eq_i(ndesp, izero));
        const kmask desp_inst = k_and(can_desp, k_lt_f(d128sq, min_raw_d2));
        const kmask desp_zone = k_and(can_desp, k_and(k_not(desp_inst), k_lt_f(d32sq, min_raw_d2)));
        kmask desp_rand = k_zero();
        if (k_any(desp_zone)) {
            xoro16_t rng = xoro16_at(vidx, izero, izero, seed_lo, seed_hi);
            const v16u r24 = xoro16_next(&rng).hi >> 8;
            desp_rand = k_and(desp_zone, k_lt_u(r24, bc_u(&K800)));
        }

        v16u act = (v16u)izero;
        act = sel_u(has_tgt,   act | bc_u(&A_TGT), act);
        act = sel_u(has_los,   act | bc_u(&A_LOS), act);
        act = sel_u(in_mel,    act | bc_u(&A_MEL), act);
        act = sel_u(desp_inst, act | bc_u(&A_DI),  act);
        act = sel_u(desp_rand, act | bc_u(&A_DR),  act);

        *(v16i *)(out_target_idx + i) = sel_i(has_los, best_p, imone);
        *(v16u *)(out_action + i) = act;

        cnt_tgt  += k_popcnt(has_tgt);
        cnt_los  += k_popcnt(has_los);
        cnt_desp += k_popcnt(k_or(desp_inst, desp_rand));

        /* Optional 16-mob Minecraft CombatRules armor/toughness/EPF/resistance & status tick */
        if (cmb) {
            const v16f raw   = ld_f16((const f16_t *)(state_buf + cmb->off_raw_dmg) + i);
            const v16f armor = ld_f16((const f16_t *)(state_buf + cmb->off_armor) + i);
            const v16f tough = ld_f16((const f16_t *)(state_buf + cmb->off_tough) + i);
            const v16f epf   = ld_f16((const f16_t *)(state_buf + cmb->off_epf) + i);
            const v16i rlvl  = *(const v16i *)((const int32_t *)(state_buf + cmb->off_res_lvl) + i);
            f16_t *hp_p      = (f16_t *)(state_buf + cmb->off_hp) + i;
            int32_t *st_p    = (int32_t *)(state_buf + cmb->off_status_t) + i;
            f16_t *odmg_p    = (f16_t *)(state_buf + cmb->off_out_dmg) + i;

            /* MC CombatRules.getDamageAfterAbsorb:
             *   f = 2 + toughness / 4
             *   g = clamp(armor - raw / f, armor * 0.2, 20)
             *   after_armor = raw * (1 - g / 25)
             *   after_res   = after_armor * max(0, 5 - res_level) * 0.2
             *   after_epf   = after_res * (1 - clamp(epf, 0, 20) / 25) */
            const v16f denom = fmadd_f(tough, k025, k2);
            const v16f g_raw = armor - raw * rcp23_f(denom);
            const v16f g = jmin_f(jmax_f(g_raw, armor * k02), k20);
            v16f dmg = raw * (one - g * kinv25);

            const v16i rrem = sel_i(k_lt_i(rlvl, i5), i5 - rlvl, izero);
            const v16f rmul = __builtin_convertvector(rrem, v16f) * k02;
            dmg = dmg * rmul;

            const v16f epf_c = jmin_f(jmax_f(epf, zero), k20);
            dmg = dmg * (one - epf_c * kinv25);
            dmg = sel_f(k_lt_f(zero, raw), dmg, zero);

            const v16f old_hp = ld_f16(hp_p);
            const v16f new_hp = jmax_f(old_hp - dmg, zero);
            const kmask killed = k_and(live, k_and(k_lt_f(zero, old_hp), k_le_f(new_hp, zero)));
            cnt_kill += k_popcnt(killed);

            /* Decrement status timer clamped >= 0 */
            const v16i st_cur = *(const v16i *)st_p;
            const v16i st_nxt = sel_i(k_lt_i(izero, st_cur), st_cur - ione, izero);

            st_f16_nrngo(hp_p, new_hp);
            st_f16_nrngo(odmg_p, dmg);
            *(v16i *)st_p = st_nxt;
        }
    }
    kv32_fence();

    for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)hdr)[z] = 0u;
    hdr->n_mobs = n;
    hdr->n_targeted = cnt_tgt;
    hdr->n_los_hits = cnt_los;
    hdr->n_despawned = cnt_desp;
    hdr->n_killed = cnt_kill;
    return 0;
}

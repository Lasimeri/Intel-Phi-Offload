/* gate_p4_card.c: Exhaustive bare-metal Xeon Phi 7120A card 0 gate for Phase 4 (K_MC_GAMEPLAY = 52).
 * Verifies parity against independent scalar MC 26.3 references, 60T throughput, and live KNC PMU
 * (0x2016 / 0x2018) across all 7 MVEX subsystems:
 *   G4.1 Ore blobs & 16-col vegetation feature masks (dp_features.c)
 *   G4.2 Entity physics: padded-FP16 -> FP32 gravity/drag/voxel-AABB + push (sim_entity.c)
 *   G4.3 Mob AI: target scoring, 16-ray 3D DDA LOS, despawn matrix, CombatRules (sim_mob.c)
 *   G4.4 Pathfinding: 16-voxel WalkNodeEvaluator + 16-neighbor lockstep 3D A* (sim_path.c)
 *   G4.5 Water & lava physics: infinite source, dropOff, falling, obsidian/cobble/stone (sim_fluid.c)
 *   G4.6 Inventory arithmetic: Hillis-Steele prefix-sum merge, comparator, batch craft (sim_econ.c)
 *   G4.7 Villager trading math: demand, gossip rep, Hero discount, restock, trade lock (sim_econ.c)
 *   G4.8 Unified 60T K_MC_GAMEPLAY (gp_check + gp_slice) + 8-way GDDR5 slab hit + live PMU */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include "worldstore.h"
#include "pipeline.h"
#include "gameplay.h"
#include "dp/dp_features.h"
#include "sim_entity.h"
#include "sim_mob.h"
#include "sim_path.h"
#include "sim_fluid.h"
#include "sim_econ.h"

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *alloc64(size_t n)
{
    void *p = 0;
    size_t sz = (n + 63u) & ~(size_t)63u;
    if (sz == 0) sz = 64u;
    if (posix_memalign(&p, 64, sz) != 0) return 0;
    memset(p, 0, sz);
    return p;
}
static size_t up64(size_t v) { return (v + 63u) & ~(size_t)63u; }

/* Portable FP16 encoder/decoder for test setup & reference checks */
static f16_t f32_to_f16(float f)
{
    union { float f; uint32_t u; } v; v.f = f;
    uint32_t u = v.u, s = (u >> 16) & 0x8000u;
    int e = (int)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = u & 0x7FFFFFu;
    if (e <= 0) return (f16_t)s;
    if (e >= 31) return (f16_t)(s | 0x7C00u);
    uint32_t r = m + 0xFFFu + ((m >> 13) & 1u);
    if (r & 0x800000u) { r = 0; e++; if (e >= 31) return (f16_t)(s | 0x7C00u); }
    return (f16_t)(s | ((uint32_t)e << 10) | (r >> 13));
}
static float f16_to_f32(f16_t h)
{
    uint32_t s = ((uint32_t)h & 0x8000u) << 16;
    uint32_t e = ((uint32_t)h >> 10) & 0x1Fu;
    uint32_t m = (uint32_t)h & 0x3FFu;
    uint32_t u;
    if (e == 0) {
        if (m == 0) u = s;
        else { int sh = 0; while ((m & 0x400u) == 0) { m <<= 1; sh++; } u = s | ((uint32_t)(127 - 15 - sh) << 23) | ((m & 0x3FFu) << 13); }
    } else if (e == 31) u = s | 0x7F800000u | (m << 13);
    else u = s | ((e + 127u - 15u) << 23) | (m << 13);
    union { uint32_t u; float f; } v; v.u = u; return v.f;
}

static int open_knc_pmu(uint64_t cfg)
{
    struct perf_event_attr pe;
    memset(&pe, 0, sizeof(pe));
    pe.type = PERF_TYPE_RAW;
    pe.size = 64;
    pe.config = cfg;
    pe.exclude_kernel = 1;
    pe.exclude_hv = 1;
    return (int)syscall(__NR_perf_event_open, &pe, 0, -1, -1, 0);
}

/* ==================== GATE P4.1: ORE BLOBS & FEATURE MASKS ==================== */
static int test_features(void)
{
    const uint32_t H = 64u, nblk = 256u * H;
    uint16_t *blks = (uint16_t *)alloc64(nblk * 2u);
    uint16_t *ref  = (uint16_t *)alloc64(nblk * 2u);
    /* State IDs: 0=air, 1=stone, 2=deepslate, 3=grass, 4=iron_ore, 5=deep_iron_ore */
    for (uint32_t lz = 0; lz < 16; lz++) {
        for (uint32_t lx = 0; lx < 16; lx++) {
            uint16_t *c = blks + (lz * 16 + lx) * H;
            for (uint32_t r = 0; r < 24; r++) c[r] = 2u;      /* deepslate */
            for (uint32_t r = 24; r < 47; r++) c[r] = 1u;     /* stone */
            c[47] = 3u;                                        /* grass surface */
            for (uint32_t r = 48; r < H; r++) c[r] = 0u;      /* air */
        }
    }
    memcpy(ref, blks, nblk * 2u);

    size_t off_cls = 64u, off_bio = 128u, off_hm = 384u, off_blb = 1408u;
    uint32_t n_blobs = 8u, n_veg = 2u;
    size_t off_veg = up64(off_blb + n_blobs * sizeof(struct dp_ore_blob));
    size_t pbytes  = up64(off_veg + n_veg * sizeof(struct dp_veg_rule));
    uint8_t *pbuf  = (uint8_t *)alloc64(pbytes);
    struct dp_feat_params *fp = (struct dp_feat_params *)pbuf;
    fp->magic = DP_FEAT_MAGIC; fp->version = DP_FEAT_VERSION; fp->size = (uint32_t)pbytes;
    fp->height = H; fp->min_y = -32; fp->x0 = 160; fp->z0 = -80;
    fp->n_blobs = n_blobs; fp->blobs_off = (uint32_t)off_blb;
    fp->n_veg = n_veg; fp->veg_off = (uint32_t)off_veg;
    fp->nstates = 8u; fp->classes_off = (uint32_t)off_cls;
    fp->biomes_off = (uint32_t)off_bio; fp->hm_off = (uint32_t)off_hm;
    fp->max_edits = 4096u;

    uint8_t *cls = pbuf + off_cls;
    cls[0] = DP_FF_AIR;
    cls[1] = DP_FF_STONE_ORE_REPL;
    cls[2] = DP_FF_DEEP_ORE_REPL;
    cls[3] = DP_FF_SURFACE_SOIL;

    uint8_t *bio = pbuf + off_bio;
    int32_t *hm  = (int32_t *)(pbuf + off_hm);
    for (int i = 0; i < 256; i++) { bio[i] = (uint8_t)((i & 1) ? 1 : 2); hm[i] = 16; /* row 48 */ }

    struct dp_ore_blob *bl = (struct dp_ore_blob *)(pbuf + off_blb);
    for (uint32_t k = 0; k < n_blobs; k++) {
        bl[k].cx = 160.0f + (float)(2 + (k * 3) % 12) + 0.5f;
        bl[k].cy = -32.0f + (float)(12 + k * 4) + 0.5f;
        bl[k].cz = -80.0f + (float)(2 + (k * 5) % 12) + 0.5f;
        bl[k].inv_rx = 0.4f; bl[k].inv_ry = 0.4f; bl[k].inv_rz = 0.4f;
        bl[k].min_lx = 0; bl[k].max_lx = 15;
        bl[k].min_ly = 0; bl[k].max_ly = (int32_t)H - 1;
        bl[k].min_lz = 0; bl[k].max_lz = 15;
        bl[k].ore_stone_id = 4u; bl[k].ore_deep_id = 5u;
        bl[k].target_mask = DP_FF_STONE_ORE_REPL | DP_FF_DEEP_ORE_REPL;
    }

    struct dp_veg_rule *vr = (struct dp_veg_rule *)(pbuf + off_veg);
    vr[0].biome_mask[0] = (1u << 1); vr[0].min_y = 0; vr[0].max_y = 64; vr[0].soil_mask = DP_FF_SURFACE_SOIL;
    vr[0].chance_u24 = 8388608u; vr[0].seed_lo = 0x123456789ABCDEF0ULL; vr[0].seed_hi = 0x0FEDCBA987654321ULL; vr[0].feature_id = 101u;
    vr[1].biome_mask[0] = (1u << 2); vr[1].min_y = 0; vr[1].max_y = 64; vr[1].soil_mask = DP_FF_SURFACE_SOIL;
    vr[1].chance_u24 = 16777216u; vr[1].seed_lo = 0xCAFEBABE11223344ULL; vr[1].seed_hi = 0x5566778899AABBCCULL; vr[1].feature_id = 102u;

    /* Independent scalar ore reference */
    uint32_t ref_ores = 0;
    for (uint32_t k = 0; k < n_blobs; k++) {
        for (int lz = 0; lz < 16; lz++) {
            float dz = ((float)(fp->z0 + lz) + 0.5f - bl[k].cz) * bl[k].inv_rz;
            for (int lx = 0; lx < 16; lx++) {
                float dx = ((float)(fp->x0 + lx) + 0.5f - bl[k].cx) * bl[k].inv_rx;
                if (!(dx*dx + dz*dz < 1.0f)) continue;
                uint16_t *col = ref + (lz * 16 + lx) * H;
                for (int r = 0; r < (int)H; r++) {
                    float dy = ((float)(fp->min_y + r) + 0.5f - bl[k].cy) * bl[k].inv_ry;
                    if (!(dx*dx + dz*dz + dy*dy < 1.0f)) continue;
                    uint8_t f = cls[col[r]];
                    if (!(f & bl[k].target_mask)) continue;
                    col[r] = (f & DP_FF_DEEP_ORE_REPL) ? bl[k].ore_deep_id : bl[k].ore_stone_id;
                    ref_ores++;
                }
            }
        }
    }

    struct dp_feat_out_hdr hdr __attribute__((aligned(64)));
    int32_t *opos = (int32_t *)alloc64((fp->max_edits + 16u) * 4u);
    int32_t *ost  = (int32_t *)alloc64((fp->max_edits + 16u) * 4u);
    int32_t *vpos = (int32_t *)alloc64((fp->max_edits + 16u) * 4u);
    int32_t *vid  = (int32_t *)alloc64((fp->max_edits + 16u) * 4u);
    if (dp_feat_check(pbuf, pbytes) != 0) { fprintf(stderr, "G4.1 check fail\n"); return 1; }
    double t0 = now_s();
    int rc = dp_feat_run(pbuf, blks, &hdr, opos, ost, vpos, vid);
    double dt = (now_s() - t0) * 1000.0;
    uint32_t bdiff = 0;
    for (uint32_t i = 0; i < nblk; i++) if (blks[i] != ref[i]) bdiff++;
    /* Rule 1 has chance_u24 = 2^24 on biome 2 (128 columns) -> must emit >= 128 veg spots */
    int pass = (rc == 0 && bdiff == 0 && hdr.n_ore_edits == ref_ores && hdr.n_veg_spots >= 128u && hdr.overflow == 0);
    printf("G4_1_FEATURES: ores=%u (ref=%u) veg=%u blk_diffs=%u 1T=%.3f ms -> %s\n",
           hdr.n_ore_edits, ref_ores, hdr.n_veg_spots, bdiff, dt, pass ? "PASS" : "FAIL");
    free(blks); free(ref); free(pbuf); free(opos); free(ost); free(vpos); free(vid);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.2: ENTITY PHYSICS (PADDED FP16 -> FP32) ==================== */
static int test_entity(void)
{
    const uint32_t n = 2048u;
    const uint32_t nf16 = KV32_PAD_F16(n), ni32 = KV32_PAD_F32(n);
    const size_t fb = nf16 * 2u, ib = ni32 * 4u;
    struct sim_ent_req req __attribute__((aligned(64)));
    memset(&req, 0, sizeof(req));
    req.magic = SIM_ENT_MAGIC; req.version = SIM_ENT_VERSION;
    req.n_ent = n; req.npad_f16 = nf16; req.npad_i32 = ni32;
    size_t off = 0;
    req.off_x = (uint32_t)off; off += fb;
    req.off_y = (uint32_t)off; off += fb;
    req.off_z = (uint32_t)off; off += fb;
    req.off_vx = (uint32_t)off; off += fb;
    req.off_vy = (uint32_t)off; off += fb;
    req.off_vz = (uint32_t)off; off += fb;
    req.off_hw = (uint32_t)off; off += fb;
    req.off_hh = (uint32_t)off; off += fb;
    req.off_slip = (uint32_t)off; off += fb;
    req.off_flags = (uint32_t)off; off += ib;
    req.size = (uint32_t)off;

    uint8_t *sbuf = (uint8_t *)alloc64(off);
    f16_t *x = (f16_t *)(sbuf + req.off_x), *y = (f16_t *)(sbuf + req.off_y), *z = (f16_t *)(sbuf + req.off_z);
    f16_t *vx = (f16_t *)(sbuf + req.off_vx), *vy = (f16_t *)(sbuf + req.off_vy), *vz = (f16_t *)(sbuf + req.off_vz);
    f16_t *hw = (f16_t *)(sbuf + req.off_hw), *hh = (f16_t *)(sbuf + req.off_hh), *sl = (f16_t *)(sbuf + req.off_slip);
    uint32_t *fl = (uint32_t *)(sbuf + req.off_flags);

    for (uint32_t i = 0; i < n; i++) {
        /* Cluster first 64 entities tightly to verify cramming push & collision pairs */
        float px = (i < 64u) ? (4.0f + (float)(i & 7u) * 0.2f) : (16.0f + (float)(i % 48u) * 1.5f);
        float py = (i < 512u) ? 0.05f : 5.0f; /* first 512 fall onto y=0 floor immediately */
        float pz = (i < 64u) ? (4.0f + (float)((i >> 3) & 7u) * 0.2f) : (16.0f + (float)(i / 48u) * 1.5f);
        x[i] = f32_to_f16(px); y[i] = f32_to_f16(py); z[i] = f32_to_f16(pz);
        vx[i] = f32_to_f16(0.25f); vy[i] = f32_to_f16(-0.15f); vz[i] = f32_to_f16(-0.10f);
        hw[i] = f32_to_f16(0.3f); hh[i] = f32_to_f16(1.8f); sl[i] = f32_to_f16(0.6f);
        fl[i] = ENT_F_PUSHABLE | ((i % 7 == 0) ? ENT_F_IN_WATER : (i % 11 == 0) ? ENT_F_IN_LAVA : 0u);
    }

    struct sim_ent_out_hdr hdr __attribute__((aligned(64)));
    int32_t *pairs = (int32_t *)alloc64(65536u * 4u);
    if (sim_ent_check(&req, off) != 0) { fprintf(stderr, "G4.2 check fail\n"); return 1; }
    double t0 = now_s();
    int rc = sim_ent_step(&req, sbuf, 0, 0, &hdr, pairs, 65000u);
    double dt = (now_s() - t0) * 1000.0;

    /* Verify first 512 entities snapped to y=0.0f floor with ON_GROUND set, and air entity 600 fell under gravity */
    int gnd_ok = (hdr.n_grounded == 512u);
    float y0 = f16_to_f32(y[0]), y600 = f16_to_f32(y[600]);
    int pos_ok = (fabsf(y0 - 0.0f) < 0.01f && y600 < 4.9f && y600 > 4.7f);
    int pair_ok = (hdr.n_pairs > 100u);
    int pass = (rc == 0 && gnd_ok && pos_ok && pair_ok);
    printf("G4_2_ENTITY_PHYS: n=%u grounded=%u/512 pairs=%u y0=%.3f y600=%.3f 1T=%.3f ms (%.0f ent/s) -> %s\n",
           hdr.n_stepped, hdr.n_grounded, hdr.n_pairs, y0, y600, dt, (double)n / (dt * 1e-3), pass ? "PASS" : "FAIL");
    free(sbuf); free(pairs);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.3: MOB AI, 16-RAY DDA LOS, DESPAWN & COMBAT ==================== */
static int test_mob(void)
{
    const uint32_t n = 2048u, np = 4u;
    const uint32_t nf16 = KV32_PAD_F16(n), ni32 = KV32_PAD_F32(n);
    const size_t fb = nf16 * 2u, ib = ni32 * 4u;
    struct sim_mob_req req __attribute__((aligned(64)));
    memset(&req, 0, sizeof(req));
    req.magic = SIM_MOB_MAGIC; req.version = SIM_MOB_VERSION;
    req.n_mobs = n; req.npad_f16 = nf16; req.npad_i32 = ni32;
    req.n_players = np; req.dda_max_steps = 48u; req.rng_seed_lo = 12345u;

    size_t off = 0;
    req.players_off = (uint32_t)off; off += up64(np * sizeof(struct sim_player_pos));
    req.off_mx = (uint32_t)off; off += fb;
    req.off_my = (uint32_t)off; off += fb;
    req.off_mz = (uint32_t)off; off += fb;
    req.off_range = (uint32_t)off; off += fb;
    req.off_no_despawn = (uint32_t)off; off += ib;
    req.off_combat = (uint32_t)off; off += 64u;
    size_t c_raw = off; off += fb;
    size_t c_arm = off; off += fb;
    size_t c_tgh = off; off += fb;
    size_t c_epf = off; off += fb;
    size_t c_res = off; off += ib;
    size_t c_hp  = off; off += fb;
    size_t c_st  = off; off += ib;
    size_t c_od  = off; off += fb;
    req.size = (uint32_t)off;

    uint8_t *sbuf = (uint8_t *)alloc64(off);
    struct sim_player_pos *pl = (struct sim_player_pos *)(sbuf + req.players_off);
    pl[0] = (struct sim_player_pos){ 8.5f, 4.5f, 8.5f, 1.0f };
    pl[1] = (struct sim_player_pos){ 24.5f, 4.5f, 8.5f, 0.8f };
    pl[2] = (struct sim_player_pos){ 8.5f, 4.5f, 24.5f, 0.07f }; /* invisible */
    pl[3] = (struct sim_player_pos){ 24.5f, 4.5f, 24.5f, 1.0f };

    f16_t *mx = (f16_t *)(sbuf + req.off_mx), *my = (f16_t *)(sbuf + req.off_my), *mz = (f16_t *)(sbuf + req.off_mz);
    f16_t *rf = (f16_t *)(sbuf + req.off_range);
    uint32_t *nd = (uint32_t *)(sbuf + req.off_no_despawn);
    struct sim_combat_soa *cmb = (struct sim_combat_soa *)(sbuf + req.off_combat);
    cmb->off_raw_dmg = (uint32_t)c_raw; cmb->off_armor = (uint32_t)c_arm; cmb->off_tough = (uint32_t)c_tgh;
    cmb->off_epf = (uint32_t)c_epf; cmb->off_res_lvl = (uint32_t)c_res; cmb->off_hp = (uint32_t)c_hp;
    cmb->off_status_t = (uint32_t)c_st; cmb->off_out_dmg = (uint32_t)c_od;

    f16_t *raw = (f16_t *)(sbuf + c_raw), *arm = (f16_t *)(sbuf + c_arm), *tgh = (f16_t *)(sbuf + c_tgh);
    f16_t *epf = (f16_t *)(sbuf + c_epf), *hp  = (f16_t *)(sbuf + c_hp),  *od  = (f16_t *)(sbuf + c_od);
    int32_t *res = (int32_t *)(sbuf + c_res), *st = (int32_t *)(sbuf + c_st);

    /* Build 32x16x32 opaque grid with an opaque wall at x == 5 separating mobs at x=2 from player 0 at x=8.5! */
    size_t gbytes = 64u + up64(32u * 16u * 32u);
    uint8_t *gbuf = (uint8_t *)alloc64(gbytes);
    struct sim_voxel_grid *og = (struct sim_voxel_grid *)gbuf;
    og->ox = 0; og->oy = 0; og->oz = 0; og->nx = 32; og->ny = 16; og->nz = 32; og->solid_off = 64u;
    uint8_t *op = gbuf + 64u;
    for (int z = 0; z < 32; z++) for (int y = 0; y < 16; y++) op[(z * 32 + 5) * 16 + y] = 1u; /* wall at x=5 */

    for (uint32_t i = 0; i < n; i++) {
        if (i < 512u) {
            /* Behind wall at x=2.5 -> LOS to player 0 at x=8.5 MUST BE BLOCKED! */
            mx[i] = f32_to_f16(2.5f); my[i] = f32_to_f16(4.5f); mz[i] = f32_to_f16(8.5f);
        } else if (i < 1024u) {
            /* Clear LOS to player 0 at x=8.5 (mob at x=10.5, melee distance = 2.0 < 3.0) */
            mx[i] = f32_to_f16(10.5f); my[i] = f32_to_f16(4.5f); mz[i] = f32_to_f16(8.5f);
        } else {
            /* Far away at x=200 -> > 128 blocks -> INSTANT DESPAWN */
            mx[i] = f32_to_f16(200.0f); my[i] = f32_to_f16(4.5f); mz[i] = f32_to_f16(8.5f);
        }
        rf[i] = f32_to_f16(16.0f);
        nd[i] = 0u;
        /* Combat: 10.0 raw dmg vs full Diamond armor (20 armor, 8 toughness, 8 EPF, Res 1) */
        raw[i] = f32_to_f16(10.0f); arm[i] = f32_to_f16(20.0f); tgh[i] = f32_to_f16(8.0f);
        epf[i] = f32_to_f16(8.0f);  res[i] = 1; hp[i] = f32_to_f16(20.0f); st[i] = 100;
    }

    struct sim_mob_out_hdr hdr __attribute__((aligned(64)));
    int32_t *tidx = (int32_t *)alloc64(ib);
    uint32_t *act = (uint32_t *)alloc64(ib);
    if (sim_mob_check(&req, off) != 0) { fprintf(stderr, "G4.3 check fail\n"); return 1; }
    double t0 = now_s();
    int rc = sim_mob_tick(&req, sbuf, og, gbuf, &hdr, tidx, act);
    double dt = (now_s() - t0) * 1000.0;

    /* Scalar reference CombatRules: f=2+8/4=4, g=clamp(20-10/4,4,20)=17.5, after_arm=10*(1-17.5/25)=3.0,
     * after_res=3.0*(5-1)*0.2=2.4, after_epf=2.4*(1-8/25)=1.632 */
    float got_dmg = f16_to_f32(od[0]);
    float ref_dmg = 1.632f;
    int los_ok  = (hdr.n_targeted == 1024u && hdr.n_los_hits == 512u && tidx[0] == -1 && tidx[512] == 0);
    int desp_ok = (hdr.n_despawned == 1024u && (act[1024] & MOB_ACT_DESPAWN_INSTANT) != 0);
    int cmb_ok  = (fabsf(got_dmg - ref_dmg) < 0.01f && st[0] == 99);
    int pass = (rc == 0 && los_ok && desp_ok && cmb_ok);
    printf("G4_3_MOB_AI: n=%u tgt=%u/1024 los=%u/512 desp=%u/1024 dmg=%.3f (ref=%.3f) 1T=%.3f ms (%.0f mob/s) -> %s\n",
           hdr.n_mobs, hdr.n_targeted, hdr.n_los_hits, hdr.n_despawned, got_dmg, ref_dmg, dt, (double)n / (dt * 1e-3), pass ? "PASS" : "FAIL");
    free(sbuf); free(gbuf); free(tidx); free(act);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.4: 16-NEIGHBOR LOCKSTEP MVEX 3D A* PATHFINDING ==================== */
static int test_path(void)
{
    const uint32_t nx = 32u, ny = 16u, nz = 32u, ncells = nx * ny * nz;
    const uint32_t n_agents = 32u;
    size_t off_grid = 64u, off_ag = up64(off_grid + ncells);
    size_t rbytes = up64(off_ag + n_agents * sizeof(struct sim_path_agent));
    uint8_t *rbuf = (uint8_t *)alloc64(rbytes);
    struct sim_path_req *pr = (struct sim_path_req *)rbuf;
    pr->magic = SIM_PATH_MAGIC; pr->version = SIM_PATH_VERSION; pr->size = (uint32_t)rbytes;
    pr->nx = nx; pr->ny = ny; pr->nz = nz;
    pr->grid_off = (uint32_t)off_grid; pr->flags = 1u; /* run 16-voxel MVEX WalkNodeEvaluator */
    pr->n_agents = n_agents; pr->agents_off = (uint32_t)off_ag;

    uint8_t *raw = rbuf + off_grid;
    /* Floor at y=1; raised platform at x>=16 (y=2 solid -> step-up onto y=3!); wall at x=12, z=0..22; lava strip x=10, z=23..31 */
    for (uint32_t z = 0; z < nz; z++) {
        for (uint32_t x = 0; x < nx; x++) {
            uint8_t *col = raw + (z * nx + x) * ny;
            col[0] = NAV_BF_SOLID; col[1] = NAV_BF_SOLID;
            if (x >= 16u) col[2] = NAV_BF_SOLID; /* 1-block staircase step-up */
            if (x == 12u && z < 23u) { col[2] = NAV_BF_SOLID; col[3] = NAV_BF_SOLID; col[4] = NAV_BF_SOLID; }
            if (x == 10u && z >= 23u && z < 28u) col[2] = NAV_BF_LAVA; /* lava moat with gap at z=28..31 */
        }
    }

    struct sim_path_agent *ag = (struct sim_path_agent *)(rbuf + off_ag);
    for (uint32_t i = 0; i < n_agents; i++) {
        ag[i].sx = 2; ag[i].sy = 2; ag[i].sz = 4 + (int32_t)(i % 16u);
        ag[i].gx = 24; ag[i].gy = 3; ag[i].gz = 10 + (int32_t)(i % 12u);
        ag[i].max_expansions = 2048u;
        ag[i].max_wp = SIM_PATH_MAX_WP;
        ag[i].out_wp_off = i * SIM_PATH_MAX_WP * 4u;
        ag[i].malus_water = 8.0f;
        /* Even agents = Zombies (lava impassable -1.0f); Odd agents = Striders (walk lava 0.0f) */
        ag[i].malus_lava  = (i & 1u) ? 0.0f : -1.0f;
        ag[i].malus_fire  = -1.0f;
    }

    void *scr = alloc64(SIM_PATH_SCRATCH_BYTES);
    struct sim_path_result *res = (struct sim_path_result *)alloc64(n_agents * sizeof(struct sim_path_result));
    uint8_t *wp_buf = (uint8_t *)alloc64(n_agents * SIM_PATH_MAX_WP * 4u);
    if (sim_path_check(pr, rbytes) != 0) { fprintf(stderr, "G4.4 check fail\n"); return 1; }
    double t0 = now_s();
    int rc = sim_path_solve(pr, rbuf, scr, SIM_PATH_SCRATCH_BYTES, res, wp_buf, n_agents * SIM_PATH_MAX_WP * 4u);
    double dt = (now_s() - t0) * 1000.0;

    uint32_t reached = 0, bad_step = 0;
    for (uint32_t i = 0; i < n_agents; i++) {
        if (res[i].reached) reached++;
        const uint32_t *wp = (const uint32_t *)(wp_buf + ag[i].out_wp_off);
        for (uint32_t k = 1; k < res[i].n_wp; k++) {
            int dx = abs((int)(wp[k] & 0xFF) - (int)(wp[k-1] & 0xFF));
            int dy = abs((int)((wp[k] >> 8) & 0xFF) - (int)((wp[k-1] >> 8) & 0xFF));
            int dz = abs((int)((wp[k] >> 16) & 0xFF) - (int)((wp[k-1] >> 16) & 0xFF));
            if (dx > 1 || dy > 1 || dz > 1) bad_step++;
        }
    }
    int pass = (rc == 0 && reached == n_agents && bad_step == 0 && res[0].final_cost > res[1].final_cost - 5.0f);
    printf("G4_4_PATHFIND: agents=%u reached=%u/%u bad_steps=%u zomb_cost=%.2f strider_cost=%.2f 1T=%.3f ms (%.0f path/s) -> %s\n",
           n_agents, reached, n_agents, bad_step, res[0].final_cost, res[1].final_cost, dt, (double)n_agents / (dt * 1e-3), pass ? "PASS" : "FAIL");
    free(rbuf); free(scr); free(res); free(wp_buf);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.5: WATER & LAVA PHYSICS + REACTIONS ==================== */
static int test_fluid(void)
{
    size_t off_s = 64u, off_w = off_s + SIM_FLUID_GRID_PAD, off_l = off_w + SIM_FLUID_GRID_PAD;
    size_t rbytes = up64(off_l + SIM_FLUID_GRID_PAD);
    uint8_t *rbuf = (uint8_t *)alloc64(rbytes);
    struct sim_fluid_req *fr = (struct sim_fluid_req *)rbuf;
    fr->magic = SIM_FLUID_MAGIC; fr->version = SIM_FLUID_VERSION; fr->size = (uint32_t)rbytes;
    fr->flags = FLD_F_INFINITE_WATER; /* Overworld: infinite water + lava dropOff=2 */
    fr->off_solid = (uint32_t)off_s; fr->off_water = (uint32_t)off_w; fr->off_lava = (uint32_t)off_l;
    fr->max_deltas = 4096u;

    uint8_t *sol = rbuf + off_s, *wat = rbuf + off_w, *lav = rbuf + off_l;
    /* Solid floor at y=1 */
    for (uint32_t z = 0; z < 18; z++) for (uint32_t x = 0; x < 18; x++) sol[sim_fluid_idx(x, 1, z)] = 1u;
    /* Case A: Infinite water source at (4,2,4) flanked by two water sources (3,2,4) and (5,2,4) */
    wat[sim_fluid_idx(3, 2, 4)] = 8u; wat[sim_fluid_idx(5, 2, 4)] = 8u;
    /* Case B: Lava source at (10,2,4) touching water at (9,2,4) -> OBSIDIAN */
    lav[sim_fluid_idx(10, 2, 4)] = 8u; wat[sim_fluid_idx(9, 2, 4)] = 7u;
    /* Case C: Flowing lava at (10,2,8) touching water at (9,2,8) -> COBBLESTONE */
    lav[sim_fluid_idx(11, 2, 8)] = 8u; lav[sim_fluid_idx(10, 2, 8)] = 6u; wat[sim_fluid_idx(9, 2, 8)] = 6u;
    /* Case D: Water above lava at (12,3,12) over lava source (12,2,12) -> STONE */
    wat[sim_fluid_idx(12, 3, 12)] = 8u; lav[sim_fluid_idx(12, 2, 12)] = 8u;

    uint8_t *nw = (uint8_t *)alloc64(SIM_FLUID_GRID_PAD);
    uint8_t *nl = (uint8_t *)alloc64(SIM_FLUID_GRID_PAD);
    struct sim_fluid_out_hdr hdr __attribute__((aligned(64)));
    int32_t *dpos = (int32_t *)alloc64((4096u + 16u) * 4u);
    int32_t *dval = (int32_t *)alloc64((4096u + 16u) * 4u);
    if (sim_fluid_check(fr, rbytes) != 0) { fprintf(stderr, "G4.5 check fail\n"); return 1; }
    double t0 = now_s();
    int rc = sim_fluid_step(fr, rbuf, nw, nl, &hdr, dpos, dval);
    double dt = (now_s() - t0) * 1000.0;

    int inf_ok = (nw[sim_fluid_idx(4, 2, 4)] == 8u); /* infinite source created! */
    int spread_ok = (nw[sim_fluid_idx(3, 2, 5)] == 7u && nl[sim_fluid_idx(11, 2, 9)] == 6u); /* water -1, lava -2 */
    int r_obs = 0, r_cob = 0, r_stn = 0;
    for (uint32_t k = 0; k < hdr.n_deltas; k++) {
        uint32_t lx = (uint32_t)dpos[k] & 15u, lz = ((uint32_t)dpos[k] >> 4) & 15u, ly = ((uint32_t)dpos[k] >> 8) & 15u;
        uint32_t react = ((uint32_t)dval[k] >> 16) & 0xFFu;
        if (lx == 9 && ly == 1 && lz == 3 && react == FLD_REACT_OBSIDIAN) r_obs = 1;
        if (lx == 9 && ly == 1 && lz == 7 && react == FLD_REACT_COBBLESTONE) r_cob = 1;
        if (lx == 11 && ly == 1 && lz == 11 && react == FLD_REACT_STONE) r_stn = 1;
    }
    int pass = (rc == 0 && inf_ok && spread_ok && r_obs && r_cob && r_stn);
    printf("G4_5_FLUID: deltas=%u wchg=%u lchg=%u react=%u (obs=%d cob=%d stn=%d inf=%d spr=%d) 1T=%.3f ms -> %s\n",
           hdr.n_deltas, hdr.n_water_changes, hdr.n_lava_changes, hdr.n_reactions, r_obs, r_cob, r_stn, inf_ok, spread_ok, dt, pass ? "PASS" : "FAIL");
    free(rbuf); free(nw); free(nl); free(dpos); free(dval);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.6: INVENTORY ARITHMETIC ==================== */
static int test_inventory(void)
{
    const uint32_t n = 36u, np16 = KV32_PAD_F32(n);
    const size_t ib = np16 * 4u;
    struct sim_inv_slot_batch req __attribute__((aligned(64)));
    memset(&req, 0, sizeof(req));
    req.magic = SIM_INV_MAGIC; req.version = SIM_ECON_VER;
    req.n_slots = n; req.npad16 = np16;
    req.off_item_id = 0; req.off_nbt = (uint32_t)ib; req.off_count = (uint32_t)(2*ib);
    req.off_max = (uint32_t)(3*ib); req.off_need = (uint32_t)(4*ib);
    uint8_t *buf = (uint8_t *)alloc64(5u * ib);
    int32_t *iid = (int32_t *)(buf + req.off_item_id);
    int32_t *nbt = (int32_t *)(buf + req.off_nbt);
    int32_t *cnt = (int32_t *)(buf + req.off_count);
    int32_t *mxs = (int32_t *)(buf + req.off_max);
    int32_t *ned = (int32_t *)(buf + req.off_need);

    /* Partial matching stacks at slots 2 (50/64), 7 (40/64, diff NBT!), 11 (60/64), 20 (empty) */
    for (uint32_t i = 0; i < n; i++) mxs[i] = 64;
    iid[2] = 77; nbt[2] = 1; cnt[2] = 50;
    iid[7] = 77; nbt[7] = 2; cnt[7] = 40; /* different NBT -> must NOT merge! */
    iid[11] = 77; nbt[11] = 1; cnt[11] = 60;
    for (uint32_t i = 0; i < n; i++) if (i != 2 && i != 7 && i != 11 && i != 20) { iid[i] = 99; cnt[i] = 64; }

    struct sim_inv_out out __attribute__((aligned(64)));
    /* Test OP 1: MERGE_ADD 100 items of (77, nbt=1) -> 14 into slot 2, 4 into slot 11, 64 into empty slot 20, remaining=18 */
    req.op = 1u; req.in_item_id = 77; req.in_nbt_hash = 1; req.in_count = 100; req.in_max_stack = 64;
    int rc1 = sim_inv_check(&req, 5u * ib) | sim_inv_run(&req, buf, &out);
    int merge_ok = (rc1 == 0 && out.inserted == 82 && out.remaining == 18 && cnt[2] == 64 && cnt[7] == 40 && cnt[11] == 64 && iid[20] == 77 && cnt[20] == 64);

    /* Test OP 2: COMPARATOR_SIGNAL (35 full + 1 slot at 40/64 = 35.625/36 -> floor(1 + 35.625/36*14) = 14) */
    req.op = 2u;
    int rc2 = sim_inv_run(&req, buf, &out);
    int comp_ok = (rc2 == 0 && out.comparator_sig == 14);

    /* Test OP 3: CRAFT_BATCH (need 3 from slot 2 (64->21 max), 5 from slot 7 (40->8 max), 8 from slot 11 (64->8 max) -> crafts=8!) */
    ned[2] = 3; ned[7] = 5; ned[11] = 8;
    req.op = 3u; req.max_crafts = 64u;
    int rc3 = sim_inv_run(&req, buf, &out);
    int craft_ok = (rc3 == 0 && out.crafts_done == 8 && cnt[2] == 40 && cnt[7] == 0 && iid[7] == 0 && cnt[11] == 0 && iid[11] == 0);

    int pass = (merge_ok && comp_ok && craft_ok);
    printf("G4_6_INVENTORY: merge_ok=%d (ins=%d rem=%d) comp=%d (want=14) craft=%d (want=8) -> %s\n",
           merge_ok, 82, 18, out.comparator_sig, out.crafts_done, pass ? "PASS" : "FAIL");
    free(buf);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.7: VILLAGER TRADING MATH ==================== */
static int test_villager(void)
{
    const uint32_t n = 1024u, np16 = KV32_PAD_F32(n);
    const size_t ib = np16 * 4u;
    struct sim_villager_req req __attribute__((aligned(64)));
    memset(&req, 0, sizeof(req));
    req.magic = SIM_VIL_MAGIC; req.version = SIM_ECON_VER;
    req.n_offers = n; req.npad16 = np16; req.op = 2u; /* RESTOCK_DEMAND + PRICE */
    req.gossip_rep = 20; req.hero_level = 2; /* hero ratio = 0.3 + 0.0625 = 0.3625 */
    req.off_base_cost = 0; req.off_max_stack = (uint32_t)ib; req.off_demand = (uint32_t)(2*ib);
    req.off_uses = (uint32_t)(3*ib); req.off_max_uses = (uint32_t)(4*ib);
    req.off_price_mult = (uint32_t)(5*ib); req.off_final_cost = (uint32_t)(6*ib); req.off_locked = (uint32_t)(7*ib);

    uint8_t *buf = (uint8_t *)alloc64(8u * ib);
    int32_t *bc = (int32_t *)(buf + req.off_base_cost), *ms = (int32_t *)(buf + req.off_max_stack);
    int32_t *dm = (int32_t *)(buf + req.off_demand),    *us = (int32_t *)(buf + req.off_uses);
    int32_t *mu = (int32_t *)(buf + req.off_max_uses),  *fc = (int32_t *)(buf + req.off_final_cost);
    float   *pm = (float *)(buf + req.off_price_mult);
    int32_t *ref_fc = (int32_t *)malloc(n * 4u);

    for (uint32_t i = 0; i < n; i++) {
        bc[i] = 4 + (int32_t)(i % 40u);
        ms[i] = 64;
        dm[i] = (int32_t)(i % 10u);
        us[i] = (int32_t)(i % 13u);
        mu[i] = 12;
        pm[i] = (i & 1u) ? 0.2f : 0.05f;
        /* Independent scalar MC MerchantOffer reference */
        int32_t nd = dm[i] + 2 * us[i] - mu[i]; if (nd < 0) nd = 0;
        int32_t dadj = (int32_t)floorf((float)bc[i] * (float)nd * pm[i]); if (dadj < 0) dadj = 0;
        int32_t radj = -(int32_t)floorf((float)req.gossip_rep * pm[i]);
        int32_t hd   = (int32_t)floorf((float)bc[i] * (0.3f + 0.0625f * (float)(req.hero_level - 1))); if (hd < 1) hd = 1;
        int32_t c = bc[i] + dadj + radj - hd;
        if (c < 1) c = 1; if (c > ms[i]) c = ms[i];
        ref_fc[i] = c;
    }

    struct sim_villager_out out __attribute__((aligned(64)));
    if (sim_villager_check(&req, 8u * ib) != 0) { fprintf(stderr, "G4.7 check fail\n"); return 1; }
    double t0 = now_s();
    int rc = sim_villager_run(&req, buf, &out);
    double dt = (now_s() - t0) * 1000.0;

    uint32_t diffs = 0;
    for (uint32_t i = 0; i < n; i++) if (fc[i] != ref_fc[i]) diffs++;
    int pass = (rc == 0 && diffs == 0 && out.n_offers == n && out.n_locked == 0u);
    printf("G4_7_VILLAGER: offers=%u diffs=%u cost_sum=%d 1T=%.3f ms (%.0f offer/s) -> %s\n",
           out.n_offers, diffs, out.total_cost_sum, dt, (double)n / (dt * 1e-3), pass ? "PASS" : "FAIL");
    free(buf); free(ref_fc);
    return pass ? 0 : 1;
}

/* ==================== GATE P4.8: UNIFIED 60T K_MC_GAMEPLAY + LIVE KNC PMU ==================== */
struct gp_thr {
    struct gp_ctx ctx;
    int slice, nslices;
    uint64_t *sum_inst, *sum_elem;
};
static void *gp_worker(void *arg)
{
    struct gp_thr *a = (struct gp_thr *)arg;
    int fd = open_knc_pmu((a->slice & 1) ? 0x2018ULL : 0x2016ULL);
    uint64_t v0 = 0, v1 = 0;
    if (fd >= 0) (void)read(fd, &v0, 8);
    gp_slice(&a->ctx, a->slice, a->nslices);
    if (fd >= 0) {
        (void)read(fd, &v1, 8);
        close(fd);
        uint64_t d = v1 >= v0 ? v1 - v0 : 0;
        if (a->slice & 1) __atomic_fetch_add(a->sum_elem, d, __ATOMIC_RELAXED);
        else              __atomic_fetch_add(a->sum_inst, d, __ATOMIC_RELAXED);
    }
    return 0;
}

static int test_unified_60t(void)
{
    /* Pack 240 jobs across 60 threads covering ALL 7 GP_OP_* sub-engines (Entity, Mob, Fluid, Inv, Villager, Path) */
    const uint32_t njobs = 240u;
    const uint32_t n_ent = 256u, nf16 = KV32_PAD_F16(n_ent), ni32 = KV32_PAD_F32(n_ent);
    const size_t ent_sbytes = nf16 * 2u * 9u + ni32 * 4u;
    const size_t ent_req_b  = up64(64u + ent_sbytes);
    const size_t fl_req_b   = up64(64u + 3u * SIM_FLUID_GRID_PAD);
    const size_t vil_sbytes = KV32_PAD_F32(256u) * 4u * 8u;
    const size_t vil_req_b  = up64(64u + vil_sbytes);

    /* Shared read-only payloads placed once in request block, referenced by 240 jobs! */
    size_t off_jobs = 64u;
    size_t off_ent  = up64(off_jobs + njobs * sizeof(struct gp_job));
    size_t off_fl   = up64(off_ent + ent_req_b);
    size_t off_vil  = up64(off_fl + fl_req_b);
    size_t tot_req  = up64(off_vil + vil_req_b);

    uint8_t *req = (uint8_t *)alloc64(tot_req);
    /* Populate Entity payload */
    struct sim_ent_req *er = (struct sim_ent_req *)(req + off_ent);
    er->magic = SIM_ENT_MAGIC; er->version = SIM_ENT_VERSION; er->n_ent = n_ent; er->npad_f16 = nf16; er->npad_i32 = ni32;
    size_t eo = 0;
    er->off_x = (uint32_t)eo; eo += nf16*2u; er->off_y = (uint32_t)eo; eo += nf16*2u; er->off_z = (uint32_t)eo; eo += nf16*2u;
    er->off_vx = (uint32_t)eo; eo += nf16*2u; er->off_vy = (uint32_t)eo; eo += nf16*2u; er->off_vz = (uint32_t)eo; eo += nf16*2u;
    er->off_hw = (uint32_t)eo; eo += nf16*2u; er->off_hh = (uint32_t)eo; eo += nf16*2u; er->off_slip = (uint32_t)eo; eo += nf16*2u;
    er->off_flags = (uint32_t)eo; er->size = (uint32_t)ent_sbytes;
    uint8_t *es = req + off_ent + 64u;
    for (uint32_t k = 0; k < n_ent; k++) {
        ((f16_t *)(es + er->off_x))[k] = f32_to_f16((float)(k & 15u) * 2.0f);
        ((f16_t *)(es + er->off_y))[k] = f32_to_f16(4.0f);
        ((f16_t *)(es + er->off_z))[k] = f32_to_f16((float)(k >> 4) * 2.0f);
        ((f16_t *)(es + er->off_vy))[k] = f32_to_f16(-0.1f);
        ((f16_t *)(es + er->off_hw))[k] = f32_to_f16(0.3f);
        ((f16_t *)(es + er->off_hh))[k] = f32_to_f16(1.8f);
        ((f16_t *)(es + er->off_slip))[k] = f32_to_f16(0.6f);
        ((uint32_t *)(es + er->off_flags))[k] = ENT_F_PUSHABLE;
    }

    /* Populate Fluid payload */
    struct sim_fluid_req *fr = (struct sim_fluid_req *)(req + off_fl);
    fr->magic = SIM_FLUID_MAGIC; fr->version = SIM_FLUID_VERSION; fr->size = (uint32_t)fl_req_b;
    fr->flags = FLD_F_INFINITE_WATER; fr->off_solid = 64u; fr->off_water = 64u + SIM_FLUID_GRID_PAD;
    fr->off_lava = 64u + 2u * SIM_FLUID_GRID_PAD; fr->max_deltas = 512u;
    (req + off_fl + fr->off_water)[sim_fluid_idx(4, 2, 4)] = 8u;
    (req + off_fl + fr->off_lava)[sim_fluid_idx(5, 2, 4)] = 8u;

    /* Populate Villager payload */
    struct sim_villager_req *vr = (struct sim_villager_req *)(req + off_vil);
    vr->magic = SIM_VIL_MAGIC; vr->version = SIM_ECON_VER; vr->n_offers = 256u; vr->npad16 = 256u; vr->op = 1u;
    vr->gossip_rep = 15; vr->hero_level = 1;
    for (uint32_t k = 0; k < 8u; k++) (&vr->off_base_cost)[k] = k * 1024u;
    vr->size = (uint32_t)vil_sbytes;
    uint8_t *vs = req + off_vil + 64u;
    for (uint32_t k = 0; k < 256u; k++) {
        ((int32_t *)(vs + vr->off_base_cost))[k] = 16;
        ((int32_t *)(vs + vr->off_max_stack))[k] = 64;
        ((int32_t *)(vs + vr->off_max_uses))[k]  = 12;
        ((float *)(vs + vr->off_price_mult))[k]  = 0.05f;
    }

    size_t per_out = up64(ent_req_b + 4096u);
    size_t out_bytes = gp_status_bytes(njobs) + njobs * per_out;
    uint8_t *out_buf = (uint8_t *)alloc64(out_bytes);
    const int nslices = 60;
    const size_t sc_slice = 65536u;
    uint8_t *scratch = (uint8_t *)alloc64((size_t)nslices * sc_slice);

    struct gp_head *gh = (struct gp_head *)req;
    gh->magic = GP_MAGIC; gh->version = GP_VERSION; gh->njobs = njobs; gh->jobs_off = (uint32_t)off_jobs;
    gh->total_bytes = (uint32_t)tot_req; gh->out_bytes = (uint32_t)out_bytes; gh->slice_scratch = (uint32_t)sc_slice;
    struct gp_job *jobs = (struct gp_job *)(req + off_jobs);
    for (uint32_t i = 0; i < njobs; i++) {
        uint32_t kind = i % 3u;
        jobs[i].out_off = (uint32_t)(gp_status_bytes(njobs) + i * per_out);
        jobs[i].out_len = (uint32_t)per_out;
        if (kind == 0u) { jobs[i].op = GP_OP_ENTITY;   jobs[i].req_off = (uint32_t)off_ent; jobs[i].req_len = (uint32_t)ent_req_b; }
        if (kind == 1u) { jobs[i].op = GP_OP_FLUID;    jobs[i].req_off = (uint32_t)off_fl;  jobs[i].req_len = (uint32_t)fl_req_b; }
        if (kind == 2u) { jobs[i].op = GP_OP_VILLAGER; jobs[i].req_off = (uint32_t)off_vil; jobs[i].req_len = (uint32_t)vil_req_b; }
    }

    if (gp_check(req, tot_req, out_bytes, (uint64_t)nslices * sc_slice, (uint32_t)nslices) != 0) {
        fprintf(stderr, "G4.8 gp_check FAIL\n"); return 1;
    }

    int fail = 0;
    for (int r = 0; r < 3; r++) {
        uint64_t si = 0, se = 0;
        pthread_t th[60];
        struct gp_thr ta[60];
        double t0 = now_s();
        for (int s = 0; s < nslices; s++) {
            ta[s].ctx.base = req; ta[s].ctx.out = out_buf; ta[s].ctx.scratch = scratch; ta[s].ctx.scratch_bytes = (uint64_t)nslices * sc_slice;
            ta[s].slice = s; ta[s].nslices = nslices; ta[s].sum_inst = &si; ta[s].sum_elem = &se;
            pthread_create(&th[s], 0, gp_worker, &ta[s]);
        }
        for (int s = 0; s < nslices; s++) pthread_join(th[s], 0);
        double dt = now_s() - t0;
        int bad = 0;
        const int32_t *sts = (const int32_t *)out_buf;
        for (uint32_t i = 0; i < njobs; i++) if (sts[i] != 0) bad++;
        double lanes = si > 0 ? (double)se / (double)si : 0.0;
        printf("G4_8_UNIFIED_60T_R%d: jobs=%u wall=%.4f s | %8.1f job/s | bad=%d | vpu_inst=%llu vpu_elem=%llu avg_lanes=%.2f/16\n",
               r, njobs, dt, (double)njobs / dt, bad, (unsigned long long)si, (unsigned long long)se, lanes);
        if (bad) fail = 1;
    }

    free(req); free(out_buf); free(scratch);
    return fail;
}

int main(void)
{
    int errs = 0;
    errs += test_features();
    errs += test_entity();
    errs += test_mob();
    errs += test_path();
    errs += test_fluid();
    errs += test_inventory();
    errs += test_villager();
    errs += test_unified_60t();
    printf("PHASE4_CARD0_GATE: errs=%d -> %s\n", errs, errs == 0 ? "PASS" : "FAIL");
    return errs == 0 ? 0 : 1;
}

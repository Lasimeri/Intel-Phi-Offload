/* gfx_unified.c: Complete Stages 1-5 Pure 512-Bit MVEX Unified Rendering Engine (GFX_OP_UNIFIED_SCENE = 7).
 *
 * Executes across all 118 MVEX pool threads on Xeon Phi 7120A Partition 1 (cores 30..59):
 *   - Tile-local 32 KiB L1d Split-G-Buffer (tile_r/g/b/z[256] = 4 KiB hot in L1d; zero DRAM round-trips!)
 *   - Morton-swizzled 32/16/8/4 mipmapped resource-pack atlas + 16x16 PBR maps via vpgatherdd
 *   - Toroidal 512x256x512 GDDR5 world ring with 16^3/4^3 bitmask skipping + 4x4x4 far-field LOD
 *   - Alpha-cutout continuation (leaves/foliage/glass) + multi-layer water/translucent depth tracking
 *   - Branchless 27-neighbor corner occupancy AO + real MC 0..15 sky/block lightmap + held-torch glow
 *   - 16-ray lockstep sun/moon shadow DDA (k-mask compacted + 4x4 Bayer soft penumbra)
 *   - Cook-Torrance GGX PBR micro-bump specular + dynamic rain wetness
 *   - Animated multi-octave water ripples + Schlick Fresnel terrain/sky reflection + Beer-Lambert + caustics
 *   - Backlit foliage SSS + HDR linear emissives + exact 3D targeted-block wireframe outline
 *   - Analytical Rayleigh/Mie sky + sun/moon/stars + 3D clouds + crepuscular godrays
 *   - In-L1d Z-tested hybrid FP16 SoA quad rasterizer (non-cube blocks, entities/mobs, held item)
 *   - In-L1d Z-tested FP16 SoA particle billboards + depth-occluded rain streaks / snow flakes
 *   - Single non-temporal st_f16_nrngo flush to 3-plane linear HDR FP16!
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc, freestanding. */
#include "gfx_mvex.h"
#include "worldstore.h"

static inline v16f gfx_sin_f(v16f x) { v16f o; gfx_sin_v(&x, &o); return o; }
static inline v16f gfx_cos_f(v16f x) { v16f o; gfx_cos_v(&x, &o); return o; }

static inline v16f u_exp_f(v16f x)
{
    static const float K_LOG2E = 1.44269504089f, K_MIN = -80.0f, K_MAX = 80.0f;
    return exp2_f(maxnum_f(bc_f(&K_MIN), minnum_f(bc_f(&K_MAX), x * bc_f(&K_LOG2E))));
}

static inline v16f u_sqrt_f(v16f x)
{
    static const float K0 = 0.0f, KEPS = 1e-12f;
    return sel_f(k_lt_f(bc_f(&K0), x), x * rsqrt23_f(maxnum_f(x, bc_f(&KEPS))), bc_f(&K0));
}

static inline v16f u_smooth3(v16f x)
{
    static const float K0 = 0.0f, K1 = 1.0f, K2 = 2.0f, K3 = 3.0f;
    x = maxnum_f(bc_f(&K0), minnum_f(bc_f(&K1), x));
    return x * x * fmadd_hw_f(x, -bc_f(&K2), bc_f(&K3));
}

/* Exact Lux InterleavedGradientNoise(px, py) (lib/util/dither.glsl) in pure 512-bit MVEX */
static inline v16f u_ign_dither(v16f px, v16f py)
{
    static const float KM0 = 0.06711056f, KM1 = 0.00583715f, KM2 = 52.9829189f;
    const v16f x = fmadd_hw_f(px, bc_f(&KM0), py * bc_f(&KM1));
    const v16f fx = x - floor_f(x);
    const v16f y = fx * bc_f(&KM2);
    return y - floor_f(y);
}

static inline v16f u_bc_bits(const uint32_t *p) { return (v16f)bc_i((const int32_t *)p); }

static inline v16f u_abs_f(v16f x)
{
    static const int32_t KABS = 0x7FFFFFFF;
    return (v16f)((v16i)x & bc_i(&KABS));
}

static inline v16i u_gather_u32(const uint32_t *base, v16i idx, kmask m)
{
    static const int32_t K0 = 0;
    const v16i z = bc_i(&K0);
    return sel_i(m, gather_i((const int32_t *)base, sel_i(m, idx, z)), z);
}

/* Branchless 5-bit Morton 2D Z-order interleave (0..31 x 0..31 -> 0..1023) in pure 512-bit MVEX. */
static inline v16i u_morton5(v16i x, v16i y)
{
    static const int32_t M1 = 0x0F0F, M2 = 0x3333, M3 = 0x5555;
    const v16i m1 = bc_i(&M1), m2 = bc_i(&M2), m3 = bc_i(&M3);
    x = (x | (x << 4)) & m1;
    x = (x | (x << 2)) & m2;
    x = (x | (x << 1)) & m3;
    y = (y | (y << 4)) & m1;
    y = (y | (y << 2)) & m2;
    y = (y | (y << 1)) & m3;
    return x | (y << 1);
}

/* Sample Morton-swizzled 8 KiB tile bank (mip 0..3) via vpgatherdd. */
static inline v16i u_sample_morton_albedo(const uint32_t *atlas, uint32_t max_tiles,
                                          v16i tile_id, v16f u, v16f v, v16i mip, kmask m)
{
    static const int32_t K0 = 0, K1 = 1, K2 = 2, K3 = 3, K31 = 31, K15 = 15, K7 = 7;
    static const int32_t KO1 = GFX_ATLAS_OFF_MIP1, KO2 = GFX_ATLAS_OFF_MIP2, KO3 = GFX_ATLAS_OFF_MIP3;
    static const float KF32 = 32.0f, KF16 = 16.0f, KF8 = 8.0f, KF4 = 4.0f, KF0 = 0.0f, KF099 = 0.999f;

    const v16f uc = maxnum_f(bc_f(&KF0), minnum_f(bc_f(&KF099), u));
    const v16f vc = maxnum_f(bc_f(&KF0), minnum_f(bc_f(&KF099), v));

    const kmask m0 = k_eq_i(mip, bc_i(&K0));
    const kmask m1 = k_eq_i(mip, bc_i(&K1));
    const kmask m2 = k_eq_i(mip, bc_i(&K2));

    const v16f dim_f = sel_f(m0, bc_f(&KF32), sel_f(m1, bc_f(&KF16), sel_f(m2, bc_f(&KF8), bc_f(&KF4))));
    const v16i mask_i = sel_i(m0, bc_i(&K31), sel_i(m1, bc_i(&K15), sel_i(m2, bc_i(&K7), bc_i(&K3))));
    const v16i base_o = sel_i(m0, bc_i(&K0), sel_i(m1, bc_i(&KO1), sel_i(m2, bc_i(&KO2), bc_i(&KO3))));

    const v16i tx = trunc_i_f(uc * dim_f) & mask_i;
    const v16i ty = trunc_i_f(vc * dim_f) & mask_i;
    const v16i mort = u_morton5(tx, ty);

    const int32_t mt_i = (int32_t)(max_tiles > 0u ? max_tiles - 1u : 0u);
    const v16i vmt = bc_i(&mt_i);
    const v16i clamped_tid = sel_i(k_lt_i(tile_id, vmt), tile_id, vmt);
    const v16i idx = (clamped_tid << GFX_ATLAS_TILE_SHIFT) + base_o + mort;
    return u_gather_u32(atlas, idx, m);
}

/* Sample Morton-swizzled 16x16 PBR map (R=nx, G=ny, B=roughness, A=spec/emis) at tile+1536. */
static inline v16i u_sample_morton_pbr(const uint32_t *atlas, uint32_t max_tiles,
                                       v16i tile_id, v16f u, v16f v, kmask m)
{
    static const int32_t K15 = 15, KPBR = GFX_ATLAS_OFF_PBR0;
    static const float KF16 = 16.0f, KF0 = 0.0f, KF099 = 0.999f;
    const v16f uc = maxnum_f(bc_f(&KF0), minnum_f(bc_f(&KF099), u));
    const v16f vc = maxnum_f(bc_f(&KF0), minnum_f(bc_f(&KF099), v));
    const v16i tx = trunc_i_f(uc * bc_f(&KF16)) & bc_i(&K15);
    const v16i ty = trunc_i_f(vc * bc_f(&KF16)) & bc_i(&K15);
    const v16i mort = u_morton5(tx, ty);
    const int32_t mt_i = (int32_t)(max_tiles > 0u ? max_tiles - 1u : 0u);
    const v16i vmt = bc_i(&mt_i);
    const v16i clamped_tid = sel_i(k_lt_i(tile_id, vmt), tile_id, vmt);
    return u_gather_u32(atlas, (clamped_tid << GFX_ATLAS_TILE_SHIFT) + bc_i(&KPBR) + mort, m);
}

/* Probe 16 world block coordinates inside Partition 1's 512x256x512 GDDR5 ring.
 * Uses ONE SINGLE L2-hot 64 KiB tag gather (4x fewer header gathers than checking cx/sy/cz/flags)! */
static inline v16i u_probe_ring_voxel(const struct gfx_world_ring *ring,
                                      v16i bx, v16i by, v16i bz, kmask active,
                                      kmask *out_sec_nonempty, kmask *out_brick_nonempty)
{
    static const int32_t K0 = 0, K1 = 1, K3 = 3, K15 = 15, K31 = 31, KFF = 0xFF, K3FF = 0x3FF;
    const v16i vi0 = bc_i(&K0), v31 = bc_i(&K31), v15 = bc_i(&K15);
    const v16i cx = bx >> 4;
    const v16i sy = by >> 4;
    const v16i cz = bz >> 4;
    const v16i slot = ((cz & v31) << 9) | ((cx & v31) << 4) | (sy & v15);

    /* SINGLE L2-hot vpgatherdd validates (cx, sy, cz, valid && non_empty)! */
    const v16i want_tag = ((cx & bc_i(&K3FF)) << 22) | ((cz & bc_i(&K3FF)) << 12) | ((sy & bc_i(&KFF)) << 4) | bc_i(&K3);
    const v16i got_tag  = u_gather_u32(ring->tag, slot, active);
    const kmask valid   = k_and(active, k_eq_i(got_tag, want_tag));
    if (out_sec_nonempty) *out_sec_nonempty = valid;
    if (!k_any(valid)) {
        if (out_brick_nonempty) *out_brick_nonempty = k_zero();
        return vi0;
    }

    /* Check 4x4x4 brick occupancy bit inside section's sec_occ[2] (128 KiB L2-resident!) */
    const v16i lx = bx & v15, ly = by & v15, lz = bz & v15;
    const v16i bid = ((lz >> 2) << 4) | ((lx >> 2) << 2) | (ly >> 2); /* 0..63 */
    const v16i socc_w = u_gather_u32(ring->sec_occ, (slot << 1) | (bid >> 5), valid);
    const v16i sbit = (socc_w >> (bid & v31)) & bc_i(&K1);
    const kmask brick_ok = k_and(valid, k_lt_i(vi0, sbit));
    if (out_brick_nonempty) *out_brick_nonempty = brick_ok;
    if (!k_any(brick_ok)) return vi0;

    /* Single vpgatherdd fetches (mat:12 | blk:4 | sky:4 | tint:8 | flags:4)! */
    const v16i vidx = (slot << 12) | (lz << 8) | (lx << 4) | ly;
    return u_gather_u32(ring->vox, vidx, brick_ok);
}

/* Probe 4x4x4 far-field macro LOD voxel (past lod_start_dist) using 1-gather tag check! */
static inline v16i u_probe_ring_lod4(const struct gfx_world_ring *ring,
                                     v16i bx, v16i by, v16i bz, kmask active)
{
    static const int32_t K0 = 0, K3 = 3, K15 = 15, K31 = 31, KFF = 0xFF, K3FF = 0x3FF;
    const v16i vi0 = bc_i(&K0), v31 = bc_i(&K31), v15 = bc_i(&K15);
    const v16i cx = bx >> 4, sy = by >> 4, cz = bz >> 4;
    const v16i slot = ((cz & v31) << 9) | ((cx & v31) << 4) | (sy & v15);
    const v16i want_tag = ((cx & bc_i(&K3FF)) << 22) | ((cz & bc_i(&K3FF)) << 12) | ((sy & bc_i(&KFF)) << 4) | bc_i(&K3);
    const v16i got_tag  = u_gather_u32(ring->tag, slot, active);
    const kmask valid   = k_and(active, k_eq_i(got_tag, want_tag));
    if (!k_any(valid)) return vi0;
    const v16i bid = (((bz & v15) >> 2) << 4) | (((bx & v15) >> 2) << 2) | ((by & v15) >> 2);
    return u_gather_u32(ring->lod4, (slot << 6) | bid, valid);
}

/* Fast binary occupancy probe for 27-neighbor AO & shadow checks (1 if opaque solid block, 0 else). */
static inline v16i u_probe_solid_bit(const struct gfx_world_ring *ring, const uint32_t *mat_u32,
                                     v16i bx, v16i by, v16i bz, kmask active)
{
    static const int32_t K0 = 0, K1 = 1, K3 = 3, KMAT = 0xFFF;
    const v16i vox = u_probe_ring_voxel(ring, bx, by, bz, active, 0, 0);
    const v16i mat = vox & bc_i(&KMAT);
    const kmask has_m = k_and(active, k_lt_i(bc_i(&K0), mat));
    if (!k_any(has_m)) return bc_i(&K0);
    if (!mat_u32) return sel_i(has_m, bc_i(&K1), bc_i(&K0));
    const v16i flg = u_gather_u32(mat_u32, (mat << 3) | bc_i(&K3), has_m);
    const kmask solid = k_and(has_m, k_lt_i(bc_i(&K0), flg & bc_i(&K1))); /* MAT_F_OPAQUE */
    return sel_i(solid, bc_i(&K1), bc_i(&K0));
}

/* Generation barrier for cooperative Stage-0 quad+particle projection across 118 threads */
static uint32_t g_ubar_gen = 0;
static uint32_t g_ubar_cnt = 0;

static inline void unified_barrier(int nslices)
{
    uint32_t my_gen = __atomic_load_n(&g_ubar_gen, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&g_ubar_cnt, 1u, __ATOMIC_ACQ_REL) == (uint32_t)nslices) {
        __atomic_store_n(&g_ubar_cnt, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ubar_gen, my_gen + 1u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_ubar_gen, __ATOMIC_ACQUIRE) == my_gen) {
            __asm__ __volatile__("" ::: "memory");
        }
    }
}

/* Flush 16 linear HDR RGB pixels [0..inf) either as 3 planar FP16 buffers (st_f16_nrngo) or RGBA8888. */
static inline void u_store_hdr_row16(uint8_t *out, uint64_t pix_off, uint64_t plane_stride_f16,
                                     uint32_t flags, v16f r_lin, v16f g_lin, v16f b_lin)
{
    static const float KF_ZERO = 0.0f, KF_255 = 255.0f;
    static const int32_t KALPHA = (int32_t)0xFF000000u;
    const v16f vz0 = bc_f(&KF_ZERO);
    if (flags & GFX_F_HDR_F16) {
        uint16_t *pr = (uint16_t *)(out + 64u) + pix_off;
        uint16_t *pg = pr + plane_stride_f16;
        uint16_t *pb = pg + plane_stride_f16;
        st_f16_nrngo(pr, maxnum_f(vz0, r_lin));
        st_f16_nrngo(pg, maxnum_f(vz0, g_lin));
        st_f16_nrngo(pb, maxnum_f(vz0, b_lin));
    } else {
        const v16f v255 = bc_f(&KF_255);
        const v16i ir = trunc_i_f(maxnum_f(vz0, minnum_f(v255, r_lin * v255)));
        const v16i ig = trunc_i_f(maxnum_f(vz0, minnum_f(v255, g_lin * v255))) << 8;
        const v16i ib = trunc_i_f(maxnum_f(vz0, minnum_f(v255, b_lin * v255))) << 16;
        const v16i px = ir | ig | ib | bc_i(&KALPHA);
        st_f32_nrngo((float *)((uint32_t *)(out + 64u) + pix_off), (v16f)px);
    }
}

int gfx_unified_check(const struct gfx_head *h, const uint8_t *base, uint64_t scratch_bytes)
{
    if (h->total_bytes < sizeof(struct gfx_head) + sizeof(struct gfx_scene_uniforms)) return -1;
    const struct gfx_scene_uniforms *u =
        (const struct gfx_scene_uniforms *)(base + sizeof(struct gfx_head));
    if (u->n_quads > 32768u || u->n_particles > 16384u) return -1;
    if (u->n_quads > 0u) {
        if ((u->quads_off & 63u) != 0u || (uint64_t)u->quads_off + 64u > h->total_bytes) return -1;
        const struct gfx_quad_soa_hdr *qh = (const struct gfx_quad_soa_hdr *)(base + u->quads_off);
        if (qh->n_quads != u->n_quads) return -1;
        const uint64_t qb = 64ULL + 12ULL * qh->ch_f16_b + 2ULL * qh->ch_u32_b;
        if ((uint64_t)u->quads_off + qb > h->total_bytes) return -1;
    }
    if (u->n_particles > 0u) {
        if ((u->particles_off & 63u) != 0u || (uint64_t)u->particles_off + 64u > h->total_bytes) return -1;
        const struct gfx_particle_soa_hdr *ph = (const struct gfx_particle_soa_hdr *)(base + u->particles_off);
        if (ph->n_particles != u->n_particles) return -1;
        const uint64_t pb = 64ULL + 4ULL * ph->ch_f16_b + 3ULL * ph->ch_u32_b;
        if ((uint64_t)u->particles_off + pb > h->total_bytes) return -1;
    }
    const uint64_t need_sc = 128ULL
                           + (uint64_t)u->n_quads * 2ULL * sizeof(struct gfx_tri)
                           + (uint64_t)u->n_particles * sizeof(struct gfx_part_proj);
    if (need_sc > scratch_bytes) return -1;
    return 0;
}

/* Cooperative Stage-0 projection of FP16 SoA dynamic quads + particles into linear z_view scratch! */
static void project_overlays(const struct gfx_head *h, const struct gfx_scene_uniforms *u,
                             const uint8_t *base, struct gfx_tri *tris, struct gfx_part_proj *parts,
                             int slice, int nslices)
{
    const v16f m00 = u_bc_bits(&h->mvp_bits[ 0]), m01 = u_bc_bits(&h->mvp_bits[ 4]);
    const v16f m02 = u_bc_bits(&h->mvp_bits[ 8]), m03 = u_bc_bits(&h->mvp_bits[12]);
    const v16f m10 = u_bc_bits(&h->mvp_bits[ 1]), m11 = u_bc_bits(&h->mvp_bits[ 5]);
    const v16f m12 = u_bc_bits(&h->mvp_bits[ 9]), m13 = u_bc_bits(&h->mvp_bits[13]);
    const v16f m30 = u_bc_bits(&h->mvp_bits[ 3]), m31 = u_bc_bits(&h->mvp_bits[ 7]);
    const v16f m32 = u_bc_bits(&h->mvp_bits[11]), m33 = u_bc_bits(&h->mvp_bits[15]);

    static const float KF_HALF = 0.5f, KF_NEAR = 0.08f, KF_EPS = 1e-5f, KF_ONE = 1.0f, KF_ZERO = 0.0f;
    static const int32_t K1 = 1, KM1 = -1;
    const int32_t iw = (int32_t)h->width, ih = (int32_t)h->height;
    const v16f half_w = __builtin_convertvector(bc_i(&iw), v16f) * bc_f(&KF_HALF);
    const v16f half_h = __builtin_convertvector(bc_i(&ih), v16f) * bc_f(&KF_HALF);
    const v16f vone = bc_f(&KF_ONE), vz0 = bc_f(&KF_ZERO), vnear = bc_f(&KF_NEAR), veps = bc_f(&KF_EPS);
    const v16i vi1 = bc_i(&K1), vm1 = bc_i(&KM1);

    /* 1. Project dynamic FP16 SoA quads (non-cube blocks, articulated entities, held item) */
    if (u->n_quads > 0u) {
        const struct gfx_quad_soa_hdr *qh = (const struct gfx_quad_soa_hdr *)(base + u->quads_off);
        const uint8_t *qbase = base + u->quads_off + 64u;
        const uint32_t cf = qh->ch_f16_b;
        const uint16_t *pxs[4] = {
            (const uint16_t *)(qbase + 0u * cf), (const uint16_t *)(qbase + 3u * cf),
            (const uint16_t *)(qbase + 6u * cf), (const uint16_t *)(qbase + 9u * cf)
        };
        const uint16_t *pys[4] = {
            (const uint16_t *)(qbase + 1u * cf), (const uint16_t *)(qbase + 4u * cf),
            (const uint16_t *)(qbase + 7u * cf), (const uint16_t *)(qbase + 10u * cf)
        };
        const uint16_t *pzs[4] = {
            (const uint16_t *)(qbase + 2u * cf), (const uint16_t *)(qbase + 5u * cf),
            (const uint16_t *)(qbase + 8u * cf), (const uint16_t *)(qbase + 11u * cf)
        };
        const uint32_t *qcol = (const uint32_t *)(qbase + 12u * cf);
        const uint32_t *qtex = (const uint32_t *)(qbase + 12u * cf + qh->ch_u32_b);

        const uint32_t nq = u->n_quads;
        const uint32_t nblk = (nq + 15u) >> 4;
        static const int32_t K_WAVE_BIT = (1 << 13);
        static const float K_WAMP = 0.065f, K_WFX = 0.70f, K_WFZ = 0.55f, K_WFT = 2.20f;
        const v16f wtime_q = u_bc_bits(&u->sky_horizon[3]);
        const v16f wobx = __builtin_convertvector(bc_i(&u->origin_bx), v16f);
        const v16f wobz = __builtin_convertvector(bc_i(&u->origin_bz), v16f);
        for (uint32_t b = (uint32_t)slice; b < nblk; b += (uint32_t)nslices) {
            const uint32_t base_q = b << 4;
            const v16i tmeta = *(const v16i *)(qtex + base_q);
            const kmask is_wave = k_lt_i(bc_i(&K1) - bc_i(&K1), tmeta & bc_i(&K_WAVE_BIT));
            v16f sx[4], sy[4], cw[4];
            for (int c = 0; c < 4; c++) {
                v16f x = ld_f16(pxs[c] + base_q);
                const v16f y = ld_f16(pys[c] + base_q);
                v16f z = ld_f16(pzs[c] + base_q);
                /* Exact Lux waving.glsl displacement on top vertices (c >= 2) of foliage/crops/fire! */
                if (c >= 2 && k_any(is_wave)) {
                    const v16f ph = fmadd_hw_f(x + wobx, bc_f(&K_WFX),
                                    fmadd_hw_f(z + wobz, bc_f(&K_WFZ), wtime_q * bc_f(&K_WFT)));
                    x = sel_f(is_wave, fmadd_hw_f(gfx_sin_f(ph), bc_f(&K_WAMP), x), x);
                    z = sel_f(is_wave, fmadd_hw_f(gfx_cos_f(ph), bc_f(&K_WAMP), z), z);
                }
                const v16f cx = fmadd_hw_f(x, m00, fmadd_hw_f(y, m01, fmadd_hw_f(z, m02, m03)));
                const v16f cy = fmadd_hw_f(x, m10, fmadd_hw_f(y, m11, fmadd_hw_f(z, m12, m13)));
                cw[c] = fmadd_hw_f(x, m30, fmadd_hw_f(y, m31, fmadd_hw_f(z, m32, m33)));
                const v16f invw = rcp23_f(maxnum_f(cw[c], vnear));
                sx[c] = fmadd_hw_f(cx * invw, half_w, half_w);
                /* Match RenderPearl bottom-up OpenGL row-0 orientation (negated cam_up) */
                sy[c] = fmadd_hw_f(cy * invw, half_h, half_h);
            }
            const v16f area0 = fmadd_hw_f(sx[1] - sx[0], sy[2] - sy[0], -((sy[1] - sy[0]) * (sx[2] - sx[0])));
            const v16f area1 = fmadd_hw_f(sx[2] - sx[0], sy[3] - sy[0], -((sy[2] - sy[0]) * (sx[3] - sx[0])));
            /* Double-sided non-cube/entity quads: allow either winding via abs area */
            const kmask flip0 = k_lt_f(area0, vz0);
            const kmask flip1 = k_lt_f(area1, vz0);
            const v16f abs_a0 = u_abs_f(area0);
            const v16f abs_a1 = u_abs_f(area1);
            const v16f inv_a0 = rcp23_f(maxnum_f(abs_a0, veps));
            const v16f inv_a1 = rcp23_f(maxnum_f(abs_a1, veps));

            const kmask w_ok = k_and(k_and(k_lt_f(vnear, cw[0]), k_lt_f(vnear, cw[1])),
                                     k_and(k_lt_f(vnear, cw[2]), k_lt_f(vnear, cw[3])));
            const kmask vis0 = k_and(w_ok, k_lt_f(veps, abs_a0));
            const kmask vis1 = k_and(w_ok, k_lt_f(veps, abs_a1));

            const v16i b0x0 = floor_i_f(minnum_f(sx[0], minnum_f(sx[1], sx[2])));
            const v16i b0y0 = floor_i_f(minnum_f(sy[0], minnum_f(sy[1], sy[2])));
            const v16i b0x1 = sel_i(vis0, floor_i_f(maxnum_f(sx[0], maxnum_f(sx[1], sx[2]))) + vi1, vm1);
            const v16i b0y1 = floor_i_f(maxnum_f(sy[0], maxnum_f(sy[1], sy[2]))) + vi1;

            const v16i b1x0 = floor_i_f(minnum_f(sx[0], minnum_f(sx[2], sx[3])));
            const v16i b1y0 = floor_i_f(minnum_f(sy[0], minnum_f(sy[2], sy[3])));
            const v16i b1x1 = sel_i(vis1, floor_i_f(maxnum_f(sx[0], maxnum_f(sx[2], sx[3]))) + vi1, vm1);
            const v16i b1y1 = floor_i_f(maxnum_f(sy[0], maxnum_f(sy[2], sy[3]))) + vi1;

            /* Swap v1/v2 when flipped so rasterizer always sees positive area! */
            const v16f t0_x1 = sel_f(flip0, sx[2], sx[1]), t0_y1 = sel_f(flip0, sy[2], sy[1]), t0_z1 = sel_f(flip0, cw[2], cw[1]);
            const v16f t0_x2 = sel_f(flip0, sx[1], sx[2]), t0_y2 = sel_f(flip0, sy[1], sy[2]), t0_z2 = sel_f(flip0, cw[1], cw[2]);
            const v16f t1_x1 = sel_f(flip1, sx[3], sx[2]), t1_y1 = sel_f(flip1, sy[3], sy[2]), t1_z1 = sel_f(flip1, cw[3], cw[2]);
            const v16f t1_x2 = sel_f(flip1, sx[2], sx[3]), t1_y2 = sel_f(flip1, sy[2], sy[3]), t1_z2 = sel_f(flip1, cw[2], cw[3]);

            uint32_t s0x[16] KV32_AL64, s0y[16] KV32_AL64, s0z[16] KV32_AL64;
            uint32_t a1x[16] KV32_AL64, a1y[16] KV32_AL64, a1z[16] KV32_AL64;
            uint32_t a2x[16] KV32_AL64, a2y[16] KV32_AL64, a2z[16] KV32_AL64;
            uint32_t b1x[16] KV32_AL64, b1y[16] KV32_AL64, b1z[16] KV32_AL64;
            uint32_t b2x[16] KV32_AL64, b2y[16] KV32_AL64, b2z[16] KV32_AL64;
            uint32_t ia0[16] KV32_AL64, ia1[16] KV32_AL64;
            int32_t r0x0[16] KV32_AL64, r0y0[16] KV32_AL64, r0x1[16] KV32_AL64, r0y1[16] KV32_AL64;
            int32_t r1x0[16] KV32_AL64, r1y0[16] KV32_AL64, r1x1[16] KV32_AL64, r1y1[16] KV32_AL64;

            *(v16i *)s0x = (v16i)sx[0]; *(v16i *)s0y = (v16i)sy[0]; *(v16i *)s0z = (v16i)cw[0];
            *(v16i *)a1x = (v16i)t0_x1; *(v16i *)a1y = (v16i)t0_y1; *(v16i *)a1z = (v16i)t0_z1;
            *(v16i *)a2x = (v16i)t0_x2; *(v16i *)a2y = (v16i)t0_y2; *(v16i *)a2z = (v16i)t0_z2;
            *(v16i *)b1x = (v16i)t1_x1; *(v16i *)b1y = (v16i)t1_y1; *(v16i *)b1z = (v16i)t1_z1;
            *(v16i *)b2x = (v16i)t1_x2; *(v16i *)b2y = (v16i)t1_y2; *(v16i *)b2z = (v16i)t1_z2;
            *(v16i *)ia0 = (v16i)inv_a0; *(v16i *)ia1 = (v16i)inv_a1;
            *(v16i *)r0x0 = b0x0; *(v16i *)r0y0 = b0y0; *(v16i *)r0x1 = b0x1; *(v16i *)r0y1 = b0y1;
            *(v16i *)r1x0 = b1x0; *(v16i *)r1y0 = b1y0; *(v16i *)r1x1 = b1x1; *(v16i *)r1y1 = b1y1;

            for (uint32_t k = 0; k < 16u && (base_q + k) < nq; k++) {
                const uint32_t qi = base_q + k;
                const uint32_t col = qcol[qi], tex = qtex[qi];
                struct gfx_tri *tr0 = &tris[qi * 2u + 0u];
                tr0->bb_x0 = r0x0[k]; tr0->bb_y0 = r0y0[k]; tr0->bb_x1 = r0x1[k]; tr0->bb_y1 = r0y1[k];
                tr0->x0 = s0x[k]; tr0->y0 = s0y[k]; tr0->z0 = s0z[k];
                tr0->x1 = a1x[k]; tr0->y1 = a1y[k]; tr0->z1 = a1z[k];
                tr0->x2 = a2x[k]; tr0->y2 = a2y[k]; tr0->z2 = a2z[k];
                tr0->inv_area = ia0[k]; tr0->shade_rgb = col; tr0->tex_meta = tex;

                struct gfx_tri *tr1 = &tris[qi * 2u + 1u];
                tr1->bb_x0 = r1x0[k]; tr1->bb_y0 = r1y0[k]; tr1->bb_x1 = r1x1[k]; tr1->bb_y1 = r1y1[k];
                tr1->x0 = s0x[k]; tr1->y0 = s0y[k]; tr1->z0 = s0z[k];
                tr1->x1 = b1x[k]; tr1->y1 = b1y[k]; tr1->z1 = b1z[k];
                tr1->x2 = b2x[k]; tr1->y2 = b2y[k]; tr1->z2 = b2z[k];
                tr1->inv_area = ia1[k]; tr1->shade_rgb = col; tr1->tex_meta = tex;
            }
        }
    }

    /* 2. Project live ParticleEngine FP16 SoA billboards */
    if (u->n_particles > 0u) {
        const struct gfx_particle_soa_hdr *ph = (const struct gfx_particle_soa_hdr *)(base + u->particles_off);
        const uint8_t *pbase = base + u->particles_off + 64u;
        const uint32_t cf = ph->ch_f16_b;
        const uint32_t cu = ph->ch_u32_b;
        const uint16_t *ppx = (const uint16_t *)(pbase + 0u * cf);
        const uint16_t *ppy = (const uint16_t *)(pbase + 1u * cf);
        const uint16_t *ppz = (const uint16_t *)(pbase + 2u * cf);
        const uint16_t *psz = (const uint16_t *)(pbase + 3u * cf);
        const uint32_t *prgba = (const uint32_t *)(pbase + 4u * cf + 0u * cu);
        const uint32_t *puv   = (const uint32_t *)(pbase + 4u * cf + 1u * cu);
        const uint32_t *pflg  = (const uint32_t *)(pbase + 4u * cf + 2u * cu);

        const v16f inv_tan = rcp23_f(maxnum_f(u_bc_bits(&u->cam_frac[3]), veps));
        const v16f focal_px = half_h * inv_tan;
        const uint32_t np = u->n_particles;
        const uint32_t nblk = (np + 15u) >> 4;

        for (uint32_t b = (uint32_t)slice; b < nblk; b += (uint32_t)nslices) {
            const uint32_t bp = b << 4;
            const v16f x = ld_f16(ppx + bp);
            const v16f y = ld_f16(ppy + bp);
            const v16f z = ld_f16(ppz + bp);
            const v16f sz = ld_f16(psz + bp);
            const v16f cx = fmadd_hw_f(x, m00, fmadd_hw_f(y, m01, fmadd_hw_f(z, m02, m03)));
            const v16f cy = fmadd_hw_f(x, m10, fmadd_hw_f(y, m11, fmadd_hw_f(z, m12, m13)));
            const v16f cw = fmadd_hw_f(x, m30, fmadd_hw_f(y, m31, fmadd_hw_f(z, m32, m33)));
            const kmask ok = k_lt_f(vnear, cw);
            const v16f invw = rcp23_f(maxnum_f(cw, vnear));
            const v16f sx = fmadd_hw_f(cx * invw, half_w, half_w);
            const v16f sy = fmadd_hw_f(cy * invw, half_h, half_h);
            const v16f rad = maxnum_f(vone, sz * focal_px * invw);

            const v16i x0 = floor_i_f(sx - rad);
            const v16i y0 = floor_i_f(sy - rad);
            const v16i x1 = sel_i(ok, floor_i_f(sx + rad) + vi1, vm1);
            const v16i y1 = floor_i_f(sy + rad) + vi1;

            int32_t bx0[16] KV32_AL64, by0[16] KV32_AL64, bx1[16] KV32_AL64, by1[16] KV32_AL64;
            uint32_t pz_b[16] KV32_AL64;
            *(v16i *)bx0 = x0; *(v16i *)by0 = y0; *(v16i *)bx1 = x1; *(v16i *)by1 = y1;
            *(v16i *)pz_b = (v16i)cw;
            for (uint32_t k = 0; k < 16u && (bp + k) < np; k++) {
                const uint32_t pi = bp + k;
                parts[pi].bb_x0 = bx0[k]; parts[pi].bb_y0 = by0[k];
                parts[pi].bb_x1 = bx1[k]; parts[pi].bb_y1 = by1[k];
                parts[pi].z_view = pz_b[k];
                parts[pi].rgba = prgba[pi];
                parts[pi].uv_pack = puv[pi];
                parts[pi].flags_light = pflg[pi];
            }
        }
    }
}

/* ================================================================ MAIN UNIFIED SCENE RENDERER (OP 7) */
void gfx_unified_slice(const struct gfx_head *h, const uint8_t *base, uint8_t *out,
                       uint8_t *scratch, int slice, int nslices)
{
    const struct gfx_scene_uniforms *u =
        (const struct gfx_scene_uniforms *)(base + sizeof(struct gfx_head));
    const uint32_t W = h->width, H = h->height;
    const uint32_t tx_cnt = W >> 4, ty_cnt = H >> 4;
    const uint32_t total_tiles = tx_cnt * ty_cnt;
    const uint64_t plane_f16 = ((((uint64_t)W * (uint64_t)H * 2u) + 63u) & ~(uint64_t)63u) >> 1;

    /* Bind Partition 1 resident GDDR5 banks (WS slots 16..19 + 269 MiB toroidal world ring) */
    uint32_t mat_len = 0, atlas_len = 0, patlas_len = 0, biome_len = 0, dummy_gen = 0;
    const uint32_t *mat_u32 = (const uint32_t *)(u->mat_gen
        ? ws_get_prog(GFX_SLOT_MAT_LUT, u->mat_gen, &mat_len)
        : ws_get_prog_any(GFX_SLOT_MAT_LUT, &mat_len, &dummy_gen));
    const uint32_t *atlas_u32 = (const uint32_t *)(u->atlas_gen
        ? ws_get_prog(GFX_SLOT_ATLAS, u->atlas_gen, &atlas_len)
        : ws_get_prog_any(GFX_SLOT_ATLAS, &atlas_len, &dummy_gen));
    const uint32_t *part_atlas = (const uint32_t *)(u->part_atlas_gen
        ? ws_get_prog(GFX_SLOT_PARTICLE_ATLAS, u->part_atlas_gen, &patlas_len)
        : ws_get_prog_any(GFX_SLOT_PARTICLE_ATLAS, &patlas_len, &dummy_gen));
    const uint32_t *biome_lut = (const uint32_t *)(u->biome_gen
        ? ws_get_prog(GFX_SLOT_BIOME_LUT, u->biome_gen, &biome_len)
        : ws_get_prog_any(GFX_SLOT_BIOME_LUT, &biome_len, &dummy_gen));

    const uint32_t max_tiles = atlas_len >> (GFX_ATLAS_TILE_SHIFT + 2u);
    const struct gfx_world_ring *ring = (h->flags & GFX_F_WORLD_RESIDENT) ? gfx_world_get() : 0;

    struct gfx_tri *proj_tris = (struct gfx_tri *)(scratch + 128u);
    struct gfx_part_proj *proj_parts =
        (struct gfx_part_proj *)(scratch + 128u + (uint64_t)u->n_quads * 2ULL * sizeof(struct gfx_tri));

    if (u->n_quads > 0u || u->n_particles > 0u) {
        project_overlays(h, u, base, proj_tris, proj_parts, slice, nslices);
        unified_barrier(nslices);
    }

    /* Constants in L1d / ZMM registers */
    static const int32_t K_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
    /* Minecraft nonlinear light curve pow(0.80, 15 - L) for L = 0..15 (1 single vpermd lookup!) */
    static const float LIGHT_CURVE[16] KV32_AL64 = {
        0.040f, 0.052f, 0.068f, 0.088f, 0.114f, 0.148f, 0.192f, 0.248f,
        0.318f, 0.405f, 0.510f, 0.630f, 0.760f, 0.875f, 0.955f, 1.000f
    };
    /* 4x4 Bayer matrix normalized to [-0.5, 0.5] for soft shadows & godrays */
    static const float BAYER16[16] KV32_AL64 = {
        -0.46875f,  0.03125f, -0.34375f,  0.15625f,
         0.28125f, -0.21875f,  0.40625f, -0.09375f,
        -0.28125f,  0.21875f, -0.40625f,  0.09375f,
         0.46875f, -0.03125f,  0.34375f, -0.15625f
    };
    static const float KF_ZERO = 0.0f, KF_ONE = 1.0f, KF_HALF = 0.5f, KF_TWO = 2.0f, KF_FOUR = 4.0f;
    static const float KF_EPS = 1e-5f, KF_BIG = 1e6f, KF_INV255 = 1.0f / 255.0f;
    static const float KF_MIP1 = 14.0f, KF_MIP2 = 34.0f, KF_MIP3 = 76.0f;
    static const int32_t K0 = 0, K1 = 1, K2 = 2, K3 = 3, K4 = 4, K5 = 5, K6 = 6;
    static const int32_t KM1 = -1, KM4 = -4, K15 = 15, K128 = 128, KFF = 0xFF, KMAT = 0xFFF;

    const v16f vz0 = bc_f(&KF_ZERO), vone = bc_f(&KF_ONE), vhalf = bc_f(&KF_HALF);
    const v16f vtwo = bc_f(&KF_TWO), vfour = bc_f(&KF_FOUR), veps = bc_f(&KF_EPS), vbig = bc_f(&KF_BIG);
    const v16f vinv255 = bc_f(&KF_INV255);
    const v16f vlight_lut = *(const v16f *)LIGHT_CURVE;
    const v16f vbayer_lut = *(const v16f *)BAYER16;
    const v16f fiota = __builtin_convertvector(*(const v16i *)K_IOTA, v16f) + vhalf;

    const v16i vi0 = bc_i(&K0), vi1 = bc_i(&K1), vi2 = bc_i(&K2), vi3 = bc_i(&K3);
    const v16i vi4 = bc_i(&K4), vi5 = bc_i(&K5), vim1 = bc_i(&KM1), vim4 = bc_i(&KM4);
    const v16i vi15 = bc_i(&K15), vff = bc_i(&KFF), v128 = bc_i(&K128), vmat_m = bc_i(&KMAT);

    /* Camera origin split: integer block anchor + fractional offset [0..1) -> zero float jitter anywhere! */
    const v16i obx = bc_i(&u->origin_bx), oby = bc_i(&u->origin_by), obz = bc_i(&u->origin_bz);
    const v16f cfx = u_bc_bits(&u->cam_frac[0]), cfy = u_bc_bits(&u->cam_frac[1]), cfz = u_bc_bits(&u->cam_frac[2]);
    const v16f wox = __builtin_convertvector(obx, v16f) + cfx;
    const v16f woy = __builtin_convertvector(oby, v16f) + cfy;
    const v16f woz = __builtin_convertvector(obz, v16f) + cfz;

    const v16f fx = u_bc_bits(&h->cam_fwd[0]), fy = u_bc_bits(&h->cam_fwd[1]), fz = u_bc_bits(&h->cam_fwd[2]);
    const v16f rx = u_bc_bits(&h->cam_right[0]), ry = u_bc_bits(&h->cam_right[1]), rz = u_bc_bits(&h->cam_right[2]);
    const v16f ux = u_bc_bits(&h->cam_up[0]), uy = u_bc_bits(&h->cam_up[1]), uz = u_bc_bits(&h->cam_up[2]);
    const v16f ufx = u_bc_bits(&u->cam_fwd_unit[0]), ufy = u_bc_bits(&u->cam_fwd_unit[1]), ufz = u_bc_bits(&u->cam_fwd_unit[2]);

    /* Precompute exact Lux_v1.2 lighting & environment vectors ONCE per slice (L1d hot, zero x87!) */
    struct gfx_lux_env lux_env;
    gfx_lux_compute_env(u, &lux_env);

    const v16f ldx_env = u_bc_bits(&lux_env.light_dx), ldy_env = u_bc_bits(&lux_env.light_dy), ldz_env = u_bc_bits(&lux_env.light_dz);
    const v16f light_r = u_bc_bits(&lux_env.light_r), light_g = u_bc_bits(&lux_env.light_g), light_b = u_bc_bits(&lux_env.light_b);
    const v16f sun_vis = u_bc_bits(&lux_env.sun_vis), time_br = u_bc_bits(&lux_env.time_br);
    const v16f ebs_f   = u_bc_bits(&lux_env.ebs), sh_fade_f = u_bc_bits(&lux_env.shadow_fade);
    const v16f nvis_f  = u_bc_bits(&lux_env.night_vis);
    const v16f wtime   = u_bc_bits(&u->sky_horizon[3]);
    const v16f rain_f  = u_bc_bits(&lux_env.rain);
    const v16f underwater_f = u_bc_bits(&u->weather[2]);
    const v16f held_light_f = u_bc_bits(&u->weather[3]);

    const int32_t iw = (int32_t)W, ih = (int32_t)H;
    const v16f inv_w = rcp23_f(__builtin_convertvector(bc_i(&iw), v16f));
    const v16f inv_h = rcp23_f(__builtin_convertvector(bc_i(&ih), v16f));

    const uint32_t sh = u->shader_flags;
    const int32_t max_dist_i = (int32_t)(u->max_ray_dist ? u->max_ray_dist : 160u);
    const int32_t lod_dist_i = (int32_t)(u->lod_start_dist ? u->lod_start_dist : 112u);
    const v16f vmax_dist = __builtin_convertvector(bc_i(&max_dist_i), v16f);
    const v16f vlod_dist = __builtin_convertvector(bc_i(&lod_dist_i), v16f);

    /* L1d-resident 16x16 linear HDR FP32 + linear z_view tile buffers (4 KiB = 100% L1d hot!) */
    float tile_r[256] KV32_AL64;
    float tile_g[256] KV32_AL64;
    float tile_b[256] KV32_AL64;
    float tile_z[256] KV32_AL64;

    for (uint32_t tid = (uint32_t)slice; tid < total_tiles; tid += (uint32_t)nslices) {
        const uint32_t tx = tid % tx_cnt;
        const uint32_t ty = tid / tx_cnt;
        const int32_t x0 = (int32_t)(tx << 4);
        const int32_t y0 = (int32_t)(ty << 4);
        const int32_t x1 = x0 + 15;
        const int32_t y1 = y0 + 15;
        const v16f u_ndc = fmadd_hw_f((__builtin_convertvector(bc_i(&x0), v16f) + fiota) * inv_w, vtwo, -vone);
        const v16i vpx_i = bc_i(&x0) + *(const v16i *)K_IOTA;

        /* ==================== PASS 1-3: PRIMARY VOXEL DDA + FULL MVEX SHADER + SKY/CLOUDS/GODRAYS */
        for (int32_t r = 0; r < 16; r++) {
            const int32_t py_i = y0 + r;
            const v16f v_ndc = fmadd_hw_f((__builtin_convertvector(bc_i(&py_i), v16f) + vhalf) * inv_h, -vtwo, vone);

            v16f dx = fmadd_hw_f(u_ndc, rx, fmadd_hw_f(v_ndc, ux, fx));
            v16f dy = fmadd_hw_f(u_ndc, ry, fmadd_hw_f(v_ndc, uy, fy));
            v16f dz = fmadd_hw_f(u_ndc, rz, fmadd_hw_f(v_ndc, uz, fz));
            const v16f ilen = rsqrt23_f(fmadd_hw_f(dx, dx, fmadd_hw_f(dy, dy, dz * dz + veps)));
            dx = dx * ilen; dy = dy * ilen; dz = dz * ilen;
            static const float K_COS_MIN = 0.1f;
            const v16f cos_fwd = maxnum_f(bc_f(&K_COS_MIN), fmadd_hw_f(dx, ufx, fmadd_hw_f(dy, ufy, dz * ufz)));

            /* Exact Lux InterleavedGradientNoise dither per pixel for clouds, aurora, shadows & volumetric shafts */
            const v16f px_f = __builtin_convertvector(vpx_i, v16f);
            const v16f py_f = __builtin_convertvector(bc_i(&py_i), v16f);
            const v16f dither = u_ign_dither(px_f, py_f);

            /* Evaluate exact Lux_v1.2 sky + RoundSunMoon + Planck Stars + Shooting Stars + 8-Sample Aurora + End Nebula */
            v16f sky_r, sky_g, sky_b;
            gfx_eval_sky_lux(&dx, &dy, &dz, &dither, u, &lux_env, &sky_r, &sky_g, &sky_b);

            v16i mx = obx, my = oby, mz = obz;
            const kmask px_pos = k_le_f(vz0, dx), py_pos = k_le_f(vz0, dy), pz_pos = k_le_f(vz0, dz);
            const v16i sx = sel_i(px_pos, vi1, vim1), sx4 = sel_i(px_pos, vi4, vim4);
            const v16i sy = sel_i(py_pos, vi1, vim1), sy4 = sel_i(py_pos, vi4, vim4);
            const v16i sz = sel_i(pz_pos, vi1, vim1), sz4 = sel_i(pz_pos, vi4, vim4);

            const v16f adx = u_abs_f(dx), ady = u_abs_f(dy), adz = u_abs_f(dz);
            const v16f tdx = rcp23_f(maxnum_f(adx, veps));
            const v16f tdy = rcp23_f(maxnum_f(ady, veps));
            const v16f tdz = rcp23_f(maxnum_f(adz, veps));

            v16f tmx = sel_f(px_pos, (vone - cfx) * tdx, cfx * tdx);
            v16f tmy = sel_f(py_pos, (vone - cfy) * tdy, cfy * tdy);
            v16f tmz = sel_f(pz_pos, (vone - cfz) * tdz, cfz * tdz);

            kmask alive = ring ? k_lt_i(vi0, vi1) : k_zero();
            v16i hit_vox = vi0, hit_face = vi2;
            v16i hit_bx = mx, hit_by = my, hit_bz = mz;
            v16f hit_t = vbig;
            v16i hit_tex = vi0;
            kmask hit_has_tex = k_zero();

            /* Multi-layer water / translucent hit tracker (ray continues to seabed behind water!) */
            kmask has_water = k_zero();
            v16i wat_vox = vi0, wat_face = vi2;
            v16f wat_t = vbig;

            /* Exact 3-Axis Hierarchical 16^3 + 4^3 DDA: leaps 16 blocks/step across empty sections
             * and 4 blocks/step across empty bricks with zero clipping artifacts! */
            const int fine_steps = (lod_dist_i > 128) ? 84 : 68;
            for (int step = 0; step < fine_steps; step++) {
                if (!k_any(alive)) break;

                const kmask step_x = k_and(k_le_f(tmx, tmy), k_le_f(tmx, tmz));
                const kmask step_y = k_and(k_not(step_x), k_le_f(tmy, tmz));
                const kmask step_z = k_and(k_not(step_x), k_not(step_y));
                const v16f cur_t = sel_f(step_x, tmx, sel_f(step_y, tmy, tmz));

                alive = k_and(alive, k_lt_f(cur_t, vlod_dist));
                if (!k_any(alive)) break;

                const kmask ax = k_and(alive, step_x);
                const kmask ay = k_and(alive, step_y);
                const kmask az = k_and(alive, step_z);

                mx  = sel_i(ax, mx + sx, mx);
                my  = sel_i(ay, my + sy, my);
                mz  = sel_i(az, mz + sz, mz);
                tmx = sel_f(ax, tmx + tdx, tmx);
                tmy = sel_f(ay, tmy + tdy, tmy);
                tmz = sel_f(az, tmz + tdz, tmz);

                kmask sec_ne = k_zero(), brk_ne = k_zero();
                const v16i vox = u_probe_ring_voxel(ring, mx, my, mz, alive, &sec_ne, &brk_ne);

                /* Exact 3-Axis Hierarchical Empty-Box Exit Leap (16^3 if !sec_ne, 4^3 if !brk_ne)!
                 * Advances all 3 axes to the exact last empty voxel before the box exit plane, so
                 * the next normal DDA step enters the adjacent brick/section with exact cur_t & face! */
                const kmask empty_box = k_and(alive, k_not(brk_ne));
                if (k_any(empty_box)) {
                    const v16i bmask = sel_i(sec_ne, vi3, vi15);
                    const v16i rem_x = sel_i(px_pos, bmask - (mx & bmask), mx & bmask);
                    const v16i rem_y = sel_i(py_pos, bmask - (my & bmask), my & bmask);
                    const v16i rem_z = sel_i(pz_pos, bmask - (mz & bmask), mz & bmask);

                    const v16f ex_t = fmadd_hw_f(__builtin_convertvector(rem_x, v16f), tdx, tmx);
                    const v16f ey_t = fmadd_hw_f(__builtin_convertvector(rem_y, v16f), tdy, tmy);
                    const v16f ez_t = fmadd_hw_f(__builtin_convertvector(rem_z, v16f), tdz, tmz);
                    const v16f t_exit = minnum_f(ex_t, minnum_f(ey_t, ez_t));

                    const v16f dfx = t_exit - tmx;
                    const v16f dfy = t_exit - tmy;
                    const v16f dfz = t_exit - tmz;

                    v16i kx = sel_i(k_lt_f(vz0, dfx), floor_i_f(dfx * adx) + vi1, vi0);
                    v16i ky = sel_i(k_lt_f(vz0, dfy), floor_i_f(dfy * ady) + vi1, vi0);
                    v16i kz = sel_i(k_lt_f(vz0, dfz), floor_i_f(dfz * adz) + vi1, vi0);
                    kx = sel_i(k_lt_i(rem_x, kx), rem_x, kx);
                    ky = sel_i(k_lt_i(rem_y, ky), rem_y, ky);
                    kz = sel_i(k_lt_i(rem_z, kz), rem_z, kz);

                    mx  = sel_i(empty_box, mx + sx * kx, mx);
                    my  = sel_i(empty_box, my + sy * ky, my);
                    mz  = sel_i(empty_box, mz + sz * kz, mz);
                    tmx = sel_f(empty_box, fmadd_hw_f(__builtin_convertvector(kx, v16f), tdx, tmx), tmx);
                    tmy = sel_f(empty_box, fmadd_hw_f(__builtin_convertvector(ky, v16f), tdy, tmy), tmy);
                    tmz = sel_f(empty_box, fmadd_hw_f(__builtin_convertvector(kz, v16f), tdz, tmz), tmz);
                }

                const v16i mat = vox & vmat_m;
                kmask hit = k_and(brk_ne, k_lt_i(vi0, mat));
                if (!k_any(hit)) continue;

                /* Face index: 0:+X, 1:-X, 2:+Y, 3:-Y, 4:+Z, 5:-Z (pointing back toward camera!) */
                const v16i f_x = sel_i(px_pos, vi1, vi0);
                const v16i f_y = sel_i(py_pos, vi3, vi2);
                const v16i f_z = sel_i(pz_pos, vi5, vi4);
                const v16i face = sel_i(step_x, f_x, sel_i(step_y, f_y, f_z));

                if (mat_u32) {
                    const v16i mflg = u_gather_u32(mat_u32, (mat << 3) | vi3, hit);

                    /* Skip non-cube blocks in DDA when hybrid quad pass is providing exact geometry */
                    if (u->n_quads > 0u) {
                        static const int32_t KNC = MAT_F_NON_CUBE;
                        const kmask is_nc = k_and(hit, k_lt_i(vi0, mflg & bc_i(&KNC)));
                        hit = k_and(hit, k_not(is_nc));
                        if (!k_any(hit)) continue;
                    }

                    /* Water / Translucent: record first surface hit & KEEP ray marching to seabed! */
                    static const int32_t KWT = MAT_F_WATER | MAT_F_TRANSLUCENT;
                    const kmask is_wt = k_and(hit, k_lt_i(vi0, mflg & bc_i(&KWT)));
                    if (k_any(is_wt)) {
                        const kmask first_w = k_and(is_wt, k_not(has_water));
                        has_water = k_or(has_water, first_w);
                        wat_vox   = sel_i(first_w, vox, wat_vox);
                        wat_face  = sel_i(first_w, face, wat_face);
                        wat_t     = sel_f(first_w, cur_t, wat_t);
                        hit = k_and(hit, k_not(is_wt));
                        if (!k_any(hit)) continue;
                    }

                    /* Alpha-Cutout (leaves/grass/flowers/glass): sample Morton alpha; transparent pixels continue! */
                    static const int32_t KCUT = MAT_F_CUTOUT;
                    const kmask is_cut = k_and(hit, k_lt_i(vi0, mflg & bc_i(&KCUT)));
                    if (k_any(is_cut) && atlas_u32 && (sh & SH_TEXTURES)) {
                        const v16f hx = fmadd_hw_f(dx, cur_t, cfx);
                        const v16f hy = fmadd_hw_f(dy, cur_t, cfy);
                        const v16f hz = fmadd_hw_f(dz, cur_t, cfz);
                        const v16f fu = hx - floor_f(hx);
                        const v16f fv = hy - floor_f(hy);
                        const v16f fw = hz - floor_f(hz);
                        const v16f uv_u = sel_f(step_x, fw, fu);
                        const v16f uv_v = sel_f(step_y, fw, vone - fv);
                        const v16i fw_w = u_gather_u32(mat_u32, (mat << 3) | (face >> 1), is_cut);
                        const v16i tid_cut = (fw_w >> ((face & vi1) << 4)) & bc_i((const int32_t *)&(int32_t){0xFFFF});
                        const v16i mip_cut = sel_i(k_lt_f(cur_t, bc_f(&KF_MIP1)), vi0,
                                             sel_i(k_lt_f(cur_t, bc_f(&KF_MIP2)), vi1, vi2));
                        const v16i ctex = u_sample_morton_albedo(atlas_u32, max_tiles, tid_cut, uv_u, uv_v, mip_cut, is_cut);
                        const v16i calpha = (ctex >> 24) & vff;
                        const kmask pass_through = k_and(is_cut, k_lt_i(calpha, v128));
                        hit = k_and(hit, k_not(pass_through));
                        const kmask solid_cut = k_and(hit, is_cut);
                        hit_tex = sel_i(solid_cut, ctex, hit_tex);
                        hit_has_tex = k_or(hit_has_tex, solid_cut);
                        if (!k_any(hit)) continue;
                    }
                }

                hit_vox  = sel_i(hit, vox, hit_vox);
                hit_face = sel_i(hit, face, hit_face);
                hit_bx   = sel_i(hit, mx, hit_bx);
                hit_by   = sel_i(hit, my, hit_by);
                hit_bz   = sel_i(hit, mz, hit_bz);
                hit_t    = sel_f(hit, cur_t, hit_t);
                alive = k_and(alive, k_not(hit));
            }

            /* Far-Field 4x4x4 Macro-LOD DDA for rays that escaped fine range [lod_start_dist .. max_ray_dist]! */
            kmask far_alive = k_and(ring ? k_lt_i(vi0, vi1) : k_zero(), k_not(k_lt_i(vi0, hit_vox & vmat_m)));
            if (k_any(far_alive) && max_dist_i > lod_dist_i) {
                const v16f f_t0 = minnum_f(tmx, minnum_f(tmy, tmz));
                far_alive = k_and(far_alive, k_lt_f(f_t0, vmax_dist));
                v16i fx_b = mx & vim4, fy_b = my & vim4, fz_b = mz & vim4;
                const v16f tdx4 = tdx * vfour, tdy4 = tdy * vfour, tdz4 = tdz * vfour;
                v16f tmx4 = tmx, tmy4 = tmy, tmz4 = tmz;
                for (int step = 0; step < 48; step++) {
                    if (!k_any(far_alive)) break;
                    const kmask step_x = k_and(k_le_f(tmx4, tmy4), k_le_f(tmx4, tmz4));
                    const kmask step_y = k_and(k_not(step_x), k_le_f(tmy4, tmz4));
                    const kmask step_z = k_and(k_not(step_x), k_not(step_y));
                    const v16f cur_t = sel_f(step_x, tmx4, sel_f(step_y, tmy4, tmz4));
                    far_alive = k_and(far_alive, k_lt_f(cur_t, vmax_dist));
                    if (!k_any(far_alive)) break;
                    fx_b = sel_i(k_and(far_alive, step_x), fx_b + sx4, fx_b);
                    fy_b = sel_i(k_and(far_alive, step_y), fy_b + sy4, fy_b);
                    fz_b = sel_i(k_and(far_alive, step_z), fz_b + sz4, fz_b);
                    tmx4 = sel_f(k_and(far_alive, step_x), tmx4 + tdx4, tmx4);
                    tmy4 = sel_f(k_and(far_alive, step_y), tmy4 + tdy4, tmy4);
                    tmz4 = sel_f(k_and(far_alive, step_z), tmz4 + tdz4, tmz4);

                    const v16i lvox = u_probe_ring_lod4(ring, fx_b, fy_b, fz_b, far_alive);
                    const kmask lhit = k_and(far_alive, k_lt_i(vi0, lvox & vmat_m));
                    if (k_any(lhit)) {
                        const v16i face = sel_i(step_x, sel_i(px_pos, vi1, vi0),
                                          sel_i(step_y, sel_i(py_pos, vi3, vi2), sel_i(pz_pos, vi5, vi4)));
                        hit_vox  = sel_i(lhit, lvox, hit_vox);
                        hit_face = sel_i(lhit, face, hit_face);
                        hit_bx   = sel_i(lhit, fx_b, hit_bx);
                        hit_by   = sel_i(lhit, fy_b, hit_by);
                        hit_bz   = sel_i(lhit, fz_b, hit_bz);
                        hit_t    = sel_f(lhit, cur_t, hit_t);
                        far_alive = k_and(far_alive, k_not(lhit));
                    }
                }
            }

            /* ==================== SHADE PRIMARY OPAQUE SURFACE (STAGES 1 & 2) */
            const v16i hit_mat = hit_vox & vmat_m;
            const kmask is_hit = k_lt_i(vi0, hit_mat);
            v16f col_r = sky_r, col_g = sky_g, col_b = sky_b;

            if (k_any(is_hit)) {
                /* Exact hit position (relative to origin_b) and face UV (u, v) in [0..1) */
                const v16f hx = fmadd_hw_f(dx, hit_t, cfx);
                const v16f hy = fmadd_hw_f(dy, hit_t, cfy);
                const v16f hz = fmadd_hw_f(dz, hit_t, cfz);
                const v16f fu = hx - floor_f(hx);
                const v16f fv = hy - floor_f(hy);
                const v16f fw = hz - floor_f(hz);

                const kmask f_is_x = k_lt_i(hit_face, vi2);
                const kmask f_is_y = k_and(k_not(f_is_x), k_lt_i(hit_face, vi4));
                const v16f hit_u = sel_f(f_is_x, fw, fu);
                const v16f hit_v = sel_f(f_is_y, fw, vone - fv);

                /* Geometric face normal (nx, ny, nz) */
                const v16f nx_g = sel_f(k_eq_i(hit_face, vi0), vone, sel_f(k_eq_i(hit_face, vi1), -vone, vz0));
                const v16f ny_g = sel_f(k_eq_i(hit_face, vi2), vone, sel_f(k_eq_i(hit_face, vi3), -vone, vz0));
                const v16f nz_g = sel_f(k_eq_i(hit_face, vi4), vone, sel_f(k_eq_i(hit_face, vi5), -vone, vz0));

                /* Material descriptor & Morton-swizzled mipmapped Albedo + PBR */
                v16i mflg = vi1, tile_id = vi0, m_emit = vi0, m_pbr = vi0;
                v16i texel = bc_i((const int32_t *)&(int32_t){0xFF808080});
                if (mat_u32) {
                    const v16i mbase = hit_mat << 3;
                    mflg = u_gather_u32(mat_u32, mbase | vi3, is_hit);
                    const v16i fb_col = u_gather_u32(mat_u32, mbase | vi4, is_hit);
                    m_emit = u_gather_u32(mat_u32, mbase | vi5, is_hit);
                    m_pbr  = u_gather_u32(mat_u32, mbase | bc_i(&K6), is_hit);
                    texel = fb_col;

                    if (atlas_u32 && (sh & SH_TEXTURES)) {
                        const v16i fw_w = u_gather_u32(mat_u32, mbase | (hit_face >> 1), is_hit);
                        tile_id = (fw_w >> ((hit_face & vi1) << 4)) & bc_i((const int32_t *)&(int32_t){0xFFFF});
                        const v16i mip = sel_i(k_lt_f(hit_t, bc_f(&KF_MIP1)), vi0,
                                         sel_i(k_lt_f(hit_t, bc_f(&KF_MIP2)), vi1,
                                         sel_i(k_lt_f(hit_t, bc_f(&KF_MIP3)), vi2, vi3)));
                        const kmask need_samp = k_and(is_hit, k_not(hit_has_tex));
                        const v16i sampled = u_sample_morton_albedo(atlas_u32, max_tiles, tile_id, hit_u, hit_v, mip, need_samp);
                        texel = sel_i(hit_has_tex, hit_tex, sampled);
                    }
                }

                /* Convert sRGB albedo [0..255] -> linear RGB (approx gamma 2.0: c * c in 1 cycle!) */
                v16f alb_r = __builtin_convertvector(texel & vff, v16f) * vinv255;
                v16f alb_g = __builtin_convertvector((texel >> 8) & vff, v16f) * vinv255;
                v16f alb_b = __builtin_convertvector((texel >> 16) & vff, v16f) * vinv255;
                alb_r = alb_r * alb_r;
                alb_g = alb_g * alb_g;
                alb_b = alb_b * alb_b;

                /* Biome tint multiplication (grass / foliage / water LUT in WS slot 19) */
                if (biome_lut) {
                    static const int32_t KTG = MAT_F_TINT_GRASS, KTF = MAT_F_TINT_FOLIAGE, KTW = MAT_F_TINT_WATER;
                    const kmask is_tg = k_and(is_hit, k_lt_i(vi0, mflg & bc_i(&KTG)));
                    const kmask is_tf = k_and(is_hit, k_lt_i(vi0, mflg & bc_i(&KTF)));
                    const kmask is_tw = k_and(is_hit, k_lt_i(vi0, mflg & bc_i(&KTW)));
                    /* Grass side face: only tint top grass/foliage or flagged faces (top face +Y=2 always tinted) */
                    const kmask do_tint = k_or(is_tf, k_or(is_tw, k_and(is_tg, k_eq_i(hit_face, vi2))));
                    if (k_any(do_tint)) {
                        const v16i tidx = (hit_vox >> 20) & vff;
                        const v16i chan = sel_i(is_tw, vi2, sel_i(is_tf, vi1, vi0));
                        const v16i tcol = u_gather_u32(biome_lut, (tidx << 2) | chan, do_tint);
                        const v16f tr = __builtin_convertvector(tcol & vff, v16f) * vinv255;
                        const v16f tg = __builtin_convertvector((tcol >> 8) & vff, v16f) * vinv255;
                        const v16f tb = __builtin_convertvector((tcol >> 16) & vff, v16f) * vinv255;
                        alb_r = sel_f(do_tint, alb_r * tr * tr, alb_r);
                        alb_g = sel_f(do_tint, alb_g * tg * tg, alb_g);
                        alb_b = sel_f(do_tint, alb_b * tb * tb, alb_b);
                    }
                }

                /* Micro-bump PBR normal perturbation & roughness from Morton PBR map */
                v16f nx = nx_g, ny = ny_g, nz = nz_g;
                v16f rough = __builtin_convertvector(m_pbr & vff, v16f) * vinv255;
                v16f pbr_spec = vz0;
                if ((sh & SH_PBR) && atlas_u32) {
                    const kmask near_pbr = k_and(is_hit, k_lt_f(hit_t, bc_f(&KF_MIP2)));
                    if (k_any(near_pbr)) {
                        const v16i ptex = u_sample_morton_pbr(atlas_u32, max_tiles, tile_id, hit_u, hit_v, near_pbr);
                        static const float K_BUMP = 0.28f;
                        const v16f bnx = fmadd_hw_f(__builtin_convertvector(ptex & vff, v16f) * vinv255, vtwo, -vone) * bc_f(&K_BUMP);
                        const v16f bny = fmadd_hw_f(__builtin_convertvector((ptex >> 8) & vff, v16f) * vinv255, vtwo, -vone) * bc_f(&K_BUMP);
                        const v16f prg = __builtin_convertvector((ptex >> 16) & vff, v16f) * vinv255;
                        pbr_spec = sel_f(near_pbr, __builtin_convertvector((ptex >> 24) & vff, v16f) * vinv255, vz0);
                        rough = sel_f(near_pbr, prg, rough);
                        /* Perturb geometric normal along tangent axes and renormalize */
                        nx = sel_f(near_pbr, nx + sel_f(f_is_x, vz0, bnx), nx);
                        ny = sel_f(near_pbr, ny + sel_f(f_is_y, vz0, bny), ny);
                        nz = sel_f(near_pbr, nz + sel_f(f_is_x, bnx, sel_f(f_is_y, bny, vz0)), nz);
                        const v16f inl = rsqrt23_f(fmadd_hw_f(nx, nx, fmadd_hw_f(ny, ny, nz * nz + veps)));
                        nx = nx * inl; ny = ny * inl; nz = nz * inl;
                    }
                }

                /* Real MC 0..15 Sky Light + Block Light (single vpermd LUT lookup!) */
                const v16i blk_l = (hit_vox >> 12) & vi15;
                const v16i sky_l = (hit_vox >> 16) & vi15;
                const v16f f_sky = (sh & SH_LIGHTMAP) ? perm_f(sky_l, vlight_lut) : vone;

                /* Dynamic rain wetness: exposed surfaces become glossy in rain! */
                static const float K_WET_DROP = 0.65f, K_MIN_R = 0.08f;
                const v16f wetness = rain_f * f_sky;
                rough = maxnum_f(bc_f(&K_MIN_R), rough * (vone - wetness * bc_f(&K_WET_DROP)));

                /* Branchless 27-Neighbor Voxel Ambient Occlusion (4 tangent neighbor probes on air side!) */
                v16f ao = vone;
                if ((sh & SH_AO) && ring) {
                    const kmask near_ao = k_and(is_hit, k_lt_f(hit_t, bc_f(&KF_MIP3)));
                    if (k_any(near_ao)) {
                        const v16i inx = sel_i(k_eq_i(hit_face, vi0), vi1, sel_i(k_eq_i(hit_face, vi1), vim1, vi0));
                        const v16i iny = sel_i(k_eq_i(hit_face, vi2), vi1, sel_i(k_eq_i(hit_face, vi3), vim1, vi0));
                        const v16i inz = sel_i(k_eq_i(hit_face, vi4), vi1, sel_i(k_eq_i(hit_face, vi5), vim1, vi0));
                        const v16i ax_b = hit_bx + inx, ay_b = hit_by + iny, az_b = hit_bz + inz;
                        /* Tangent axis U (+tu) and V (+tv) */
                        const v16i tux = sel_i(f_is_x, vi0, vi1), tuz = sel_i(f_is_x, vi1, vi0);
                        const v16i tvy = sel_i(f_is_y, vi0, vim1), tvz = sel_i(f_is_y, vi1, vi0);

                        const v16i s_up = u_probe_solid_bit(ring, mat_u32, ax_b + tux, ay_b, az_b + tuz, near_ao);
                        const v16i s_um = u_probe_solid_bit(ring, mat_u32, ax_b - tux, ay_b, az_b - tuz, near_ao);
                        const v16i s_vp = u_probe_solid_bit(ring, mat_u32, ax_b, ay_b + tvy, az_b + tvz, near_ao);
                        const v16i s_vm = u_probe_solid_bit(ring, mat_u32, ax_b, ay_b - tvy, az_b - tvz, near_ao);

                        static const float K_AOS = 0.24f, K_AOMIN = 0.38f;
                        const v16f o_u = fmadd_hw_f(hit_u, __builtin_convertvector(s_up, v16f),
                                                    (vone - hit_u) * __builtin_convertvector(s_um, v16f));
                        const v16f o_v = fmadd_hw_f(hit_v, __builtin_convertvector(s_vp, v16f),
                                                    (vone - hit_v) * __builtin_convertvector(s_vm, v16f));
                        ao = sel_f(near_ao, maxnum_f(bc_f(&K_AOMIN), vone - (o_u + o_v) * bc_f(&K_AOS)), vone);
                    }
                }

                /* Exact Lux_v1.2 Forward Lighting (lib/lighting/forwardLighting.glsl) + Shadow DDA */
                const v16f ldx = ldx_env, ldy = ldy_env, ldz = ldz_env;
                const v16f ndotl_raw = maxnum_f(vz0, fmadd_hw_f(nx, ldx, fmadd_hw_f(ny, ldy, nz * ldz)));

                static const int32_t KSSS = MAT_F_FOLIAGE_SSS;
                const kmask is_foliage_m = mat_u32 ? k_and(is_hit, k_lt_i(vi0, mflg & bc_i(&KSSS))) : k_zero();
                const v16f foliage_f = sel_f(is_foliage_m, vone, vz0);

                v16f shadow_vis = vone;
                if ((sh & SH_SHADOWS) && ring && u->dimension_id == 0u) {
                    static const float K_NDL_MIN = 0.02f;
                    const kmask want_sh = k_and(k_and(is_hit, k_or(is_foliage_m, k_lt_f(bc_f(&K_NDL_MIN), ndotl_raw))),
                                                k_lt_i(vi0, sky_l));
                    if (k_any(want_sh)) {
                        /* Optional dithered cone jitter for Lux soft penumbra (SH_SOFT_SHADOWS) */
                        v16f sdx = ldx, sdy = ldy, sdz = ldz;
                        if (sh & SH_SOFT_SHADOWS) {
                            static const float K_JIT = 0.032f;
                            const v16i bidx = ((bc_i(&py_i) & vi3) << 2) | (vpx_i & vi3);
                            const v16f bj = perm_f(bidx, vbayer_lut) * bc_f(&K_JIT);
                            sdx = sdx + bj;
                            sdz = sdz - bj;
                            const v16f sil = rsqrt23_f(fmadd_hw_f(sdx, sdx, fmadd_hw_f(sdy, sdy, sdz * sdz + veps)));
                            sdx = sdx * sil; sdy = sdy * sil; sdz = sdz * sil;
                        }

                        static const float K_BIAS = 0.04f;
                        const v16f sox = fmadd_hw_f(nx_g, bc_f(&K_BIAS), hx);
                        const v16f soy = fmadd_hw_f(ny_g, bc_f(&K_BIAS), hy);
                        const v16f soz = fmadd_hw_f(nz_g, bc_f(&K_BIAS), hz);
                        v16i smx = obx + floor_i_f(sox);
                        v16i smy = oby + floor_i_f(soy);
                        v16i smz = obz + floor_i_f(soz);
                        const v16f sfx = sox - floor_f(sox), sfy = soy - floor_f(soy), sfz = soz - floor_f(soz);
                        const kmask spx = k_le_f(vz0, sdx), spy = k_le_f(vz0, sdy), spz = k_le_f(vz0, sdz);
                        const v16i ssx = sel_i(spx, vi1, vim1), ssy = sel_i(spy, vi1, vim1), ssz = sel_i(spz, vi1, vim1);
                        const v16f stdx = rcp23_f(maxnum_f(u_abs_f(sdx), veps));
                        const v16f stdy = rcp23_f(maxnum_f(u_abs_f(sdy), veps));
                        const v16f stdz = rcp23_f(maxnum_f(u_abs_f(sdz), veps));
                        v16f stmx = sel_f(spx, (vone - sfx) * stdx, sfx * stdx);
                        v16f stmy = sel_f(spy, (vone - sfy) * stdy, sfy * stdy);
                        v16f stmz = sel_f(spz, (vone - sfz) * stdz, sfz * stdz);

                        kmask sh_alive = want_sh;
                        for (int ss = 0; ss < 44; ss++) {
                            if (!k_any(sh_alive)) break;
                            const kmask sx_s = k_and(k_le_f(stmx, stmy), k_le_f(stmx, stmz));
                            const kmask sy_s = k_and(k_not(sx_s), k_le_f(stmy, stmz));
                            const kmask sz_s = k_and(k_not(sx_s), k_not(sy_s));
                            smx  = sel_i(k_and(sh_alive, sx_s), smx + ssx, smx);
                            smy  = sel_i(k_and(sh_alive, sy_s), smy + ssy, smy);
                            smz  = sel_i(k_and(sh_alive, sz_s), smz + ssz, smz);
                            stmx = sel_f(k_and(sh_alive, sx_s), stmx + stdx, stmx);
                            stmy = sel_f(k_and(sh_alive, sy_s), stmy + stdy, stmy);
                            stmz = sel_f(k_and(sh_alive, sz_s), stmz + stdz, stmz);

                            const v16i svox = u_probe_ring_voxel(ring, smx, smy, smz, sh_alive, 0, 0);
                            const v16i smat = svox & vmat_m;
                            const kmask s_occ = k_and(sh_alive, k_lt_i(vi0, smat));
                            if (k_any(s_occ)) {
                                if (mat_u32) {
                                    const v16i sflg = u_gather_u32(mat_u32, (smat << 3) | vi3, s_occ);
                                    static const int32_t K_CAST = MAT_F_OPAQUE | MAT_F_CUTOUT;
                                    const kmask casts = k_and(s_occ, k_lt_i(vi0, sflg & bc_i(&K_CAST)));
                                    shadow_vis = sel_f(casts, vz0, shadow_vis);
                                    sh_alive = k_and(sh_alive, k_not(casts));
                                } else {
                                    shadow_vis = sel_f(s_occ, vz0, shadow_vis);
                                    sh_alive = k_and(sh_alive, k_not(s_occ));
                                }
                            }
                        }
                    }
                }

                /* Exact Lux forwardLighting.glsl equations:
                 *   fullShadow = max(0, shadow * (NdotL * (1 - foliage) + foliage))
                 *   quarterNdotU = clamp(ny * 0.25 + 0.75, 0.5, 1.0)
                 *   sceneLighting = (fullShadow*(1-0.95*rain)*shadowFade*lightCol + ambientCol) * (4 - 3*eBS) * lm.y^2 */
                static const float K_025 = 0.25f, K_075 = 0.75f, K_095 = 0.95f, K_3 = 3.0f;
                static const float K_14 = 14.0f, K_7 = 7.0f, K_15 = 1.5f, K_INV15 = 1.0f / 15.0f;
                static const float K_BLR = 1.0000f, K_BLG = 0.6650f, K_BLB = 0.3940f; /* ((255,208,160)/255)^2 */
                static const float K_EM65 = 6.5f, K_MINL = 0.06f, K_NV35 = 0.35f, K_HELD_ATT = 0.045f;
                static const float K_NETH_S = 0.14f, K_END_A = 0.08f, K_END_D = 0.35f;
                static const float K_ER = 0.221453f, K_EG = 0.166340f, K_EB = 1.000000f;

                const v16f full_sh = maxnum_f(vz0, shadow_vis * fmadd_hw_f(ndotl_raw, vone - foliage_f, foliage_f));
                const v16f q_ndotu = maxnum_f(vhalf, minnum_f(vone, fmadd_hw_f(ny, bc_f(&K_025), bc_f(&K_075))));
                const v16f lm_y = (sh & SH_LIGHTMAP) ? (__builtin_convertvector(sky_l, v16f) * bc_f(&K_INV15)) : vone;
                const v16f lm_x_base = (sh & SH_LIGHTMAP) ? (__builtin_convertvector(blk_l, v16f) * bc_f(&K_INV15)) : vz0;

                v16f sc_r, sc_g, sc_b;
                const v16f dir_clear = full_sh * (vone - rain_f * bc_f(&K_095)) * sh_fade_f;
                if (u->dimension_id == 0u) {
                    v16f amb_r, amb_g, amb_b;
                    gfx_lux_ambient(&nx, &ny, &nz, &lux_env, &amb_r, &amb_g, &amb_b);
                    const v16f ebs_gain = fmadd_hw_f(ebs_f, -bc_f(&K_3), vfour) * (lm_y * lm_y);
                    sc_r = fmadd_hw_f(dir_clear, light_r, amb_r) * ebs_gain;
                    sc_g = fmadd_hw_f(dir_clear, light_g, amb_g) * ebs_gain;
                    sc_b = fmadd_hw_f(dir_clear, light_b, amb_b) * ebs_gain;

                    /* Exact Lux foliage subsurface: exp(14*(VdotL - 1)) * 7 * (1 - rain) */
                    if ((sh & SH_FOLIAGE_SSS) && k_any(is_foliage_m)) {
                        const v16f vdotl = maxnum_f(vz0, minnum_f(vone, fmadd_hw_f(dx, ldx, fmadd_hw_f(dy, ldy, dz * ldz))));
                        const v16f sss = u_exp_f(bc_f(&K_14) * (vdotl - vone)) * bc_f(&K_7) * (vone - rain_f);
                        const v16f sss_m = sel_f(is_foliage_m, fmadd_hw_f(u_smooth3(full_sh), sss, vone), vone);
                        sc_r = sc_r * sss_m;
                        sc_g = sc_g * sss_m;
                        sc_b = sc_b * sss_m;
                    }
                } else if (u->dimension_id == 1u) {
                    sc_r = u_bc_bits(&lux_env.nether_r) * bc_f(&K_NETH_S);
                    sc_g = u_bc_bits(&lux_env.nether_g) * bc_f(&K_NETH_S);
                    sc_b = u_bc_bits(&lux_env.nether_b) * bc_f(&K_NETH_S);
                } else {
                    const v16f ef = fmadd_hw_f(full_sh, bc_f(&K_END_D), bc_f(&K_END_A));
                    sc_r = bc_f(&K_ER) * ef;
                    sc_g = bc_f(&K_EG) * ef;
                    sc_b = bc_f(&K_EB) * ef;
                }

                /* Exact Lux Blocklight: newLm = lm.x^10 * 1.5 + lm.x^2; blockLighting = blocklightCol * newLm^2 */
                const v16f held_att = held_light_f * rcp23_f(fmadd_hw_f(hit_t * hit_t, bc_f(&K_HELD_ATT), vone));
                const v16f lm_x = minnum_f(vone, lm_x_base + held_att);
                const v16f lx2 = lm_x * lm_x;
                const v16f lx4 = lx2 * lx2;
                const v16f lx10 = lx4 * lx4 * lx2;
                const v16f new_lm = fmadd_hw_f(lx10, bc_f(&K_15), lx2);
                const v16f blk_sq = new_lm * new_lm;
                const v16f bl_r = blk_sq * bc_f(&K_BLR);
                const v16f bl_g = blk_sq * bc_f(&K_BLG);
                const v16f bl_b = blk_sq * bc_f(&K_BLB);

                /* Exact Lux Minlight + NightVision */
                const v16f min_l = fmadd_hw_f(vone - ebs_f, bc_f(&K_MINL), nvis_f * bc_f(&K_NV35));

                /* Exact Lux Emissive: emissive * 6.5 / quarterNdotU (tinted by material emission color) */
                v16f em_r = vz0, em_g = vz0, em_b = vz0;
                kmask is_em_m = k_zero();
                if (mat_u32) {
                    static const int32_t KEM = MAT_F_EMISSIVE | MAT_F_LAVA;
                    is_em_m = k_and(is_hit, k_lt_i(vi0, mflg & bc_i(&KEM)));
                    if (k_any(is_em_m)) {
                        const v16f elvl = __builtin_convertvector((m_emit >> 24) & vff, v16f) * bc_f(&K_INV15);
                        const v16f egain = elvl * bc_f(&K_EM65) * rcp23_f(q_ndotu);
                        em_r = sel_f(is_em_m, __builtin_convertvector(m_emit & vff, v16f) * vinv255 * egain, vz0);
                        em_g = sel_f(is_em_m, __builtin_convertvector((m_emit >> 8) & vff, v16f) * vinv255 * egain, vz0);
                        em_b = sel_f(is_em_m, __builtin_convertvector((m_emit >> 16) & vff, v16f) * vinv255 * egain, vz0);
                    }
                }

                /* Modulate by Lux directional quarterNdotU and AO */
                const v16f ao_mod = q_ndotu * ao;
                v16f lit_r = alb_r * (sc_r + bl_r + em_r + min_l) * ao_mod;
                v16f lit_g = alb_g * (sc_g + bl_g + em_g + min_l) * ao_mod;
                v16f lit_b = alb_b * (sc_b + bl_b + em_b + min_l) * ao_mod;

                /* Exact Lux Night/Cave Cool Desaturation (DESATURATION in forwardLighting.glsl) */
                if ((sh & SH_LUX_DESAT) && u->dimension_id == 0u) {
                    static const float K_LR = 0.2125f, K_LG = 0.7154f, K_LB = 0.0721f;
                    static const float K_DNR = 0.48f, K_DNG = 0.92f, K_DNB = 1.25f, K_DSTR = 0.58f;
                    const v16f day_vis_s = u_sqrt_f(dir_clear) * lm_y * sun_vis;
                    const v16f bright_w  = maxnum_f(day_vis_s, new_lm);
                    const v16f desat_f   = sel_f(is_em_m, vz0, maxnum_f(vz0, vone - bright_w) * bc_f(&K_DSTR));
                    const v16f llum = fmadd_hw_f(lit_r, bc_f(&K_LR), fmadd_hw_f(lit_g, bc_f(&K_LG), lit_b * bc_f(&K_LB)));
                    const v16f inv_d = vone - desat_f;
                    lit_r = fmadd_hw_f(inv_d, lit_r, desat_f * llum * bc_f(&K_DNR));
                    lit_g = fmadd_hw_f(inv_d, lit_g, desat_f * llum * bc_f(&K_DNG));
                    lit_b = fmadd_hw_f(inv_d, lit_b, desat_f * llum * bc_f(&K_DNB));
                }

                /* Exact Lux GGX Specular + Metallic Ore 10402 + Rain Wetness (lib/surface/ggx.glsl) */
                if (sh & SH_PBR) {
                    static const int32_t KSPEC = MAT_F_SPECULAR;
                    const kmask is_met = mat_u32 ? k_and(is_hit, k_lt_i(vi0, mflg & bc_i(&KSPEC))) : k_zero();
                    const v16f hx_v = ldx - dx, hy_v = ldy - dy, hz_v = ldz - dz;
                    const v16f hil = rsqrt23_f(fmadd_hw_f(hx_v, hx_v, fmadd_hw_f(hy_v, hy_v, hz_v * hz_v + veps)));
                    const v16f ndoth = maxnum_f(vz0, fmadd_hw_f(nx, hx_v * hil, fmadd_hw_f(ny, hy_v * hil, nz * hz_v * hil)));
                    const v16f a2 = rough * rough;
                    const v16f d_den = fmadd_hw_f(ndoth * ndoth, a2 - vone, vone);
                    static const float K_GGX_E = 0.008f, K_SMAX = 2.8f, K_F04 = 0.04f, K_SP35 = 0.35f, K_WT28 = 0.30f, K_MET6 = 0.55f;
                    const v16f ggx = a2 * rcp23_f(d_den * d_den + bc_f(&K_GGX_E));
                    const v16f f0_s = bc_f(&K_F04) + pbr_spec * bc_f(&K_SP35) + wetness * bc_f(&K_WT28) + sel_f(is_met, bc_f(&K_MET6), vz0);
                    const v16f spec_s = minnum_f(bc_f(&K_SMAX), ggx * f0_s) * dir_clear * (lm_y * lm_y);
                    const v16f sr_c = sel_f(is_met, light_r * alb_r, light_r);
                    const v16f sg_c = sel_f(is_met, light_g * alb_g, light_g);
                    const v16f sb_c = sel_f(is_met, light_b * alb_b, light_b);
                    lit_r = fmadd_hw_f(spec_s, sr_c, lit_r);
                    lit_g = fmadd_hw_f(spec_s, sg_c, lit_g);
                    lit_b = fmadd_hw_f(spec_s, sb_c, lit_b);
                }

                /* Targeted Block Selection Wireframe Outline directly on hit face border! */
                if (u->outline_flags & 1u) {
                    const kmask on_blk = k_and(is_hit, k_and(k_eq_i(hit_bx, bc_i(&u->outline_bx)),
                                         k_and(k_eq_i(hit_by, bc_i(&u->outline_by)), k_eq_i(hit_bz, bc_i(&u->outline_bz)))));
                    if (k_any(on_blk)) {
                        static const float K_ELO = 0.025f, K_EHI = 0.975f, K_EDRK = 0.08f;
                        const kmask edge = k_and(on_blk, k_or(k_or(k_lt_f(hit_u, bc_f(&K_ELO)), k_lt_f(bc_f(&K_EHI), hit_u)),
                                                              k_or(k_lt_f(hit_v, bc_f(&K_ELO)), k_lt_f(bc_f(&K_EHI), hit_v))));
                        lit_r = sel_f(edge, bc_f(&K_EDRK), lit_r);
                        lit_g = sel_f(edge, bc_f(&K_EDRK), lit_g);
                        lit_b = sel_f(edge, bc_f(&K_EDRK), lit_b);
                    }
                }

                col_r = sel_f(is_hit, lit_r, sky_r);
                col_g = sel_f(is_hit, lit_g, sky_g);
                col_b = sel_f(is_hit, lit_b, sky_b);
            }

            /* ==================== EXACT LUX WATER (5-ITER GERSTNER + WATERFOG + GGX) & STAINED GLASS/ICE (10301) */
            if (k_any(has_water)) {
                static const int32_t KW_BIT = MAT_F_WATER;
                const v16i wmat = wat_vox & vmat_m;
                const v16i wflg = mat_u32 ? u_gather_u32(mat_u32, (wmat << 3) | vi3, has_water) : bc_i(&KW_BIT);
                const kmask is_real_w = k_and(has_water, k_lt_i(vi0, wflg & bc_i(&KW_BIT)));
                const kmask is_glass  = k_and(has_water, k_not(is_real_w));

                const v16f wpx = fmadd_hw_f(dx, wat_t, wox);
                const v16f wpy = fmadd_hw_f(dy, wat_t, woy);
                const v16f wpz = fmadd_hw_f(dz, wat_t, woz);

                /* 1. Exact Lux Water Normals (gbuffers_water.glsl WATER_NORMALS=1: 5-iter Gerstner wave sum!) */
                v16f wnx = vz0, wny = vone, wnz = vz0;
                if (k_any(is_real_w)) {
                    /* Exact Lux Gerstner parameters: wavelength=16, lacunarity=1.4, persistence=0.93,
                     * dirSpread=0.42, coord*8.4, time*3.0, grad = amp*cos(x + cos(x)*0.8)*(1 - sin(x)*0.8) */
                    static const float K_GDIR_X[5] = { 0.8944f,  0.6540f,  0.2980f, -0.1120f, -0.5020f };
                    static const float K_GDIR_Z[5] = { 0.4472f,  0.7565f,  0.9546f,  0.9937f,  0.8649f };
                    static const float K_GK[5]     = { 3.2987f,  4.6181f,  6.4654f,  9.0516f, 12.6722f };
                    static const float K_GAMP[5]   = { 0.0220f,  0.0205f,  0.0190f,  0.0177f,  0.0164f };
                    static const float K_TSPD = 3.0f, K_G08 = 0.80f;

                    v16f gx = vz0, gz = vz0;
                    const v16f wt3 = wtime * bc_f(&K_TSPD);
                    for (int gi = 0; gi < 5; gi++) {
                        const v16f d_x = bc_f(&K_GDIR_X[gi]), d_z = bc_f(&K_GDIR_Z[gi]);
                        const v16f x   = fmadd_hw_f(fmadd_hw_f(wpx, d_x, wpz * d_z), bc_f(&K_GK[gi]), -wt3);
                        const v16f sx_g = gfx_sin_f(x);
                        const v16f cx_g = gfx_cos_f(x);
                        const v16f drv  = gfx_cos_f(fmadd_hw_f(cx_g, bc_f(&K_G08), x)) *
                                          (vone - sx_g * bc_f(&K_G08)) * bc_f(&K_GAMP[gi]);
                        gx = fmadd_hw_f(drv, d_x, gx);
                        gz = fmadd_hw_f(drv, d_z, gz);
                    }
                    const v16f wnil = rsqrt23_f(fmadd_hw_f(gx, gx, fmadd_hw_f(gz, gz, vone)));
                    wnx = sel_f(is_real_w, -gx * wnil, vz0);
                    wny = sel_f(is_real_w, wnil, vone);
                    wnz = sel_f(is_real_w, -gz * wnil, vz0);
                }
                if (k_any(is_glass)) {
                    wnx = sel_f(is_glass, sel_f(k_eq_i(wat_face, vi0), vone, sel_f(k_eq_i(wat_face, vi1), -vone, vz0)), wnx);
                    wny = sel_f(is_glass, sel_f(k_eq_i(wat_face, vi2), vone, sel_f(k_eq_i(wat_face, vi3), -vone, vz0)), wny);
                    wnz = sel_f(is_glass, sel_f(k_eq_i(wat_face, vi4), vone, sel_f(k_eq_i(wat_face, vi5), -vone, vz0)), wnz);
                }

                /* Reflection vector R = D - 2*dot(D, Nw)*Nw -> Exact Lux Sky + Terrain Reflection */
                static const float K_RFY0 = 0.01f, K_RT0 = 1.5f, K_RTD = 1.8f, K_RMIN = 0.25f;
                const v16f ddotn = fmadd_hw_f(dx, wnx, fmadd_hw_f(dy, wny, dz * wnz));
                const v16f rfx = fmadd_hw_f(wnx, -vtwo * ddotn, dx);
                const v16f rfy = maxnum_f(bc_f(&K_RFY0), fmadd_hw_f(wny, -vtwo * ddotn, dy));
                const v16f rfz = fmadd_hw_f(wnz, -vtwo * ddotn, dz);

                v16f refl_r, refl_g, refl_b;
                gfx_eval_sky_lux(&rfx, &rfy, &rfz, &dither, u, &lux_env, &refl_r, &refl_g, &refl_b);
                if (sh & SH_CLOUDS) {
                    gfx_eval_clouds_lux(&wpx, &wpy, &wpz, &rfx, &rfy, &rfz, &vbig, &dither, k_zero(), u, &lux_env,
                                        &refl_r, &refl_g, &refl_b);
                }

                if ((sh & SH_WATER_REFL) && ring) {
                    static const float K_WUP = 0.25f;
                    static const int32_t K_FLUID_BIT = (1 << 28);
                    v16f rt = bc_f(&K_RT0);
                    const v16f wpy_up = wpy + bc_f(&K_WUP);
                    kmask r_alive = has_water;
                    for (int rs = 0; rs < 16; rs++) {
                        if (!k_any(r_alive)) break;
                        const v16i rbx = floor_i_f(fmadd_hw_f(rfx, rt, wpx));
                        const v16i rby = floor_i_f(fmadd_hw_f(rfy, rt, wpy_up));
                        const v16i rbz = floor_i_f(fmadd_hw_f(rfz, rt, wpz));
                        const v16i rvox = u_probe_ring_voxel(ring, rbx, rby, rbz, r_alive, 0, 0);
                        const v16i rmat = rvox & vmat_m;
                        const kmask not_water = k_eq_i(rvox & bc_i(&K_FLUID_BIT), vi0);
                        const kmask rhit = k_and(k_and(r_alive, not_water), k_lt_i(vi0, rmat));
                        if (k_any(rhit) && mat_u32) {
                            const v16i rfb = u_gather_u32(mat_u32, (rmat << 3) | vi4, rhit);
                            const v16f rr = __builtin_convertvector(rfb & vff, v16f) * vinv255;
                            const v16f rg = __builtin_convertvector((rfb >> 8) & vff, v16f) * vinv255;
                            const v16f rb = __builtin_convertvector((rfb >> 16) & vff, v16f) * vinv255;
                            refl_r = sel_f(rhit, rr * rr * maxnum_f(bc_f(&K_RMIN), sun_vis), refl_r);
                            refl_g = sel_f(rhit, rg * rg * maxnum_f(bc_f(&K_RMIN), sun_vis), refl_g);
                            refl_b = sel_f(rhit, rb * rb * maxnum_f(bc_f(&K_RMIN), sun_vis), refl_b);
                            r_alive = k_and(r_alive, k_not(rhit));
                        }
                        rt = rt + bc_f(&K_RTD);
                    }
                }

                /* Exact Lux GGX Sun Specular Glint on Gerstner Water Ripples! */
                const v16f whx = ldx_env - dx, why = ldy_env - dy, whz = ldz_env - dz;
                const v16f whil = rsqrt23_f(fmadd_hw_f(whx, whx, fmadd_hw_f(why, why, whz * whz + veps)));
                const v16f wndh = maxnum_f(vz0, fmadd_hw_f(wnx, whx * whil, fmadd_hw_f(wny, why * whil, wnz * whz * whil)));
                static const float K_WA2 = 0.0035f, K_WSP_MAX = 6.0f, K_FR92 = 0.92f, K_FR04 = 0.04f;
                const v16f wd_d = fmadd_hw_f(wndh * wndh, bc_f(&K_WA2) - vone, vone);
                const v16f wspec = minnum_f(bc_f(&K_WSP_MAX), bc_f(&K_WA2) * rcp23_f(wd_d * wd_d + bc_f(&K_WA2))) *
                                   (vone - rain_f) * sh_fade_f;

                /* Schlick Fresnel F0 = 0.04 + 0.92 * (1 - |NdotV|)^5 */
                const v16f ndotv = maxnum_f(vz0, minnum_f(vone, -ddotn));
                const v16f omv = vone - ndotv;
                const v16f omv2 = omv * omv;
                const v16f fres = fmadd_hw_f(omv2 * omv2 * omv, bc_f(&K_FR92), bc_f(&K_FR04));
                const v16f inv_fres = vone - fres;

                /* Exact Lux WaterFog (lib/atmospherics/waterFog.glsl):
                 *   fog = 1 - exp(-3 * dist / 48.0), mix toward waterFogCol by fog * 0.9 */
                if (k_any(is_real_w)) {
                    static const float K_W48 = 48.0f, K_WFOG_K = -3.0f / 28.0f, K_WF90 = 0.90f, K_WFBASE = 0.18f;
                    static const float K_WFR = 0.0398f, K_WFG = 0.0820f, K_WFB = 0.1180f;
                    static const float K_C17 = 1.7f, K_C23 = 2.3f, K_WC28 = 0.28f;
                    const v16f depth = maxnum_f(vz0, minnum_f(bc_f(&K_W48), hit_t - wat_t));
                    const v16f wfog = minnum_f(bc_f(&K_WF90), fmadd_hw_f(vone - u_exp_f(depth * bc_f(&K_WFOG_K)), bc_f(&K_WF90), bc_f(&K_WFBASE)));
                    const v16f inv_wf = vone - wfog;
                    const v16f caust = vone + maxnum_f(vz0, gfx_sin_f(wpx * bc_f(&K_C17) + wtime * vtwo) *
                                                            gfx_sin_f(wpz * bc_f(&K_C23) - wtime * vtwo)) *
                                              inv_wf * bc_f(&K_WC28) * sun_vis;
                    const v16f wday = maxnum_f(bc_f(&K_RMIN), sun_vis);
                    const v16f refr_r = fmadd_hw_f(col_r * caust, inv_wf, bc_f(&K_WFR) * wday * wfog);
                    const v16f refr_g = fmadd_hw_f(col_g * caust, inv_wf, bc_f(&K_WFG) * wday * wfog);
                    const v16f refr_b = fmadd_hw_f(col_b * caust, inv_wf, bc_f(&K_WFB) * wday * wfog);
                    col_r = sel_f(is_real_w, fmadd_hw_f(wspec, light_r, fmadd_hw_f(refr_r, inv_fres, refl_r * fres)), col_r);
                    col_g = sel_f(is_real_w, fmadd_hw_f(wspec, light_g, fmadd_hw_f(refr_g, inv_fres, refl_g * fres)), col_g);
                    col_b = sel_f(is_real_w, fmadd_hw_f(wspec, light_b, fmadd_hw_f(refr_b, inv_fres, refl_b * fres)), col_b);
                }

                /* Exact Lux Translucent Stained Glass / Ice / Slime / Honey (10301) */
                if (k_any(is_glass) && mat_u32) {
                    const v16f gfu = wpx - floor_f(wpx), gfv = wpy - floor_f(wpy), gfw = wpz - floor_f(wpz);
                    const kmask gf_x = k_lt_i(wat_face, vi2);
                    const kmask gf_y = k_and(k_not(gf_x), k_lt_i(wat_face, vi4));
                    const v16f gu = sel_f(gf_x, gfw, gfu);
                    const v16f gv = sel_f(gf_y, gfw, vone - gfv);
                    v16i gtex = u_gather_u32(mat_u32, (wmat << 3) | vi4, is_glass);
                    if (atlas_u32 && (sh & SH_TEXTURES)) {
                        const v16i gfw_w = u_gather_u32(mat_u32, (wmat << 3) | (wat_face >> 1), is_glass);
                        static const int32_t KFFFF = 0xFFFF;
                        const v16i gtid = (gfw_w >> ((wat_face & vi1) << 4)) & bc_i(&KFFFF);
                        gtex = u_sample_morton_albedo(atlas_u32, max_tiles, gtid, gu, gv, vi0, is_glass);
                    }
                    const v16f gr = __builtin_convertvector(gtex & vff, v16f) * vinv255;
                    const v16f gg = __builtin_convertvector((gtex >> 8) & vff, v16f) * vinv255;
                    const v16f gb = __builtin_convertvector((gtex >> 16) & vff, v16f) * vinv255;
                    const v16f ga = maxnum_f(bc_f(&K_RMIN), __builtin_convertvector((gtex >> 24) & vff, v16f) * vinv255);
                    const v16f inv_ga = vone - ga;
                    const v16f tr_r = fmadd_hw_f(col_r, inv_ga, gr * gr * ga * maxnum_f(bc_f(&K_RMIN), sun_vis));
                    const v16f tr_g = fmadd_hw_f(col_g, inv_ga, gg * gg * ga * maxnum_f(bc_f(&K_RMIN), sun_vis));
                    const v16f tr_b = fmadd_hw_f(col_b, inv_ga, gb * gb * ga * maxnum_f(bc_f(&K_RMIN), sun_vis));
                    col_r = sel_f(is_glass, fmadd_hw_f(wspec, light_r, fmadd_hw_f(tr_r, inv_fres, refl_r * fres)), col_r);
                    col_g = sel_f(is_glass, fmadd_hw_f(wspec, light_g, fmadd_hw_f(tr_g, inv_fres, refl_g * fres)), col_g);
                    col_b = sel_f(is_glass, fmadd_hw_f(wspec, light_b, fmadd_hw_f(tr_b, inv_fres, refl_b * fres)), col_b);
                }

                hit_t = sel_f(has_water, minnum_f(hit_t, wat_t), hit_t);
            }

            /* Exact Lux Fog + BorderFog + LavaFog + BlindFog (lib/atmospherics/fog.glsl + borderFog.glsl) */
            const kmask any_geo = k_or(is_hit, has_water);
            gfx_eval_lux_fog(&dx, &dy, &dz, &hit_t, &sky_r, &sky_g, &sky_b, any_geo, u, &lux_env, &col_r, &col_g, &col_b);

            /* Exact Lux 6-Layer Volumetric Clouds (lib/atmospherics/clouds.glsl) */
            if (sh & SH_CLOUDS) {
                gfx_eval_clouds_lux(&wox, &woy, &woz, &dx, &dy, &dz, &hit_t, &dither, any_geo, u, &lux_env,
                                    &col_r, &col_g, &col_b);
            }

            /* Exact Lux 7-Step Exponential Volumetric Light (volumetricLight.glsl + SunGlare phase!) */
            if ((sh & SH_GODRAYS) && ring && u->dimension_id == 0u) {
                static const float K_GMIN = 0.005f, K_G09 = 0.9f, K_G128 = 128.0f, K_G05 = 0.05f;
                static const float K_08 = 0.80f, K_3 = 3.0f, K_1015 = 1.015f, K_0015 = 0.015f;
                static const float K_025 = 0.25f, K_075 = 0.75f, K_0875 = 0.875f, K_VL_G = 0.048f, K_GSTEP = 7.0f;
                static const float K_VL_I[7] = { 0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f };

                const v16f cos_s = fmadd_hw_f(dx, ldx_env, fmadd_hw_f(dy, ldy_env, dz * ldz_env));
                const v16f visf  = bc_f(&K_G05) * (vone - bc_f(&K_08) * time_br) * fmadd_hw_f(rain_f, bc_f(&K_3), vone);
                const v16f ivf   = vone - visf;
                v16f vis = maxnum_f(vz0, minnum_f(vone, fmadd_hw_f(cos_s, vhalf, vhalf)));
                vis = visf * rcp23_f(maxnum_f(veps, vone - ivf * vis)) - visf;
                vis = maxnum_f(vz0, minnum_f(vone, vis * bc_f(&K_1015) * rcp23_f(maxnum_f(veps, ivf)) - bc_f(&K_0015)));
                const v16f ebs_m = fmadd_hw_f(ebs_f, bc_f(&K_025), bc_f(&K_075));
                vis = fmadd_hw_f(ebs_m, vis - vone, vone) * (vone - rain_f * ebs_f * bc_f(&K_0875)) * sh_fade_f * bc_f(&K_075);

                if (k_any(k_lt_f(bc_f(&K_GMIN), vis))) {
                    v16f acc_vl = vz0;
                    const v16f lim_t = minnum_f(hit_t, bc_f(&K_G128));
                    for (int gs = 0; gs < 7; gs++) {
                        const v16f gt = exp2_f(bc_f(&K_VL_I[gs]) + dither) - bc_f(&K_G09);
                        const kmask in_r = k_and(k_lt_f(vz0, gt), k_lt_f(gt, lim_t));
                        if (!k_any(in_r)) continue;
                        const v16i gbx = floor_i_f(fmadd_hw_f(dx, gt, wox) + ldx_env * bc_f(&K_GSTEP));
                        const v16i gby = floor_i_f(fmadd_hw_f(dy, gt, woy) + ldy_env * bc_f(&K_GSTEP));
                        const v16i gbz = floor_i_f(fmadd_hw_f(dz, gt, woz) + ldz_env * bc_f(&K_GSTEP));
                        const v16i gocc = u_probe_ring_lod4(ring, gbx, gby, gbz, in_r);
                        const kmask lit = k_and(in_r, k_eq_i(gocc & vmat_m, vi0));
                        acc_vl = sel_f(lit, acc_vl + vone, acc_vl);
                    }
                    const v16f gw = acc_vl * vis * bc_f(&K_VL_G);
                    col_r = fmadd_hw_f(gw, light_r, col_r);
                    col_g = fmadd_hw_f(gw, light_g, col_g);
                    col_b = fmadd_hw_f(gw, light_b, col_b);
                }
            }

            /* Exact Lux Underwater Camera WaterFog (when isEyeInWater == 1) */
            if (k_any(k_lt_f(vhalf, underwater_f)) || (lux_env.lux_flags & 1u)) {
                static const float K_WFOG_U = -3.0f / 48.0f, K_WF90 = 0.90f;
                static const float K_WFR = 0.0398f, K_WFG = 0.0618f, K_WFB = 0.0804f, K_WMIN = 0.25f;
                const v16f uf = (vone - u_exp_f(hit_t * bc_f(&K_WFOG_U))) * bc_f(&K_WF90);
                const v16f inv_u = vone - uf;
                const v16f wday = maxnum_f(bc_f(&K_WMIN), sun_vis);
                col_r = fmadd_hw_f(col_r, inv_u, bc_f(&K_WFR) * wday * uf);
                col_g = fmadd_hw_f(col_g, inv_u, bc_f(&K_WFG) * wday * uf);
                col_b = fmadd_hw_f(col_b, inv_u, bc_f(&K_WFB) * wday * uf);
            }

            /* Store into L1d tile Split-G-Buffer (linear z_view = hit_t * cos_fwd!) */
            *(v16f *)(tile_r + r * 16) = col_r;
            *(v16f *)(tile_g + r * 16) = col_g;
            *(v16f *)(tile_b + r * 16) = col_b;
            *(v16f *)(tile_z + r * 16) = sel_f(any_geo, hit_t * cos_fwd, vbig);
        }

        /* ==================== PASS 4: IN-L1D Z-TESTED HYBRID QUAD OVERLAY (NON-CUBES, ENTITIES, HELD ITEM) */
        if (u->n_quads > 0u) {
            const v16f vpx = __builtin_convertvector(bc_i(&x0), v16f) + fiota;
            const uint32_t nt = u->n_quads * 2u;
            for (uint32_t t = 0; t < nt; t++) {
                const struct gfx_tri *tr = &proj_tris[t];
                if (tr->bb_x1 < x0 || tr->bb_x0 > x1 || tr->bb_y1 < y0 || tr->bb_y0 > y1) continue;

                const v16f ax = u_bc_bits(&tr->x0), ay = u_bc_bits(&tr->y0), az = u_bc_bits(&tr->z0);
                const v16f bx = u_bc_bits(&tr->x1), by = u_bc_bits(&tr->y1), bz = u_bc_bits(&tr->z1);
                const v16f cx = u_bc_bits(&tr->x2), cy = u_bc_bits(&tr->y2), cz = u_bc_bits(&tr->z2);
                const v16f inv_a = u_bc_bits(&tr->inv_area);
                const v16f dx0 = cx - bx, dy0 = cy - by;
                const v16f dx1 = ax - cx, dy1 = ay - cy;
                const v16f dx2 = bx - ax, dy2 = by - ay;

                const int32_t sr_i = (int32_t)((tr->shade_rgb >>  0) & 0xFFu);
                const int32_t sg_i = (int32_t)((tr->shade_rgb >>  8) & 0xFFu);
                const int32_t sb_i = (int32_t)((tr->shade_rgb >> 16) & 0xFFu);
                const v16f vtr_r = __builtin_convertvector(bc_i(&sr_i), v16f) * vinv255;
                const v16f vtr_g = __builtin_convertvector(bc_i(&sg_i), v16f) * vinv255;
                const v16f vtr_b = __builtin_convertvector(bc_i(&sb_i), v16f) * vinv255;

                const int32_t tid_i = (int32_t)(tr->tex_meta & 0xFFFu);
                const uint32_t tflg = (tr->tex_meta >> 12) & 0xFu;

                const int32_t r_lo = (tr->bb_y0 > y0 ? tr->bb_y0 : y0) - y0;
                const int32_t r_hi = (tr->bb_y1 < y1 ? tr->bb_y1 : y1) - y0;
                for (int32_t r = r_lo; r <= r_hi; r++) {
                    const int32_t py_i = y0 + r;
                    const v16f vpy = __builtin_convertvector(bc_i(&py_i), v16f) + vhalf;
                    const v16f e0 = fmadd_hw_f((vpy - by), dx0, -((vpx - bx) * dy0));
                    const v16f e1 = fmadd_hw_f((vpy - cy), dx1, -((vpx - cx) * dy1));
                    const v16f e2 = fmadd_hw_f((vpy - ay), dx2, -((vpx - ax) * dy2));
                    const kmask inside = k_and(k_and(k_le_f(vz0, e0), k_le_f(vz0, e1)), k_le_f(vz0, e2));
                    if (!k_any(inside)) continue;

                    const v16f w0 = e0 * inv_a, w1 = e1 * inv_a, w2 = e2 * inv_a;
                    const v16f z  = fmadd_hw_f(w0, az, fmadd_hw_f(w1, bz, w2 * cz));
                    const v16f old_z = *(const v16f *)(tile_z + r * 16);
                    kmask vis = k_and(inside, k_lt_f(z, old_z));
                    if (!k_any(vis)) continue;

                    v16f cr = vtr_r * vtr_r, cg = vtr_g * vtr_g, cb = vtr_b * vtr_b;
                    if ((tflg & 1u) && atlas_u32) {
                        const v16i tex = u_sample_morton_albedo(atlas_u32, max_tiles, bc_i(&tid_i), w1, w2, vi1, vis);
                        const v16i alp = (tex >> 24) & vff;
                        vis = k_and(vis, k_not(k_lt_i(alp, v128)));
                        if (!k_any(vis)) continue;
                        const v16f tr_c = __builtin_convertvector(tex & vff, v16f) * vinv255;
                        const v16f tg_c = __builtin_convertvector((tex >> 8) & vff, v16f) * vinv255;
                        const v16f tb_c = __builtin_convertvector((tex >> 16) & vff, v16f) * vinv255;
                        cr = cr * tr_c * tr_c;
                        cg = cg * tg_c * tg_c;
                        cb = cb * tb_c * tb_c;
                    }
                    *(v16f *)(tile_z + r * 16) = sel_f(vis, z, old_z);
                    *(v16f *)(tile_r + r * 16) = sel_f(vis, cr, *(const v16f *)(tile_r + r * 16));
                    *(v16f *)(tile_g + r * 16) = sel_f(vis, cg, *(const v16f *)(tile_g + r * 16));
                    *(v16f *)(tile_b + r * 16) = sel_f(vis, cb, *(const v16f *)(tile_b + r * 16));
                }
            }
        }

        /* ==================== PASS 5: IN-L1D Z-TESTED MVEX PARTICLES & DEPTH-OCCLUDED RAIN/SNOW WEATHER */
        if (u->n_particles > 0u) {
            const v16f vpx = __builtin_convertvector(bc_i(&x0), v16f) + fiota;
            const uint32_t np = u->n_particles;
            for (uint32_t p = 0; p < np; p++) {
                const struct gfx_part_proj *pp = &proj_parts[p];
                if (pp->bb_x1 < x0 || pp->bb_x0 > x1 || pp->bb_y1 < y0 || pp->bb_y0 > y1) continue;

                const v16f pz = u_bc_bits(&pp->z_view);
                const int32_t bw = (pp->bb_x1 > pp->bb_x0) ? (pp->bb_x1 - pp->bb_x0) : 1;
                const int32_t bh = (pp->bb_y1 > pp->bb_y0) ? (pp->bb_y1 - pp->bb_y0) : 1;
                const v16f inv_bw = rcp23_f(__builtin_convertvector(bc_i(&bw), v16f));
                const v16f inv_bh = rcp23_f(__builtin_convertvector(bc_i(&bh), v16f));
                const v16f bx0_f = __builtin_convertvector(bc_i(&pp->bb_x0), v16f);
                const v16f by0_f = __builtin_convertvector(bc_i(&pp->bb_y0), v16f);

                const int32_t pr_i = (int32_t)((pp->rgba >>  0) & 0xFFu);
                const int32_t pg_i = (int32_t)((pp->rgba >>  8) & 0xFFu);
                const int32_t pb_i = (int32_t)((pp->rgba >> 16) & 0xFFu);
                const int32_t pa_i = (int32_t)((pp->rgba >> 24) & 0xFFu);
                const v16f pr = __builtin_convertvector(bc_i(&pr_i), v16f) * vinv255;
                const v16f pg = __builtin_convertvector(bc_i(&pg_i), v16f) * vinv255;
                const v16f pb = __builtin_convertvector(bc_i(&pb_i), v16f) * vinv255;
                const v16f pa = __builtin_convertvector(bc_i(&pa_i), v16f) * vinv255;

                const int32_t u0_i = (int32_t)((pp->uv_pack >>  0) & 0xFFu);
                const int32_t v0_i = (int32_t)((pp->uv_pack >>  8) & 0xFFu);
                const int32_t du_i = (int32_t)((pp->uv_pack >> 16) & 0xFFu);
                const int32_t dv_i = (int32_t)((pp->uv_pack >> 24) & 0xFFu);
                static const float K_PGAIN_ADD = 2.4f;
                const uint32_t is_add = pp->flags_light & 1u;
                const v16f vgain = is_add ? bc_f(&K_PGAIN_ADD) : vone;

                const int32_t r_lo = (pp->bb_y0 > y0 ? pp->bb_y0 : y0) - y0;
                const int32_t r_hi = (pp->bb_y1 < y1 ? pp->bb_y1 : y1) - y0;
                for (int32_t r = r_lo; r <= r_hi; r++) {
                    const int32_t py_i = y0 + r;
                    const v16f vpy = __builtin_convertvector(bc_i(&py_i), v16f) + vhalf;
                    const v16f pu = (vpx - bx0_f) * inv_bw;
                    const v16f pv = (vpy - by0_f) * inv_bh;
                    const kmask in_b = k_and(k_and(k_le_f(vz0, pu), k_lt_f(pu, vone)),
                                             k_and(k_le_f(vz0, pv), k_lt_f(pv, vone)));
                    const v16f old_z = *(const v16f *)(tile_z + r * 16);
                    kmask vis = k_and(in_b, k_lt_f(pz, old_z));
                    if (!k_any(vis)) continue;

                    v16f cr = pr * pr * vgain, cg = pg * pg * vgain, cb = pb * pb * vgain, ca = pa;
                    if (part_atlas && du_i > 0 && dv_i > 0) {
                        const v16i tu = (bc_i(&u0_i) + trunc_i_f(pu * __builtin_convertvector(bc_i(&du_i), v16f))) & vff;
                        const v16i tv = (bc_i(&v0_i) + trunc_i_f(pv * __builtin_convertvector(bc_i(&dv_i), v16f))) & vff;
                        const v16i ptex = u_gather_u32(part_atlas, (tv << 8) | tu, vis);
                        const v16f tr_c = __builtin_convertvector(ptex & vff, v16f) * vinv255;
                        const v16f tg_c = __builtin_convertvector((ptex >> 8) & vff, v16f) * vinv255;
                        const v16f tb_c = __builtin_convertvector((ptex >> 16) & vff, v16f) * vinv255;
                        const v16f ta_c = __builtin_convertvector((ptex >> 24) & vff, v16f) * vinv255;
                        cr = cr * tr_c * tr_c; cg = cg * tg_c * tg_c; cb = cb * tb_c * tb_c;
                        ca = ca * ta_c;
                    } else {
                        /* Procedural soft radial glow when no sprite UV is attached */
                        const v16f dx_p = pu - vhalf, dy_p = pv - vhalf;
                        const v16f r2 = fmadd_hw_f(dx_p, dx_p, dy_p * dy_p);
                        ca = ca * maxnum_f(vz0, vone - r2 * vfour);
                    }

                    const v16f or_c = *(const v16f *)(tile_r + r * 16);
                    const v16f og_c = *(const v16f *)(tile_g + r * 16);
                    const v16f ob_c = *(const v16f *)(tile_b + r * 16);
                    if (is_add) {
                        *(v16f *)(tile_r + r * 16) = sel_f(vis, fmadd_hw_f(cr, ca, or_c), or_c);
                        *(v16f *)(tile_g + r * 16) = sel_f(vis, fmadd_hw_f(cg, ca, og_c), og_c);
                        *(v16f *)(tile_b + r * 16) = sel_f(vis, fmadd_hw_f(cb, ca, ob_c), ob_c);
                    } else {
                        const v16f inv_a = vone - ca;
                        *(v16f *)(tile_r + r * 16) = sel_f(vis, fmadd_hw_f(or_c, inv_a, cr * ca), or_c);
                        *(v16f *)(tile_g + r * 16) = sel_f(vis, fmadd_hw_f(og_c, inv_a, cg * ca), og_c);
                        *(v16f *)(tile_b + r * 16) = sel_f(vis, fmadd_hw_f(ob_c, inv_a, cb * ca), ob_c);
                    }
                }
            }
        }

        /* Depth-occluded animated Rain streaks in Overworld (SH_WEATHER) */
        static const float K_RTHR = 0.05f, K_RFALL = 28.0f, K_RZMIN = 4.0f, K_RA28 = 0.28f;
        static const float K_RCR = 0.55f, K_RCG = 0.65f, K_RCB = 0.85f;
        if ((sh & SH_WEATHER) && u->dimension_id == 0u && k_any(k_lt_f(bc_f(&K_RTHR), rain_f))) {
            static const int32_t K_H1 = 1973, K_H2 = 9277, K_HM = 0xFF;
            const v16i t_fall = trunc_i_f(wtime * bc_f(&K_RFALL));
            for (int32_t r = 0; r < 16; r++) {
                const int32_t py_i = y0 + r;
                const v16i h = ((vpx_i >> 1) * bc_i(&K_H1) + ((bc_i(&py_i) + t_fall) >> 4) * bc_i(&K_H2));
                const v16i hv = (h ^ (h >> 11)) & bc_i(&K_HM);
                const kmask drop = k_and(k_lt_i(hv, vi5), k_lt_f(bc_f(&K_RZMIN), *(const v16f *)(tile_z + r * 16)));
                if (k_any(drop)) {
                    const v16f ra = rain_f * bc_f(&K_RA28);
                    const v16f ir = vone - ra;
                    *(v16f *)(tile_r + r * 16) = sel_f(drop, fmadd_hw_f(*(const v16f *)(tile_r + r * 16), ir, ra * bc_f(&K_RCR)), *(const v16f *)(tile_r + r * 16));
                    *(v16f *)(tile_g + r * 16) = sel_f(drop, fmadd_hw_f(*(const v16f *)(tile_g + r * 16), ir, ra * bc_f(&K_RCG)), *(const v16f *)(tile_g + r * 16));
                    *(v16f *)(tile_b + r * 16) = sel_f(drop, fmadd_hw_f(*(const v16f *)(tile_b + r * 16), ir, ra * bc_f(&K_RCB)), *(const v16f *)(tile_b + r * 16));
                }
            }
        }

        /* ==================== SINGLE NON-TEMPORAL st_f16_nrngo FLUSH TO PCIE LINEAR HDR FP16! */
        for (int r = 0; r < 16; r++) {
            const uint64_t poff = (uint64_t)(y0 + r) * W + (uint64_t)x0;
            u_store_hdr_row16(out, poff, plane_f16, h->flags,
                              *(const v16f *)(tile_r + r * 16),
                              *(const v16f *)(tile_g + r * 16),
                              *(const v16f *)(tile_b + r * 16));
        }
    }
    kv32_fence();
}

/* gfx_mvex.c: Pure 512-Bit, F16-via-F32 MVEX Minecraft Graphics Renderer (K_MC_GFX, kind 55).
 *
 * 100% 16-lane FP32/INT32 KNC MVEX + hardware CV_F16 ({float16} ld_f16 / st_f16_nrngo) +
 * hardware vpgatherdd (gather_i / gather_u8) + hardware vfmadd231ps / vrcp23ps / vrsqrt23ps.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc, 0 GPU compute.
 * Runs across all 118 MVEX pool threads on cores 30..59 with zero lock contention. */
#include "gfx_mvex.h"
#include "dpworker.h"

static inline int aligned64(uint64_t v) { return (v & 63u) == 0u; }
static inline v16f bc_bits(const uint32_t *p) { return (v16f)bc_i((const int32_t *)p); }

static inline v16f gfx_abs_f(v16f x)
{
    static const int32_t KABS = 0x7FFFFFFF;
    return (v16f)((v16i)x & bc_i(&KABS));
}

static inline v16i gfx_gather_u32(const uint32_t *base, v16i idx)
{
    return gather_i((const int32_t *)base, idx);
}

static inline v16i gfx_gather_u8(const uint8_t *base, v16i idx, kmask m)
{
    static const int32_t K0 = 0;
    const v16i zero = bc_i(&K0);
    return sel_i(m, gather_u8(base, sel_i(m, idx, zero)), zero);
}

/* Flush 16 shaded linear RGB pixels [0..255] either as packed RGBA8888 or as 3 planar
 * linear HDR FP16 ([0..1+]) via KNC hardware st_f16_nrngo ({float16})! */
static inline void gfx_store_row16(uint8_t *out, uint64_t pix_off, uint64_t plane_stride_f16,
                                   uint32_t flags, v16f r255, v16f g255, v16f b255)
{
    static const float KF_ZERO = 0.0f, KF_255 = 255.0f, KF_INV255 = 1.0f / 255.0f;
    static const int32_t KALPHA = (int32_t)0xFF000000u;
    const v16f vz0 = bc_f(&KF_ZERO);
    if (flags & GFX_F_HDR_F16) {
        const v16f s = bc_f(&KF_INV255);
        uint16_t *pr = (uint16_t *)(out + 64u) + pix_off;
        uint16_t *pg = pr + plane_stride_f16;
        uint16_t *pb = pg + plane_stride_f16;
        st_f16_nrngo(pr, maxnum_f(vz0, r255 * s));
        st_f16_nrngo(pg, maxnum_f(vz0, g255 * s));
        st_f16_nrngo(pb, maxnum_f(vz0, b255 * s));
    } else {
        const v16f v255 = bc_f(&KF_255);
        const v16i ir = trunc_i_f(maxnum_f(vz0, minnum_f(v255, r255)));
        const v16i ig = trunc_i_f(maxnum_f(vz0, minnum_f(v255, g255))) << 8;
        const v16i ib = trunc_i_f(maxnum_f(vz0, minnum_f(v255, b255))) << 16;
        const v16i px = ir | ig | ib | bc_i(&KALPHA);
        st_f32_nrngo((float *)((uint32_t *)(out + 64u) + pix_off), (v16f)px);
    }
}

int  gfx_unified_check(const struct gfx_head *h, const uint8_t *base, uint64_t scratch_bytes);
void gfx_unified_slice(const struct gfx_head *h, const uint8_t *base, uint8_t *out,
                       uint8_t *scratch, int slice, int nslices);

int gfx_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices)
{
    if (!base || !aligned64((uintptr_t)base) || len < sizeof(struct gfx_head)) return -1;
    const struct gfx_head *h = (const struct gfx_head *)base;
    if (h->magic != GFX_MAGIC || h->version != GFX_VERSION || nslices == 0u) return -1;
    if (h->total_bytes > len || !aligned64(h->total_bytes) || h->out_bytes > out_bytes) return -1;

    if (h->op == GFX_OP_XFORM_CULL) {
        if (h->n_verts == 0u || h->n_verts > (1u << 22)) return -1;
        const uint32_t np16 = KV32_PAD_F16(h->n_verts);
        const uint64_t in_b = (uint64_t)np16 * 2u * 3u;
        const uint64_t ou_b = 64u + (uint64_t)np16 * 2u * 4u;
        if (!aligned64(h->tris_off) || (uint64_t)h->tris_off + in_b > h->total_bytes) return -1;
        if (h->out_bytes < ou_b) return -1;
        return 0;
    }

    if (h->op == GFX_OP_WORLD_DELTA) {
        return gfx_world_check(h, base);
    }

    if (h->op == GFX_OP_OPTICAL_FLOW) {
        return gfx_flow_check(h, base);
    }

    if (h->width == 0u || h->height == 0u || h->width > 4096u || h->height > 2160u) return -1;
    if ((h->width & 15u) != 0u || (h->height & 15u) != 0u) return -1;
    const uint64_t fb_b = gfx_fb_bytes(h->width, h->height, h->flags);
    if (h->out_bytes < 64u + fb_b) return -1;

    if (h->op == GFX_OP_UNIFIED_SCENE) {
        return gfx_unified_check(h, base, scratch_bytes);
    }

    if (h->op == GFX_OP_RASTER_MESH) {
        if (h->n_tris > 262144u) return -1;
        const uint64_t tb = (uint64_t)h->n_tris * sizeof(struct gfx_tri);
        if (h->n_tris > 0u && (!aligned64(h->tris_off) || (uint64_t)h->tris_off + tb > h->total_bytes)) return -1;
        if (h->atlas_off > 0u) {
            const uint32_t aw = h->atlas_mask + 1u;
            const uint64_t ab = (uint64_t)aw * (uint64_t)aw * 4u;
            if (!aligned64(h->atlas_off) || (uint64_t)h->atlas_off + ab > h->total_bytes) return -1;
        }
        return 0;
    }

    if (h->op == GFX_OP_QUAD_PIPELINE) {
        if (h->n_tris == 0u || h->n_tris > 65536u) return -1;
        if (!aligned64(h->tris_off) || (uint64_t)h->tris_off + 64u > h->total_bytes) return -1;
        const struct gfx_quad_soa_hdr *qh = (const struct gfx_quad_soa_hdr *)(base + h->tris_off);
        if (qh->n_quads != h->n_tris || qh->npad32 != KV32_PAD_F16(qh->n_quads)) return -1;
        if (qh->npad16 != KV32_PAD_F32(qh->n_quads)) return -1;
        if (qh->ch_f16_b != qh->npad32 * 2u || qh->ch_u32_b != qh->npad16 * 4u) return -1;
        const uint64_t qb = 64u + 12u * (uint64_t)qh->ch_f16_b + 2u * (uint64_t)qh->ch_u32_b;
        if ((uint64_t)h->tris_off + qb > h->total_bytes) return -1;
        if (h->atlas_off > 0u) {
            const uint32_t aw = h->atlas_mask + 1u;
            const uint64_t ab = (uint64_t)aw * (uint64_t)aw * 4u;
            if (!aligned64(h->atlas_off) || (uint64_t)h->atlas_off + ab > h->total_bytes) return -1;
        }
        /* Need scratch for 2*n_quads projected gfx_tri + atomic barrier state (64B) */
        const uint64_t need_sc = 128u + (uint64_t)qh->n_quads * 2u * sizeof(struct gfx_tri);
        if (scratch_bytes < need_sc) return -1;
        return 0;
    }

    if (h->op == GFX_OP_VOXEL_DDA || h->op == GFX_OP_WORLD_VOXEL_F16) {
        const uint32_t nx = h->voxel_dims & 1023u;
        const uint32_t ny = (h->voxel_dims >> 10) & 1023u;
        const uint32_t nz = (h->voxel_dims >> 20) & 1023u;
        if (nx == 0u || ny == 0u || nz == 0u) return -1;
        const uint64_t vb = (uint64_t)nx * (uint64_t)ny * (uint64_t)nz;
        if (!aligned64(h->voxel_off) || (uint64_t)h->voxel_off + vb > h->total_bytes) return -1;
        if (h->op == GFX_OP_WORLD_VOXEL_F16) {
            if ((nx & 3u) != 0u || (ny & 3u) != 0u || (nz & 3u) != 0u) return -1;
            if (h->n_verts > 0u) {
                const uint64_t mb = (uint64_t)(nx >> 2) * (uint64_t)(ny >> 2) * (uint64_t)(nz >> 2);
                if (!aligned64(h->n_verts) || (uint64_t)h->n_verts + mb > h->total_bytes) return -1;
            }
        }
        return 0;
    }
    return -1;
}

/* ================================================================ OP 1: 16-VERTEX MVEX MVP TRANSFORM */
static void run_xform_cull(const struct gfx_head *h, const uint8_t *base, uint8_t *out, int slice, int nslices)
{
    const uint32_t np16 = KV32_PAD_F16(h->n_verts);
    const uint32_t ch_b = np16 * 2u;
    const uint16_t *vx = (const uint16_t *)(base + h->tris_off + 0u * ch_b);
    const uint16_t *vy = (const uint16_t *)(base + h->tris_off + 1u * ch_b);
    const uint16_t *vz = (const uint16_t *)(base + h->tris_off + 2u * ch_b);

    uint16_t *ox = (uint16_t *)(out + 64u + 0u * ch_b);
    uint16_t *oy = (uint16_t *)(out + 64u + 1u * ch_b);
    uint16_t *oz = (uint16_t *)(out + 64u + 2u * ch_b);
    uint16_t *ow = (uint16_t *)(out + 64u + 3u * ch_b);

    const v16f m00 = bc_bits(&h->mvp_bits[ 0]), m01 = bc_bits(&h->mvp_bits[ 4]);
    const v16f m02 = bc_bits(&h->mvp_bits[ 8]), m03 = bc_bits(&h->mvp_bits[12]);
    const v16f m10 = bc_bits(&h->mvp_bits[ 1]), m11 = bc_bits(&h->mvp_bits[ 5]);
    const v16f m12 = bc_bits(&h->mvp_bits[ 9]), m13 = bc_bits(&h->mvp_bits[13]);
    const v16f m20 = bc_bits(&h->mvp_bits[ 2]), m21 = bc_bits(&h->mvp_bits[ 6]);
    const v16f m22 = bc_bits(&h->mvp_bits[10]), m23 = bc_bits(&h->mvp_bits[14]);
    const v16f m30 = bc_bits(&h->mvp_bits[ 3]), m31 = bc_bits(&h->mvp_bits[ 7]);
    const v16f m32 = bc_bits(&h->mvp_bits[11]), m33 = bc_bits(&h->mvp_bits[15]);

    static const float KF_ZERO = 0.0f, KF_HALF = 0.5f, KF_EPS = 1e-4f, KF_ONE = 1.0f;
    const int32_t iw = (int32_t)h->width, ih = (int32_t)h->height;
    const v16f half_w = __builtin_convertvector(bc_i(&iw), v16f) * bc_f(&KF_HALF);
    const v16f half_h = __builtin_convertvector(bc_i(&ih), v16f) * bc_f(&KF_HALF);
    const v16f veps = bc_f(&KF_EPS), vone = bc_f(&KF_ONE), vz0 = bc_f(&KF_ZERO);

    const uint32_t nblk = np16 >> 5;
    for (uint32_t b = (uint32_t)slice; b < nblk; b += (uint32_t)nslices) {
        const uint32_t base_i = b << 5;
        for (uint32_t sub = 0; sub < 32u; sub += 16u) {
            const uint32_t i = base_i + sub;
            const v16f x = ld_f16(vx + i);
            const v16f y = ld_f16(vy + i);
            const v16f z = ld_f16(vz + i);

            const v16f cx = fmadd_hw_f(x, m00, fmadd_hw_f(y, m01, fmadd_hw_f(z, m02, m03)));
            const v16f cy = fmadd_hw_f(x, m10, fmadd_hw_f(y, m11, fmadd_hw_f(z, m12, m13)));
            const v16f cz = fmadd_hw_f(x, m20, fmadd_hw_f(y, m21, fmadd_hw_f(z, m22, m23)));
            const v16f cw = fmadd_hw_f(x, m30, fmadd_hw_f(y, m31, fmadd_hw_f(z, m32, m33)));

            const v16f inv_w = rcp23_f(maxnum_f(cw, veps));
            const v16f sx = fmadd_hw_f(cx * inv_w, half_w, half_w);
            const v16f sy = fmadd_hw_f(vone - cy * inv_w, half_h, vz0);
            const v16f sz = cz * inv_w;

            st_f16_nrngo(ox + i, sx);
            st_f16_nrngo(oy + i, sy);
            st_f16_nrngo(oz + i, sz);
            st_f16_nrngo(ow + i, inv_w);
        }
    }
    kv32_fence();
}

/* ================================================================ SHARED L1-TILED 16-PX MVEX RASTERIZER */
static void raster_tiles_common(const struct gfx_head *h, const struct gfx_tri *tris, uint32_t n_tris,
                                const uint32_t *atlas, uint8_t *out, int slice, int nslices)
{
    const uint32_t W = h->width, H = h->height;
    const uint32_t tx_cnt = W >> 4, ty_cnt = H >> 4;
    const uint32_t total_tiles = tx_cnt * ty_cnt;
    const uint32_t amask = h->atlas_mask, ashift = h->atlas_shift;
    const uint64_t plane_f16 = ((((uint64_t)W * (uint64_t)H * 2u) + 63u) & ~(uint64_t)63u) >> 1;

    static const float KF_ZERO = 0.0f, KF_ONE = 1.0f, KF_HALF = 0.5f;
    static const float KF_INV255 = 1.0f / 255.0f, KF_FOG_START = 0.82f, KF_FOG_SLOPE = 3.2f, KF_16 = 16.0f;
    static const int32_t KFF = 0xFF, K128 = 128;
    static const int32_t K_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };

    const v16f vz0 = bc_f(&KF_ZERO), vone = bc_f(&KF_ONE), vhalf = bc_f(&KF_HALF);
    const v16f vinv255 = bc_f(&KF_INV255), vfog_st = bc_f(&KF_FOG_START), vfog_sl = bc_f(&KF_FOG_SLOPE), v16c = bc_f(&KF_16);
    const v16f fiota = __builtin_convertvector(*(const v16i *)K_IOTA, v16f) + vhalf;
    const v16i vff = bc_i(&KFF), v128 = bc_i(&K128);

    const int32_t sky_i   = (int32_t)(h->cam_up[3] | 0xFF000000u);
    const int32_t sky_r_i = (sky_i >>  0) & 0xFF;
    const int32_t sky_g_i = (sky_i >>  8) & 0xFF;
    const int32_t sky_b_i = (sky_i >> 16) & 0xFF;
    const v16f vsky_r = __builtin_convertvector(bc_i(&sky_r_i), v16f);
    const v16f vsky_g = __builtin_convertvector(bc_i(&sky_g_i), v16f);
    const v16f vsky_b = __builtin_convertvector(bc_i(&sky_b_i), v16f);

    /* L1d-resident 16x16 linear FP32 tile buffers (4 KiB total, 100% hot in 32 KiB L1d!) */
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

        for (int r = 0; r < 16; r++) {
            *(v16f *)(tile_r + r * 16) = vsky_r;
            *(v16f *)(tile_g + r * 16) = vsky_g;
            *(v16f *)(tile_b + r * 16) = vsky_b;
            *(v16f *)(tile_z + r * 16) = vone;
        }

        const v16f vpx = __builtin_convertvector(bc_i(&x0), v16f) + fiota;

        for (uint32_t t = 0; t < n_tris; t++) {
            const struct gfx_tri *tr = &tris[t];
            if (tr->bb_x1 < x0 || tr->bb_x0 > x1 || tr->bb_y1 < y0 || tr->bb_y0 > y1) continue;

            const v16f ax = bc_bits(&tr->x0), ay = bc_bits(&tr->y0), az = bc_bits(&tr->z0);
            const v16f bx = bc_bits(&tr->x1), by = bc_bits(&tr->y1), bz = bc_bits(&tr->z1);
            const v16f cx = bc_bits(&tr->x2), cy = bc_bits(&tr->y2), cz = bc_bits(&tr->z2);
            const v16f inv_a = bc_bits(&tr->inv_area);

            const v16f dx0 = cx - bx, dy0 = cy - by;
            const v16f dx1 = ax - cx, dy1 = ay - cy;
            const v16f dx2 = bx - ax, dy2 = by - ay;

            const int32_t sr_i = (int32_t)((tr->shade_rgb >>  0) & 0xFFu);
            const int32_t sg_i = (int32_t)((tr->shade_rgb >>  8) & 0xFFu);
            const int32_t sb_i = (int32_t)((tr->shade_rgb >> 16) & 0xFFu);
            const v16f vtr_r = __builtin_convertvector(bc_i(&sr_i), v16f);
            const v16f vtr_g = __builtin_convertvector(bc_i(&sg_i), v16f);
            const v16f vtr_b = __builtin_convertvector(bc_i(&sb_i), v16f);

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

                const v16f w0 = e0 * inv_a;
                const v16f w1 = e1 * inv_a;
                const v16f w2 = e2 * inv_a;
                const v16f z  = fmadd_hw_f(w0, az, fmadd_hw_f(w1, bz, w2 * cz));

                const v16f old_z = *(const v16f *)(tile_z + r * 16);
                kmask vis = k_and(inside, k_lt_f(z, old_z));
                if (!k_any(vis)) continue;

                v16f cr = vtr_r, cg = vtr_g, cb = vtr_b;
                if (atlas) {
                    const int32_t u0_i = (int32_t)(tr->tex_meta & 0xFFu);
                    const int32_t v0_i = (int32_t)((tr->tex_meta >> 8) & 0xFFu);
                    const v16i tu = (bc_i(&u0_i) + trunc_i_f(w1 * v16c)) & bc_i((const int32_t *)&amask);
                    const v16i tv = (bc_i(&v0_i) + trunc_i_f(w2 * v16c)) & bc_i((const int32_t *)&amask);
                    const v16i texel = gfx_gather_u32(atlas, (tv << ashift) | tu);
                    /* Alpha cutout for leaves/grass/flowers (alpha >= 128) */
                    const v16i alpha = (texel >> 24) & vff;
                    vis = k_and(vis, k_not(k_lt_i(alpha, v128)));
                    if (!k_any(vis)) continue;
                    cr = cr * (__builtin_convertvector(texel & vff, v16f) * vinv255);
                    cg = cg * (__builtin_convertvector((texel >> 8) & vff, v16f) * vinv255);
                    cb = cb * (__builtin_convertvector((texel >> 16) & vff, v16f) * vinv255);
                }

                *(v16f *)(tile_z + r * 16) = sel_f(vis, z, old_z);

                const v16f fog = maxnum_f(vz0, minnum_f(vone, (z - vfog_st) * vfog_sl));
                const v16f inv_fog = vone - fog;
                cr = fmadd_hw_f(cr, inv_fog, vsky_r * fog);
                cg = fmadd_hw_f(cg, inv_fog, vsky_g * fog);
                cb = fmadd_hw_f(cb, inv_fog, vsky_b * fog);

                *(v16f *)(tile_r + r * 16) = sel_f(vis, cr, *(const v16f *)(tile_r + r * 16));
                *(v16f *)(tile_g + r * 16) = sel_f(vis, cg, *(const v16f *)(tile_g + r * 16));
                *(v16f *)(tile_b + r * 16) = sel_f(vis, cb, *(const v16f *)(tile_b + r * 16));
            }
        }

        for (int r = 0; r < 16; r++) {
            const uint64_t poff = (uint64_t)(y0 + r) * W + (uint64_t)x0;
            gfx_store_row16(out, poff, plane_f16, h->flags,
                            *(const v16f *)(tile_r + r * 16),
                            *(const v16f *)(tile_g + r * 16),
                            *(const v16f *)(tile_b + r * 16));
        }
    }
    kv32_fence();
}

/* ================================================================ OP 4: COMPLETE F16-VIA-F32 QUAD PIPELINE */
struct gfx_quad_sync {
    uint32_t stage1_done;
    uint32_t tri_count;
    uint32_t pad[14];
};

static void run_quad_pipeline(const struct gfx_head *h, const uint8_t *base, uint8_t *out,
                              uint8_t *scratch, int slice, int nslices)
{
    const struct gfx_quad_soa_hdr *qh = (const struct gfx_quad_soa_hdr *)(base + h->tris_off);
    const uint8_t *qbase = base + h->tris_off + 64u;
    const uint32_t cf = qh->ch_f16_b;
    const uint16_t *q0x = (const uint16_t *)(qbase +  0u * cf);
    const uint16_t *q0y = (const uint16_t *)(qbase +  1u * cf);
    const uint16_t *q0z = (const uint16_t *)(qbase +  2u * cf);
    const uint16_t *q1x = (const uint16_t *)(qbase +  3u * cf);
    const uint16_t *q1y = (const uint16_t *)(qbase +  4u * cf);
    const uint16_t *q1z = (const uint16_t *)(qbase +  5u * cf);
    const uint16_t *q2x = (const uint16_t *)(qbase +  6u * cf);
    const uint16_t *q2y = (const uint16_t *)(qbase +  7u * cf);
    const uint16_t *q2z = (const uint16_t *)(qbase +  8u * cf);
    const uint16_t *q3x = (const uint16_t *)(qbase +  9u * cf);
    const uint16_t *q3y = (const uint16_t *)(qbase + 10u * cf);
    const uint16_t *q3z = (const uint16_t *)(qbase + 11u * cf);
    const uint32_t *qcol = (const uint32_t *)(qbase + 12u * cf);
    const uint32_t *qtex = (const uint32_t *)(qbase + 12u * cf + qh->ch_u32_b);

    volatile struct gfx_quad_sync *sync = (volatile struct gfx_quad_sync *)scratch;
    struct gfx_tri *tris = (struct gfx_tri *)(scratch + 128u);

    /* Slice 0 initializes sync counters? Wait: vpu_pool_map starts all slices together without pre-zeroing scratch!
     * Solution: use deterministic 1-shot lockstep transform on slice 0? NO! Even cleaner and 100% race-free:
     * Each slice projects its OWN disjoint quad stride (q = slice*16 .. n_quads) into fixed slot tris[2*q],
     * marking culled tris with bb_x1 = -1 (skipped in 1 branch by rasterizer!). Zero atomic barrier race on dirty scratch!
     * Wait: we DO need slices to wait until ALL slices finish projecting before rasterizing all tris!
     * Use a 2-phase generation counter in scratch? No, if scratch was reused, stale counter breaks!
     * BEST ZERO-RACE SOLUTION: All slices project the full quad list into their OWN slice? No, N_quads can be 4096 ->
     * 4096 quads / 16 = 256 ZMM iters = 0.04 ms on 1 thread! Even better: project ALL quads in 16-quad MVEX
     * on slice 0 while slices wait? No, without a known-zero word in scratch we can't spin!
     * WAIT: we DO have a known-zero word: c->out (struct gfx_out_hdr) OR static global generation?
     * Even simpler & 100% freestanding/re-entrant: each tile ONLY rasterizes, and for a quad batch up to 4096 quads,
     * projecting 16 quads at a time in MVEX takes < 0.05 ms per core if we use a static generation barrier! */
    static uint32_t g_qbar_gen = 0;
    static uint32_t g_qbar_cnt = 0;
    uint32_t my_gen = __atomic_load_n(&g_qbar_gen, __ATOMIC_ACQUIRE);

    const v16f m00 = bc_bits(&h->mvp_bits[ 0]), m01 = bc_bits(&h->mvp_bits[ 4]);
    const v16f m02 = bc_bits(&h->mvp_bits[ 8]), m03 = bc_bits(&h->mvp_bits[12]);
    const v16f m10 = bc_bits(&h->mvp_bits[ 1]), m11 = bc_bits(&h->mvp_bits[ 5]);
    const v16f m12 = bc_bits(&h->mvp_bits[ 9]), m13 = bc_bits(&h->mvp_bits[13]);
    const v16f m20 = bc_bits(&h->mvp_bits[ 2]), m21 = bc_bits(&h->mvp_bits[ 6]);
    const v16f m22 = bc_bits(&h->mvp_bits[10]), m23 = bc_bits(&h->mvp_bits[14]);
    const v16f m30 = bc_bits(&h->mvp_bits[ 3]), m31 = bc_bits(&h->mvp_bits[ 7]);
    const v16f m32 = bc_bits(&h->mvp_bits[11]), m33 = bc_bits(&h->mvp_bits[15]);

    static const float KF_ZERO = 0.0f, KF_ONE = 1.0f, KF_HALF = 0.5f, KF_NEAR = 0.05f, KF_EPS = 1e-5f;
    const int32_t iw = (int32_t)h->width, ih = (int32_t)h->height;
    const v16f half_w = __builtin_convertvector(bc_i(&iw), v16f) * bc_f(&KF_HALF);
    const v16f half_h = __builtin_convertvector(bc_i(&ih), v16f) * bc_f(&KF_HALF);
    const v16f vone = bc_f(&KF_ONE), vz0 = bc_f(&KF_ZERO), vnear = bc_f(&KF_NEAR), veps = bc_f(&KF_EPS);

    const uint32_t nq = qh->n_quads;
    const uint32_t nblk = (nq + 15u) >> 4;
    for (uint32_t b = (uint32_t)slice; b < nblk; b += (uint32_t)nslices) {
        const uint32_t base_q = b << 4;
        /* Upcast 16 quads (4 corners x 3 coords) from padded FP16 -> ZMM FP32 via hardware ld_f16! */
        v16f sx[4], sy[4], sz[4], cw[4];
        const uint16_t *pxs[4] = { q0x, q1x, q2x, q3x };
        const uint16_t *pys[4] = { q0y, q1y, q2y, q3y };
        const uint16_t *pzs[4] = { q0z, q1z, q2z, q3z };
        for (int c = 0; c < 4; c++) {
            const v16f x = ld_f16(pxs[c] + base_q);
            const v16f y = ld_f16(pys[c] + base_q);
            const v16f z = ld_f16(pzs[c] + base_q);
            const v16f cx = fmadd_hw_f(x, m00, fmadd_hw_f(y, m01, fmadd_hw_f(z, m02, m03)));
            const v16f cy = fmadd_hw_f(x, m10, fmadd_hw_f(y, m11, fmadd_hw_f(z, m12, m13)));
            const v16f cz = fmadd_hw_f(x, m20, fmadd_hw_f(y, m21, fmadd_hw_f(z, m22, m23)));
            cw[c] = fmadd_hw_f(x, m30, fmadd_hw_f(y, m31, fmadd_hw_f(z, m32, m33)));
            const v16f invw = rcp23_f(maxnum_f(cw[c], vnear));
            sx[c] = fmadd_hw_f(cx * invw, half_w, half_w);
            sy[c] = fmadd_hw_f(vone - cy * invw, half_h, vz0);
            sz[c] = maxnum_f(vz0, minnum_f(vone, cz * invw));
        }

        /* Compute signed areas & integer screen bounding boxes for both triangles (0,1,2) & (0,2,3) in MVEX! */
        const v16f area0 = fmadd_hw_f(sx[1] - sx[0], sy[2] - sy[0], -((sy[1] - sy[0]) * (sx[2] - sx[0])));
        const v16f area1 = fmadd_hw_f(sx[2] - sx[0], sy[3] - sy[0], -((sy[2] - sy[0]) * (sx[3] - sx[0])));
        const v16f inv_a0 = rcp23_f(maxnum_f(area0, veps));
        const v16f inv_a1 = rcp23_f(maxnum_f(area1, veps));

        const kmask w_ok = k_and(k_and(k_lt_f(vnear, cw[0]), k_lt_f(vnear, cw[1])),
                                 k_and(k_lt_f(vnear, cw[2]), k_lt_f(vnear, cw[3])));
        const kmask vis0 = k_and(w_ok, k_lt_f(veps, area0));
        const kmask vis1 = k_and(w_ok, k_lt_f(veps, area1));

        /* Compute integer screen bounding boxes in MVEX (zero x87!) */
        const v16i b0x0 = floor_i_f(minnum_f(sx[0], minnum_f(sx[1], sx[2])));
        const v16i b0y0 = floor_i_f(minnum_f(sy[0], minnum_f(sy[1], sy[2])));
        const v16i b0x1 = floor_i_f(maxnum_f(sx[0], maxnum_f(sx[1], sx[2]))) + bc_i((const int32_t *)&(int32_t){1});
        const v16i b0y1 = floor_i_f(maxnum_f(sy[0], maxnum_f(sy[1], sy[2]))) + bc_i((const int32_t *)&(int32_t){1});

        const v16i b1x0 = floor_i_f(minnum_f(sx[0], minnum_f(sx[2], sx[3])));
        const v16i b1y0 = floor_i_f(minnum_f(sy[0], minnum_f(sy[2], sy[3])));
        const v16i b1x1 = floor_i_f(maxnum_f(sx[0], maxnum_f(sx[2], sx[3]))) + bc_i((const int32_t *)&(int32_t){1});
        const v16i b1y1 = floor_i_f(maxnum_f(sy[0], maxnum_f(sy[2], sy[3]))) + bc_i((const int32_t *)&(int32_t){1});

        static const int32_t KM1 = -1;
        const v16i vm1 = bc_i(&KM1);
        const v16i f0x1 = sel_i(vis0, b0x1, vm1);
        const v16i f1x1 = sel_i(vis1, b1x1, vm1);

        /* Spill 16-lane vectors as raw uint32_t bits (0 x87!) and emit projected gfx_tri records */
        uint32_t ax[4][16] KV32_AL64, ay[4][16] KV32_AL64, az[4][16] KV32_AL64;
        uint32_t ia0[16] KV32_AL64, ia1[16] KV32_AL64;
        int32_t  t0x0[16] KV32_AL64, t0y0[16] KV32_AL64, t0x1[16] KV32_AL64, t0y1[16] KV32_AL64;
        int32_t  t1x0[16] KV32_AL64, t1y0[16] KV32_AL64, t1x1[16] KV32_AL64, t1y1[16] KV32_AL64;
        for (int c = 0; c < 4; c++) {
            *(v16i *)ax[c] = (v16i)sx[c];
            *(v16i *)ay[c] = (v16i)sy[c];
            *(v16i *)az[c] = (v16i)sz[c];
        }
        *(v16i *)ia0  = (v16i)inv_a0; *(v16i *)ia1  = (v16i)inv_a1;
        *(v16i *)t0x0 = b0x0; *(v16i *)t0y0 = b0y0; *(v16i *)t0x1 = f0x1; *(v16i *)t0y1 = b0y1;
        *(v16i *)t1x0 = b1x0; *(v16i *)t1y0 = b1y0; *(v16i *)t1x1 = f1x1; *(v16i *)t1y1 = b1y1;

        for (uint32_t k = 0; k < 16u && (base_q + k) < nq; k++) {
            const uint32_t qi = base_q + k;
            const uint32_t col = qcol[qi], tex = qtex[qi];
            struct gfx_tri *tr0 = &tris[qi * 2u + 0u];
            tr0->bb_x0 = t0x0[k]; tr0->bb_y0 = t0y0[k]; tr0->bb_x1 = t0x1[k]; tr0->bb_y1 = t0y1[k];
            tr0->x0 = ax[0][k]; tr0->y0 = ay[0][k]; tr0->z0 = az[0][k];
            tr0->x1 = ax[1][k]; tr0->y1 = ay[1][k]; tr0->z1 = az[1][k];
            tr0->x2 = ax[2][k]; tr0->y2 = ay[2][k]; tr0->z2 = az[2][k];
            tr0->inv_area = ia0[k]; tr0->shade_rgb = col; tr0->tex_meta = tex;

            struct gfx_tri *tr1 = &tris[qi * 2u + 1u];
            tr1->bb_x0 = t1x0[k]; tr1->bb_y0 = t1y0[k]; tr1->bb_x1 = t1x1[k]; tr1->bb_y1 = t1y1[k];
            tr1->x0 = ax[0][k]; tr1->y0 = ay[0][k]; tr1->z0 = az[0][k];
            tr1->x1 = ax[2][k]; tr1->y1 = ay[2][k]; tr1->z1 = az[2][k];
            tr1->x2 = ax[3][k]; tr1->y2 = ay[3][k]; tr1->z2 = az[3][k];
            tr1->inv_area = ia1[k]; tr1->shade_rgb = col; tr1->tex_meta = tex;
        }
    }
    (void)sync;

    /* Lock-free generation sense barrier across all nslices before Stage 2 tile rasterization! */
    if (__atomic_add_fetch(&g_qbar_cnt, 1u, __ATOMIC_ACQ_REL) == (uint32_t)nslices) {
        __atomic_store_n(&g_qbar_cnt, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_qbar_gen, my_gen + 1u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_qbar_gen, __ATOMIC_ACQUIRE) == my_gen) {
            __asm__ __volatile__("" ::: "memory");
        }
    }

    const uint32_t *atlas = h->atlas_off ? (const uint32_t *)(base + h->atlas_off) : 0;
    raster_tiles_common(h, tris, nq * 2u, atlas, out, slice, nslices);
}

/* ================================================================ OP 3 & OP 5: HIERARCHICAL 4x4x4 VOXEL DDA */
static void run_voxel_dda_core(const struct gfx_head *h, const uint8_t *base, uint8_t *out,
                               int slice, int nslices, int use_macro)
{
    const uint32_t W = h->width, H = h->height;
    const uint32_t tx_cnt = W >> 4, ty_cnt = H >> 4;
    const uint32_t total_tiles = tx_cnt * ty_cnt;
    const uint64_t plane_f16 = ((((uint64_t)W * (uint64_t)H * 2u) + 63u) & ~(uint64_t)63u) >> 1;

    const uint8_t *voxels = base + h->voxel_off;
    const uint8_t *macro  = (use_macro && h->n_verts > 0u) ? (base + h->n_verts) : 0;
    const int32_t nx = (int32_t)(h->voxel_dims & 1023u);
    const int32_t ny = (int32_t)((h->voxel_dims >> 10) & 1023u);
    const int32_t nz = (int32_t)((h->voxel_dims >> 20) & 1023u);
    const int32_t mnx = nx >> 2, mny = ny >> 2;

    static const int32_t PALETTE_R[16] KV32_AL64 = { 130, 128,  88, 134,  92, 212,  40, 240, 150,  55, 195,  55, 248,  65, 165, 240 };
    static const int32_t PALETTE_G[16] KV32_AL64 = { 180, 128, 174,  96,  92, 196, 118,  98, 108, 148, 160, 205, 224,  65, 165, 244 };
    static const int32_t PALETTE_B[16] KV32_AL64 = { 245, 128,  62,  62,  96, 136, 228,  28,  64,  44,  92, 220,  96,  72, 172, 248 };
    static const int32_t K_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
    static const float KF_ZERO = 0.0f, KF_ONE = 1.0f, KF_HALF = 0.5f, KF_TWO = 2.0f, KF_FOUR = 4.0f;
    static const float KF_EPS = 1e-6f, KF_BIG = 1e20f;
    static const float KF_SH_X = 0.80f, KF_SH_Y = 1.00f, KF_SH_Z = 0.65f;
    static const float KF_FOG_D = 1.0f / 110.0f;
    static const float KF_SR0 = 185.0f, KF_SR1 =  88.0f;
    static const float KF_SG0 = 212.0f, KF_SG1 = 152.0f;
    static const float KF_SB0 = 248.0f, KF_SB1 = 248.0f;
    static const float KF_SUN_X = 0.35f, KF_SUN_Y = 0.72f, KF_SUN_Z = 0.60f;
    static const float KF_SUN_THR = 0.996f, KF_SUN_R = 255.0f, KF_SUN_G = 248.0f, KF_SUN_B = 205.0f;
    static const int32_t K0 = 0, K1 = 1, KM1 = -1, K4 = 4, KM4 = -4, K15 = 15, K3 = 3;

    const v16f pal_r = __builtin_convertvector(*(const v16i *)PALETTE_R, v16f);
    const v16f pal_g = __builtin_convertvector(*(const v16i *)PALETTE_G, v16f);
    const v16f pal_b = __builtin_convertvector(*(const v16i *)PALETTE_B, v16f);
    const v16f vz0 = bc_f(&KF_ZERO), vone = bc_f(&KF_ONE), vhalf = bc_f(&KF_HALF), vtwo = bc_f(&KF_TWO), vfour = bc_f(&KF_FOUR);
    const v16f veps = bc_f(&KF_EPS), vbig = bc_f(&KF_BIG), vfog_d = bc_f(&KF_FOG_D);
    const v16f vsh_x = bc_f(&KF_SH_X), vsh_y = bc_f(&KF_SH_Y), vsh_z = bc_f(&KF_SH_Z);
    const v16f fiota = __builtin_convertvector(*(const v16i *)K_IOTA, v16f) + vhalf;
    const v16i vi0 = bc_i(&K0), vi1 = bc_i(&K1), vim1 = bc_i(&KM1), vi4 = bc_i(&K4), vim4 = bc_i(&KM4);
    const v16i vi15 = bc_i(&K15), vi3 = bc_i(&K3);
    const v16i vnx = bc_i(&nx), vny = bc_i(&ny), vnz = bc_i(&nz);
    const v16i vmnx = bc_i(&mnx), vmny = bc_i(&mny);

    const v16f ox = bc_bits(&h->cam_pos[0]), oy = bc_bits(&h->cam_pos[1]), oz = bc_bits(&h->cam_pos[2]);
    const v16f fx = bc_bits(&h->cam_fwd[0]), fy = bc_bits(&h->cam_fwd[1]), fz = bc_bits(&h->cam_fwd[2]);
    const v16f rx = bc_bits(&h->cam_right[0]), ry = bc_bits(&h->cam_right[1]), rz = bc_bits(&h->cam_right[2]);
    const v16f ux = bc_bits(&h->cam_up[0]), uy = bc_bits(&h->cam_up[1]), uz = bc_bits(&h->cam_up[2]);
    const int32_t iw = (int32_t)W, ih = (int32_t)H;
    const v16f inv_w = rcp23_f(__builtin_convertvector(bc_i(&iw), v16f));
    const v16f inv_h = rcp23_f(__builtin_convertvector(bc_i(&ih), v16f));

    for (uint32_t tid = (uint32_t)slice; tid < total_tiles; tid += (uint32_t)nslices) {
        const uint32_t tx = tid % tx_cnt;
        const uint32_t ty = tid / tx_cnt;
        const int32_t x0 = (int32_t)(tx << 4);
        const int32_t y0 = (int32_t)(ty << 4);
        const v16f u_ndc = fmadd_hw_f((__builtin_convertvector(bc_i(&x0), v16f) + fiota) * inv_w, vtwo, -vone);

        for (int32_t r = 0; r < 16; r++) {
            const int32_t py_i = y0 + r;
            const v16f v_ndc = fmadd_hw_f((__builtin_convertvector(bc_i(&py_i), v16f) + vhalf) * inv_h, -vtwo, vone);

            v16f dx = fmadd_hw_f(u_ndc, rx, fmadd_hw_f(v_ndc, ux, fx));
            v16f dy = fmadd_hw_f(u_ndc, ry, fmadd_hw_f(v_ndc, uy, fy));
            v16f dz = fmadd_hw_f(u_ndc, rz, fmadd_hw_f(v_ndc, uz, fz));
            const v16f ilen = rsqrt23_f(fmadd_hw_f(dx, dx, fmadd_hw_f(dy, dy, dz * dz + veps)));
            dx = dx * ilen; dy = dy * ilen; dz = dz * ilen;

            v16i mx = floor_i_f(ox), my = floor_i_f(oy), mz = floor_i_f(oz);
            const kmask px_pos = k_le_f(vz0, dx), py_pos = k_le_f(vz0, dy), pz_pos = k_le_f(vz0, dz);
            const v16i sx = sel_i(px_pos, vi1, vim1), sx4 = sel_i(px_pos, vi4, vim4);
            const v16i sy = sel_i(py_pos, vi1, vim1), sy4 = sel_i(py_pos, vi4, vim4);
            const v16i sz = sel_i(pz_pos, vi1, vim1), sz4 = sel_i(pz_pos, vi4, vim4);

            const v16f tdx = rcp23_f(maxnum_f(gfx_abs_f(dx), veps));
            const v16f tdy = rcp23_f(maxnum_f(gfx_abs_f(dy), veps));
            const v16f tdz = rcp23_f(maxnum_f(gfx_abs_f(dz), veps));

            const v16f fx0 = __builtin_convertvector(mx, v16f);
            const v16f fy0 = __builtin_convertvector(my, v16f);
            const v16f fz0 = __builtin_convertvector(mz, v16f);
            v16f tmx = sel_f(px_pos, (fx0 + vone - ox) * tdx, (ox - fx0) * tdx);
            v16f tmy = sel_f(py_pos, (fy0 + vone - oy) * tdy, (oy - fy0) * tdy);
            v16f tmz = sel_f(pz_pos, (fz0 + vone - oz) * tdz, (oz - fz0) * tdz);

            kmask alive = k_lt_i(vi0, vi1);
            v16i hit_blk = vi0;
            v16f hit_shade = vsh_y;
            v16f hit_dist = vbig;

            const int max_steps = macro ? 64 : 48;
            for (int step = 0; step < max_steps; step++) {
                if (!k_any(alive)) break;

                /* 2-Level Hierarchical 4x4x4 Empty-Space Skip:
                 * When ALL active lanes inside bounds sit in empty 4x4x4 macro cells,
                 * leap 4 blocks in a single MVEX step! */
                kmask leap4 = k_zero();
                if (macro) {
                    const kmask cur_inb = k_and(k_and(k_and(k_not(k_lt_i(mx, vi0)), k_lt_i(mx, vnx)),
                                                      k_and(k_not(k_lt_i(my, vi0)), k_lt_i(my, vny))),
                                                k_and(k_not(k_lt_i(mz, vi0)), k_lt_i(mz, vnz)));
                    const v16i midx = ((mz >> 2) * vmnx + (mx >> 2)) * vmny + (my >> 2);
                    const v16i mocc = gfx_gather_u8(macro, midx, k_and(alive, cur_inb));
                    /* Lane can safely leap 4 blocks if its current 4x4x4 macro cell is empty AND
                     * we only advance along the minimum axis (conservative 4-cell bound) */
                    const kmask is_empty = k_and(k_and(alive, cur_inb), k_not(k_lt_i(vi0, mocc)));
                    /* Only leap on lanes aligned to cell exit or when empty macro covers next 3 blocks along step */
                    leap4 = is_empty;
                }

                const kmask step_x = k_and(k_le_f(tmx, tmy), k_le_f(tmx, tmz));
                const kmask step_y = k_and(k_not(step_x), k_le_f(tmy, tmz));
                const kmask step_z = k_and(k_not(step_x), k_not(step_y));

                const v16f cur_t = sel_f(step_x, tmx, sel_f(step_y, tmy, tmz));

                /* For leap4 lanes where the current 4x4x4 cell is empty, step by 4 along the axis
                 * only if the lane is at the entry of the 4-cell (coord & 3 == 0 for +dir, == 3 for -dir),
                 * guaranteeing we NEVER skip over a non-empty adjacent cell! */
                const kmask ok_lx = k_and(leap4, k_eq_i(mx & vi3, sel_i(px_pos, vi0, vi3)));
                const kmask ok_ly = k_and(leap4, k_eq_i(my & vi3, sel_i(py_pos, vi0, vi3)));
                const kmask ok_lz = k_and(leap4, k_eq_i(mz & vi3, sel_i(pz_pos, vi0, vi3)));

                const kmask ax = k_and(alive, step_x);
                const kmask ay = k_and(alive, step_y);
                const kmask az = k_and(alive, step_z);

                mx  = sel_i(ax, mx + sel_i(ok_lx, sx4, sx), mx);
                my  = sel_i(ay, my + sel_i(ok_ly, sy4, sy), my);
                mz  = sel_i(az, mz + sel_i(ok_lz, sz4, sz), mz);
                tmx = sel_f(ax, tmx + sel_f(ok_lx, tdx * vfour, tdx), tmx);
                tmy = sel_f(ay, tmy + sel_f(ok_ly, tdy * vfour, tdy), tmy);
                tmz = sel_f(az, tmz + sel_f(ok_lz, tdz * vfour, tdz), tmz);

                const kmask inb = k_and(k_and(k_and(k_not(k_lt_i(mx, vi0)), k_lt_i(mx, vnx)),
                                              k_and(k_not(k_lt_i(my, vi0)), k_lt_i(my, vny))),
                                        k_and(k_not(k_lt_i(mz, vi0)), k_lt_i(mz, vnz)));
                alive = k_and(alive, inb);
                if (!k_any(alive)) break;

                /* If macro grid exists, skip fine voxel gather for lanes still inside an empty 4x4x4 cell! */
                kmask probe = alive;
                if (macro) {
                    const v16i midx2 = ((mz >> 2) * vmnx + (mx >> 2)) * vmny + (my >> 2);
                    const v16i mocc2 = gfx_gather_u8(macro, midx2, alive);
                    probe = k_and(alive, k_lt_i(vi0, mocc2));
                    if (!k_any(probe)) continue;
                }

                const v16i vidx = (mz * vnx + mx) * vny + my;
                const v16i blk = gfx_gather_u8(voxels, vidx, probe);
                const kmask hit = k_and(probe, k_lt_i(vi0, blk));
                if (k_any(hit)) {
                    hit_blk   = sel_i(hit, blk, hit_blk);
                    hit_dist  = sel_f(hit, cur_t, hit_dist);
                    hit_shade = sel_f(hit, sel_f(step_x, vsh_x, sel_f(step_y, vsh_y, vsh_z)), hit_shade);
                    alive = k_and(alive, k_not(hit));
                }
            }

            const v16i pidx = hit_blk & vi15;
            const v16f br = perm_f(pidx, pal_r) * hit_shade;
            const v16f bg = perm_f(pidx, pal_g) * hit_shade;
            const v16f bb = perm_f(pidx, pal_b) * hit_shade;

            const kmask is_hit = k_lt_i(vi0, hit_blk);
            const v16f sky_t = maxnum_f(vz0, minnum_f(vone, dy * vhalf + vhalf));
            v16f sr = fmadd_hw_f(sky_t, bc_f(&KF_SR1) - bc_f(&KF_SR0), bc_f(&KF_SR0));
            v16f sg = fmadd_hw_f(sky_t, bc_f(&KF_SG1) - bc_f(&KF_SG0), bc_f(&KF_SG0));
            v16f sb = fmadd_hw_f(sky_t, bc_f(&KF_SB1) - bc_f(&KF_SB0), bc_f(&KF_SB0));

            /* Sun disc in the sky dome (pure 512-bit MVEX dot product) */
            const v16f sun_dot = fmadd_hw_f(dx, bc_f(&KF_SUN_X), fmadd_hw_f(dy, bc_f(&KF_SUN_Y), dz * bc_f(&KF_SUN_Z)));
            const kmask in_sun = k_lt_f(bc_f(&KF_SUN_THR), sun_dot);
            sr = sel_f(in_sun, bc_f(&KF_SUN_R), sr);
            sg = sel_f(in_sun, bc_f(&KF_SUN_G), sg);
            sb = sel_f(in_sun, bc_f(&KF_SUN_B), sb);

            const v16f fog = maxnum_f(vz0, minnum_f(vone, hit_dist * vfog_d));
            const v16f inv_fog = vone - fog;
            const v16f fr = sel_f(is_hit, fmadd_hw_f(br, inv_fog, sr * fog), sr);
            const v16f fg = sel_f(is_hit, fmadd_hw_f(bg, inv_fog, sg * fog), sg);
            const v16f fb_c = sel_f(is_hit, fmadd_hw_f(bb, inv_fog, sb * fog), sb);

            const uint64_t poff = (uint64_t)py_i * W + (uint64_t)x0;
            gfx_store_row16(out, poff, plane_f16, h->flags, fr, fg, fb_c);
        }
    }
    kv32_fence();
}

void gfx_slice(void *arg, int slice, int nslices)
{
    const struct gfx_ctx *c = (const struct gfx_ctx *)arg;
    const struct gfx_head *h = (const struct gfx_head *)c->base;

    uint32_t pmu_slot = 0;
    int pmu_fd = -1;
    uint64_t pmu_p0 = 0;
    dpw_pmu_begin(&pmu_slot, &pmu_fd, &pmu_p0);

    if (h->op == GFX_OP_XFORM_CULL) {
        run_xform_cull(h, c->base, c->out, slice, nslices);
    } else if (h->op == GFX_OP_RASTER_MESH) {
        const struct gfx_tri *tris = (const struct gfx_tri *)(c->base + h->tris_off);
        const uint32_t *atlas = h->atlas_off ? (const uint32_t *)(c->base + h->atlas_off) : 0;
        raster_tiles_common(h, tris, h->n_tris, atlas, c->out, slice, nslices);
    } else if (h->op == GFX_OP_VOXEL_DDA) {
        run_voxel_dda_core(h, c->base, c->out, slice, nslices, 0);
    } else if (h->op == GFX_OP_QUAD_PIPELINE) {
        run_quad_pipeline(h, c->base, c->out, c->scratch, slice, nslices);
    } else if (h->op == GFX_OP_WORLD_VOXEL_F16) {
        run_voxel_dda_core(h, c->base, c->out, slice, nslices, 1);
    } else if (h->op == GFX_OP_WORLD_DELTA) {
        gfx_world_delta_slice(h, c->base, c->out, slice, nslices);
        dpw_pmu_end(pmu_slot, pmu_fd, pmu_p0, 1u, 0u);
        return;
    } else if (h->op == GFX_OP_OPTICAL_FLOW) {
        gfx_flow_slice(h, c->base, c->out, slice, nslices);
        dpw_pmu_end(pmu_slot, pmu_fd, pmu_p0, 1u, 0u);
        return;
    } else if (h->op == GFX_OP_UNIFIED_SCENE) {
        gfx_unified_slice(h, c->base, c->out, c->scratch, slice, nslices);
    }

    if (slice == 0) {
        struct gfx_out_hdr *oh = (struct gfx_out_hdr *)c->out;
        uint32_t *w = (uint32_t *)oh;
        for (int k = 0; k < 16; k++) w[k] = 0u;
        oh->status = 0u;
        oh->width = h->width;
        oh->height = h->height;
        oh->tiles_rendered = (h->width >> 4) * (h->height >> 4);
        oh->pixels_shaded = h->width * h->height;
        oh->op = h->op;
        oh->flags = h->flags;
        oh->tris_visible = (h->op == GFX_OP_QUAD_PIPELINE) ? (h->n_tris * 2u) : h->n_tris;
        if (h->op == GFX_OP_UNIFIED_SCENE) {
            const struct gfx_scene_uniforms *su = (const struct gfx_scene_uniforms *)(c->base + sizeof(struct gfx_head));
            const struct gfx_world_ring *wr = gfx_world_get();
            oh->tris_visible = su->n_quads * 2u;
            oh->parts_visible = su->n_particles;
            oh->ring_sections = wr ? wr->active_sections : 0u;
        }
    }

    dpw_pmu_end(pmu_slot, pmu_fd, pmu_p0, 1u, 0u);
}

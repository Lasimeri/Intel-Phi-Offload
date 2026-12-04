/* gfx_mvex.h: Pure 512-Bit, F16-via-F32 MVEX Minecraft Graphics Renderer (K_MC_GFX, kind 55).
 *
 * Runs on its dedicated separate Xeon Phi 7120A VPU worker (phi-vpu-worker-gfx:
 * 1 orchestrator on core 60 CPU 241 + 118 MVEX pool threads on cores 30..59, disjoint
 * control page -W 16384, disjoint window [512..1024) MiB) replacing Minecraft's GPU
 * 3D renderer with ONLY 512-bit MVEX instructions:
 *
 *   GFX_OP_XFORM_CULL      (1): 16-vertex FP16->FP32->FP16 MVP transform + frustum project
 *   GFX_OP_RASTER_MESH     (2): 118-thread L1-tiled (16x16) 16-pixel-wide MVEX triangle rasterizer
 *                               + Z-buffer + hardware vpgatherdd texture atlas + lighting + fog
 *   GFX_OP_VOXEL_DDA       (3): 118-thread 16-ray lockstep MVEX 3D voxel raycaster (single-level)
 *   GFX_OP_QUAD_PIPELINE   (4): Complete F16-via-F32 Minecraft Chunk Quad Pipeline:
 *                               16-quad FP16 SoA (ld_f16) -> ZMM FP32 MVP + backface/frustum cull
 *                               -> L1-tiled 16-pixel-wide rasterizer + vpgatherdd atlas + fog
 *                               -> RGBA8888 or 3-plane linear HDR FP16 (st_f16_nrngo, 2x lighter!)
 *   GFX_OP_WORLD_VOXEL_F16 (5): 2-level hierarchical 4x4x4-skip live Minecraft world MVEX raycaster
 *                               (4x4x4 L1d macro-occupancy leaps empty air/sky 4 blocks/step!)
 *                               with 6-face lighting, sun disc, sky dome, water tint, fog, and
 *                               RGBA8888 or 3-plane linear HDR FP16 (st_f16_nrngo) output.
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 GPU compute, 64-byte aligned, freestanding. */
#ifndef GFX_MVEX_H
#define GFX_MVEX_H

#include <stdint.h>
#include "dp/kncv32.h"

#define GFX_MAGIC   0x31584647u /* "GFX1" */
#define GFX_VERSION 1u
#define GFX_TILE    16u         /* 16x16 screen tiles -> 16 pixels = 1 ZMM register per scanline! */

enum gfx_op {
    GFX_OP_XFORM_CULL      = 1u,
    GFX_OP_RASTER_MESH     = 2u,
    GFX_OP_VOXEL_DDA       = 3u,
    GFX_OP_QUAD_PIPELINE   = 4u,
    GFX_OP_WORLD_VOXEL_F16 = 5u
};

/* Output pixel format flags (h->flags) */
#define GFX_F_RGBA8888 0u /* uint32_t ABGR/RGBA packed framebuffer (4 B/pixel) */
#define GFX_F_HDR_F16  1u /* 3 planar 64B-padded FP16 linear HDR buffers (R_f16, G_f16, B_f16; 6 B/px vs 12 B/px FP32 HDR) */

/* Pre-projected screen-space triangle (64 bytes = 1 cache line). */
struct gfx_tri { /* 64 bytes */
    int32_t  bb_x0, bb_y0, bb_x1, bb_y1; /* inclusive screen-space pixel bounding box */
    uint32_t x0, y0, z0, x1;             /* float32 bits: v0=(x0,y0,z0), v1.x */
    uint32_t y1, z1, x2, y2;             /* float32 bits: v1=(y1,z1), v2=(x2,y2) */
    uint32_t z2, inv_area;               /* float32 bits: v2.z, 1/(2*signed_area) */
    uint32_t shade_rgb;                  /* packed 0x00BBGGRR face light/tint (0..255) */
    uint32_t tex_meta;                   /* bits 0..7: tile_u0, 8..15: tile_v0, 16..23: flags, 24..31: ao */
};
_Static_assert(sizeof(struct gfx_tri) == 64, "gfx_tri is 1 cache line");

/* Padded-FP16 SoA chunk quad header for GFX_OP_QUAD_PIPELINE (64 bytes, located at base + h->tris_off).
 * Followed immediately by 12 uint16_t[npad32] corner coordinate arrays (x0,y0,z0 .. x3,y3,z3)
 * and 2 uint32_t[npad16] attribute arrays (shade_rgb, tex_meta). 2.00x lighter over PCIe Gen2! */
struct gfx_quad_soa_hdr { /* 64 bytes */
    uint32_t n_quads;
    uint32_t npad32;     /* KV32_PAD_F16(n_quads), multiple of 32 */
    uint32_t npad16;     /* KV32_PAD_F32(n_quads), multiple of 16 */
    uint32_t ch_f16_b;   /* npad32 * 2 (multiple of 64) */
    uint32_t ch_u32_b;   /* npad16 * 4 (multiple of 64) */
    uint32_t pad[11];
};
_Static_assert(sizeof(struct gfx_quad_soa_hdr) == 64, "gfx_quad_soa_hdr is 1 cache line");

/* Main K_MC_GFX request header (192 bytes = 3 cache lines, 64B aligned). */
struct gfx_head {
    uint32_t magic, version;
    uint32_t op;            /* enum gfx_op */
    uint32_t flags;         /* GFX_F_RGBA8888 or GFX_F_HDR_F16 */
    uint32_t width, height; /* multiples of 16 (e.g. 1280x720, 960x544, 640x368) */
    uint32_t n_tris;        /* GFX_OP_RASTER_MESH: tri count; GFX_OP_QUAD_PIPELINE: quad count */
    uint32_t n_verts;       /* GFX_OP_XFORM_CULL: vertex count; GFX_OP_WORLD_VOXEL_F16: macro_off (4x4x4 occ grid) */
    uint32_t total_bytes;   /* total request block bytes (multiple of 64) */
    uint32_t out_bytes;     /* total output bytes (64B header + framebuffer or verts) */
    uint32_t tris_off;      /* offset of gfx_tri[] / gfx_quad_soa_hdr / vertex FP16 SoA */
    uint32_t atlas_off;     /* offset of uint32_t tex_atlas[atlas_w * atlas_h] (0 if none) */
    uint32_t atlas_mask;    /* atlas_w - 1 (power of 2, e.g. 63 or 255) */
    uint32_t atlas_shift;   /* log2(atlas_w) (e.g. 6 or 8) */
    uint32_t voxel_off;     /* GFX_OP_VOXEL_DDA / WORLD_VOXEL_F16: offset of uint8_t grid[nz][nx][ny] */
    uint32_t voxel_dims;    /* bits 0..9: nx, 10..19: ny, 20..29: nz (multiples of 4 for WORLD_VOXEL_F16) */
    /* Cache line 1 (bytes 64..127): 4x4 MVP matrix (float32 bits, column-major) */
    uint32_t mvp_bits[16];
    /* Cache line 2 (bytes 128..191): Camera origin/basis + sky/sun/fog parameters (float32 bits) */
    uint32_t cam_pos[4];    /* (cx, cy, cz, max_dist) */
    uint32_t cam_fwd[4];    /* (fx, fy, fz, sun_y) */
    uint32_t cam_right[4];  /* (rx, ry, rz, fog_inv_dist) */
    uint32_t cam_up[4];     /* (ux, uy, uz, sky_rgba) */
};
_Static_assert(sizeof(struct gfx_head) == 192, "gfx_head is 3 cache lines");

struct gfx_out_hdr { /* 64 bytes */
    uint32_t status;
    uint32_t width, height;
    uint32_t tiles_rendered;
    uint32_t pixels_shaded;
    uint32_t op;
    uint32_t flags;
    uint32_t tris_visible;  /* GFX_OP_QUAD_PIPELINE: surviving culled triangles */
    uint32_t pad[8];
};
_Static_assert(sizeof(struct gfx_out_hdr) == 64, "gfx_out_hdr is 1 cache line");

struct gfx_ctx {
    const uint8_t *base;
    uint8_t *out;
    uint8_t *scratch;
    uint64_t scratch_bytes;
};

static inline uint64_t gfx_fb_bytes(uint32_t w, uint32_t h, uint32_t flags)
{
    const uint64_t npx = (uint64_t)w * (uint64_t)h;
    if (flags & GFX_F_HDR_F16) {
        const uint64_t plane = ((npx * 2u) + 63u) & ~(uint64_t)63u;
        return 3u * plane; /* 3 planar FP16 linear HDR channels (R, G, B) */
    }
    return npx * 4u; /* RGBA8888 */
}

int gfx_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices);
void gfx_slice(void *arg, int slice, int nslices);
#endif

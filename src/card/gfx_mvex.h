/* gfx_mvex.h: Complete Pure 512-Bit, F16-via-F32 MVEX Minecraft Graphics Engine (K_MC_GFX, kind 55).
 *
 * Runs exclusively on Xeon Phi 7120A Card 0 Partition 1 (phi-vpu-worker-gfx: 118 MVEX pool threads
 * on cores 30..59 + 1 orchestrator on core 60 CPU 241, -W 16384, [512..1024) MiB, >12 GiB GDDR5):
 *
 *   GFX_OP_XFORM_CULL      (1): 16-vertex FP16->FP32->FP16 MVP transform + frustum project
 *   GFX_OP_RASTER_MESH     (2): 118-thread L1-tiled (16x16) 16-pixel-wide MVEX triangle rasterizer
 *   GFX_OP_VOXEL_DDA       (3): Legacy single-level uint8 3D voxel raycaster
 *   GFX_OP_QUAD_PIPELINE   (4): Complete F16-via-F32 Minecraft Chunk Quad Pipeline
 *   GFX_OP_WORLD_VOXEL_F16 (5): Legacy 2-level 4x4x4 uint8 voxel raycaster
 *   GFX_OP_WORLD_DELTA     (6): Dirty 16x16x16 chunk-section delta upload into Partition 1's 269 MiB
 *                               2 MiB-hugepage GDDR5 toroidal 32x16x32 ring (512x256x512 blocks!)
 *                               with 118-thread parallel sec_occ/brick_occ bitmask & 4x4x4 LOD build
 *   GFX_OP_UNIFIED_SCENE   (7): Complete 6-Stage Pure 512-Bit MVEX Rendering Engine:
 *                               - Card-resident Morton-swizzled 32/16/8/4 mipmapped resource-pack
 *                                 texture atlas + PBR normal/roughness/emissive maps (WS slots 16..19)
 *                               - Single-gather packed u32 voxels (mat:12 | blk:4 | sky:4 | tint:8 | flg:4)
 *                               - 16^3 + 4^3 u32 bitmask empty-space skip + 4x4x4 far-field LOD
 *                               - Branchless 27-neighbor corner AO + 16-ray sun/moon shadow DDA
 *                               - GGX PBR specular + rain wetness + animated water Fresnel reflection &
 *                                 Beer-Lambert depth absorption + underwater caustics + foliage SSS
 *                               - Analytical Rayleigh/Mie sky + sun/moon/stars + 3D clouds + godrays
 *                               - In-L1d Z-tested hybrid quad overlay (non-cubes, entities, held item)
 *                               - In-L1d Z-tested MVEX particles + depth-occluded rain/snow weather
 *                               - Single non-temporal st_f16_nrngo flush to 3-plane linear HDR FP16!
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
    GFX_OP_WORLD_VOXEL_F16 = 5u,
    GFX_OP_WORLD_DELTA     = 6u,
    GFX_OP_UNIFIED_SCENE   = 7u,
    GFX_OP_OPTICAL_FLOW    = 8u  /* Adaptive 2x MVEX-OpticalFlow (AMD FSR 3 7-level pyramid + SAD search + mid vectors) */
};

/* Output pixel & mode flags (h->flags) */
#define GFX_F_RGBA8888       0u
#define GFX_F_HDR_F16        (1u << 0) /* 3 planar 64B-padded FP16 linear HDR buffers (R, G, B) */
#define GFX_F_WORLD_RESIDENT (1u << 1) /* Read voxels from Partition 1 persistent 269 MiB GDDR5 ring */

/* Persistent worldstore.c GDDR5 slot assignments on Partition 1 (WS_OP_PUT_PROG) */
#define GFX_SLOT_MAT_LUT        16u /* struct gfx_mat_entry[4096] (128 KiB) */
#define GFX_SLOT_ATLAS          17u /* Morton-swizzled 8 KiB tiles (2048 u32/tile, up to 4096 tiles) */
#define GFX_SLOT_PARTICLE_ATLAS 18u /* 256x256 RGBA8 particle sprite atlas (256 KiB) */
#define GFX_SLOT_BIOME_LUT      19u /* 256x4 u32 biome tint table: grass, foliage, water, sky (4 KiB) */

/* Morton Atlas tile layout: exactly 2048 uint32_t (8192 bytes, tile_id << 11) per sprite tile:
 *   [   0 .. 1023]: 32x32 Morton-swizzled Albedo RGBA8 (mip 0)
 *   [1024 .. 1279]: 16x16 Morton-swizzled Albedo RGBA8 (mip 1)
 *   [1280 .. 1343]:  8x8  Morton-swizzled Albedo RGBA8 (mip 2)
 *   [1344 .. 1359]:  4x4  Morton-swizzled Albedo RGBA8 (mip 3)
 *   [1536 .. 1791]: 16x16 Morton-swizzled PBR map (R=nx, G=ny, B=roughness, A=specular_emissive)
 *   [1792 .. 1855]:  8x8  Morton-swizzled PBR map (mip 1) */
#define GFX_ATLAS_TILE_SHIFT    11u
#define GFX_ATLAS_TILE_WORDS    2048u
#define GFX_ATLAS_OFF_MIP0      0u
#define GFX_ATLAS_OFF_MIP1      1024u
#define GFX_ATLAS_OFF_MIP2      1280u
#define GFX_ATLAS_OFF_MIP3      1344u
#define GFX_ATLAS_OFF_PBR0      1536u
#define GFX_ATLAS_OFF_PBR1      1792u
#define GFX_MAX_MATERIALS       4096u
#define GFX_PARTICLE_ATLAS_DIM  256u

/* Material flags (gfx_mat_entry.flags) */
#define MAT_F_OPAQUE       (1u << 0)
#define MAT_F_CUTOUT       (1u << 1)  /* Leaves, tall grass, glass panes: alpha < 128 continues DDA */
#define MAT_F_TRANSLUCENT  (1u << 2)  /* Stained glass, ice, slime, honey */
#define MAT_F_WATER        (1u << 3)  /* Animated ripples + Fresnel reflection + Beer-Lambert depth */
#define MAT_F_LAVA         (1u << 4)  /* Animated emissive magma */
#define MAT_F_EMISSIVE     (1u << 5)  /* Torches, glowstone, lanterns -> HDR linear radiance > 1.5 */
#define MAT_F_FOLIAGE_SSS  (1u << 6)  /* Backlit leaf subsurface scattering */
#define MAT_F_TINT_GRASS   (1u << 7)  /* Multiply albedo by biome grass tint */
#define MAT_F_TINT_FOLIAGE (1u << 8)  /* Multiply albedo by biome foliage tint */
#define MAT_F_TINT_WATER   (1u << 9)  /* Multiply albedo by biome water tint */
#define MAT_F_NON_CUBE     (1u << 10) /* Non-cube geometry rendered via hybrid quad pass */
#define MAT_F_SPECULAR     (1u << 11) /* Ore/metal/ice/polished stone specular highlight boost */

/* Shader feature flags (gfx_scene_uniforms.shader_flags) */
#define SH_TEXTURES        (1u << 0)
#define SH_LIGHTMAP        (1u << 1)
#define SH_AO              (1u << 2)
#define SH_SHADOWS         (1u << 3)
#define SH_SOFT_SHADOWS    (1u << 4)
#define SH_PBR             (1u << 5)
#define SH_WATER_REFL      (1u << 6)
#define SH_CLOUDS          (1u << 7)
#define SH_GODRAYS         (1u << 8)
#define SH_FOG             (1u << 9)
#define SH_WEATHER         (1u << 10)
#define SH_FOLIAGE_SSS     (1u << 11)
#define SH_AURORA          (1u << 12)
#define SH_STARS           (1u << 13)
#define SH_LUX_DESAT       (1u << 14)
#define SH_BORDER_FOG      (1u << 15)

#define SH_PRESET_FAST     (SH_TEXTURES | SH_LIGHTMAP | SH_AO | SH_FOG)
#define SH_PRESET_BALANCED (SH_TEXTURES | SH_LIGHTMAP | SH_AO | SH_SHADOWS | SH_PBR | \
                            SH_WATER_REFL | SH_CLOUDS | SH_FOG | SH_WEATHER | SH_FOLIAGE_SSS | \
                            SH_STARS | SH_LUX_DESAT | SH_BORDER_FOG)
#define SH_PRESET_ULTRA    (SH_PRESET_BALANCED | SH_SOFT_SHADOWS | SH_GODRAYS | SH_AURORA)
#define SH_PRESET_LUX      SH_PRESET_ULTRA

/* Toroidal GDDR5 3D Chunk-Section Ring geometry (32 x 16 x 32 sections = 512 x 256 x 512 blocks!) */
#define GFX_RING_SX        32u
#define GFX_RING_SY        16u
#define GFX_RING_SZ        32u
#define GFX_RING_SECS      (GFX_RING_SX * GFX_RING_SY * GFX_RING_SZ) /* 16,384 sections */

/* Packed single-gather uint32_t voxel encoding:
 *   bits  0..11: mat_id (0 = air, 1..4095 = block material ID)
 *   bits 12..15: block_light (0..15)
 *   bits 16..19: sky_light   (0..15)
 *   bits 20..27: biome_tint  (0..255 index into GFX_SLOT_BIOME_LUT)
 *   bits 28..31: vox_flags   (bit 28: fluid/waterlogged, bit 29: non_cube_skip) */
#define GFX_VOX_PACK(mat, blk, sky, tint, flg) \
    (((uint32_t)(mat) & 0xFFFu) | (((uint32_t)(blk) & 0xFu) << 12) | \
     (((uint32_t)(sky) & 0xFu) << 16) | (((uint32_t)(tint) & 0xFFu) << 20) | \
     (((uint32_t)(flg) & 0xFu) << 28))

/* Per-material descriptor in GFX_SLOT_MAT_LUT (32 bytes = 2 per cache line) */
struct gfx_mat_entry {
    uint16_t tile[6];       /* sprite tile index: 0:+X, 1:-X, 2:+Y, 3:-Y, 4:+Z, 5:-Z */
    uint32_t flags;         /* MAT_F_* */
    uint32_t fallback_abgr; /* average ABGR8 color for far LOD & fallback */
    uint8_t  emit_r, emit_g, emit_b, emit_lvl; /* HDR linear emission color + strength 0..15 */
    uint8_t  rough, metal, alpha_base, anim_frames;
    uint32_t lux_id;        /* Exact Lux v1.2 block.properties class ID (10100..10402) */
};
_Static_assert(sizeof(struct gfx_mat_entry) == 32, "gfx_mat_entry is 32 bytes");

/* Pre-projected screen-space triangle (64 bytes = 1 cache line). */
struct gfx_tri { /* 64 bytes */
    int32_t  bb_x0, bb_y0, bb_x1, bb_y1; /* inclusive screen-space pixel bounding box */
    uint32_t x0, y0, z0, x1;             /* float32 bits: v0=(x0,y0,z0), v1.x (z = linear view depth in UNIFIED) */
    uint32_t y1, z1, x2, y2;             /* float32 bits: v1=(y1,z1), v2=(x2,y2) */
    uint32_t z2, inv_area;               /* float32 bits: v2.z, 1/(2*signed_area) */
    uint32_t shade_rgb;                  /* packed 0x00BBGGRR face light/tint (0..255) */
    uint32_t tex_meta;                   /* UNIFIED: bits 0..11 tile_id, 12..15 flags, 16..23 u0, 24..31 v0 */
};
_Static_assert(sizeof(struct gfx_tri) == 64, "gfx_tri is 1 cache line");

/* Padded-FP16 SoA quad header (64 bytes).
 * Followed by 12 uint16_t[npad32] corner coordinate arrays (x0,y0,z0 .. x3,y3,z3)
 * and 2 uint32_t[npad16] attribute arrays (shade_rgb, tex_meta). */
struct gfx_quad_soa_hdr { /* 64 bytes */
    uint32_t n_quads;
    uint32_t npad32;     /* KV32_PAD_F16(n_quads), multiple of 32 */
    uint32_t npad16;     /* KV32_PAD_F32(n_quads), multiple of 16 */
    uint32_t ch_f16_b;   /* npad32 * 2 (multiple of 64) */
    uint32_t ch_u32_b;   /* npad16 * 4 (multiple of 64) */
    uint32_t pad[11];
};
_Static_assert(sizeof(struct gfx_quad_soa_hdr) == 64, "gfx_quad_soa_hdr is 1 cache line");

/* Padded-FP16 SoA particle billboard header (64 bytes).
 * Followed by 4 uint16_t[npad32] arrays (px, py, pz, size relative to origin_b)
 * and 3 uint32_t[npad16] arrays (rgba, uv_pack, flags_light). */
struct gfx_particle_soa_hdr { /* 64 bytes */
    uint32_t n_particles;
    uint32_t npad32;
    uint32_t npad16;
    uint32_t ch_f16_b;
    uint32_t ch_u32_b;
    uint32_t pad[11];
};
_Static_assert(sizeof(struct gfx_particle_soa_hdr) == 64, "gfx_particle_soa_hdr is 1 cache line");

/* Pre-projected screen-space particle billboard in scratch (32 bytes) */
struct gfx_part_proj {
    int32_t  bb_x0, bb_y0, bb_x1, bb_y1;
    uint32_t z_view;      /* float32 linear view depth */
    uint32_t rgba;        /* packed ABGR8 */
    uint32_t uv_pack;     /* u0:8 | v0:8 | du:8 | dv:8 in 256x256 particle atlas */
    uint32_t flags_light; /* bit 0: additive HDR; bits 4..7: blk; bits 8..11: sky */
};
_Static_assert(sizeof(struct gfx_part_proj) == 32, "gfx_part_proj is 32 bytes");

/* Dirty chunk-section delta request header (64 bytes, located at base + 192 for GFX_OP_WORLD_DELTA) */
struct gfx_world_delta_hdr {
    uint32_t n_sections;
    uint32_t dim_id;
    uint32_t clear_all;  /* 1 = clear entire toroidal GDDR5 ring before applying sections */
    uint32_t pad[13];
};
_Static_assert(sizeof(struct gfx_world_delta_hdr) == 64, "gfx_world_delta_hdr is 1 cache line");

/* Per-section delta entry header (64 bytes; if is_air == 0, followed immediately by 4096 uint32_t = 16384 B) */
struct gfx_sec_delta_entry {
    int32_t  cx, sy, cz; /* section coords: world_x = cx*16, world_y = sy*16, world_z = cz*16 */
    uint32_t is_air;     /* 1 = empty air section (0 payload bytes follow); 0 = 16384 B follow */
    uint32_t payload_off;/* byte offset from base to 4096 uint32_t packed voxels (0 if is_air) */
    uint32_t pad[11];
};
_Static_assert(sizeof(struct gfx_sec_delta_entry) == 64, "gfx_sec_delta_entry is 1 cache line");

/* Unified scene uniforms (256 bytes = 4 cache lines, located at base + 192 for GFX_OP_UNIFIED_SCENE) */
struct gfx_scene_uniforms {
    /* CL 0 (bytes 0..63): World anchor, shader flags, resident slot gens, overlay offsets */
    int32_t  origin_bx, origin_by, origin_bz;
    uint32_t dimension_id;       /* 0 = Overworld, 1 = Nether, 2 = End */
    uint32_t shader_flags;       /* SH_* bitmask */
    uint32_t mat_gen;            /* WS slot 16 generation (0 = use latest) */
    uint32_t atlas_gen;          /* WS slot 17 generation (0 = use latest) */
    uint32_t part_atlas_gen;     /* WS slot 18 generation (0 = use latest) */
    uint32_t biome_gen;          /* WS slot 19 generation (0 = use latest) */
    uint32_t max_ray_dist;       /* e.g. 160..384 blocks */
    uint32_t lod_start_dist;     /* switch to 4x4x4 macro LOD past this distance (e.g. 96..160) */
    uint32_t anim_tick;          /* integer animation frame counter (20 Hz MC tick) */
    uint32_t quads_off;          /* offset to gfx_quad_soa_hdr (0 if none) */
    uint32_t n_quads;
    uint32_t particles_off;      /* offset to gfx_particle_soa_hdr (0 if none) */
    uint32_t n_particles;
    /* CL 1 (bytes 64..127): Sun, sky zenith, sky horizon, fog */
    uint32_t sun_dir[4];         /* (sx, sy, sz, sun_elevation [-1..1]) float32 bits */
    uint32_t sun_col[4];         /* (sr, sg, sb, day_factor [0..1]) float32 bits */
    uint32_t sky_zenith[4];      /* (zr, zg, zb, fog_inv_dist) float32 bits */
    uint32_t sky_horizon[4];     /* (hr, hg, hb, world_time_sec) float32 bits */
    /* CL 2 (bytes 128..191): Weather, camera fractional origin, block outline target */
    uint32_t weather[4];         /* (rain_level, thunder_level, underwater_f, held_light_f) float32 bits */
    uint32_t cam_frac[4];        /* (cam_x - origin_bx, cam_y - origin_by, cam_z - origin_bz, tan_half_v) */
    int32_t  outline_bx, outline_by, outline_bz;
    uint32_t outline_flags;      /* bit 0: active; bits 1..4: break crack stage 0..9 */
    uint32_t cam_fwd_unit[4];    /* unit forward vector (fx, fy, fz, pixel_angle_rad) float32 bits */
    /* CL 3 (bytes 192..255): Cloud/water tuning + exact Lux v1.2 / Iris environment uniforms */
    uint32_t cloud_params[4];    /* (cloud_y_min, cloud_y_max, cloud_coverage, godray_strength) */
    uint32_t water_params[4];    /* (absorb_r, absorb_g, absorb_b, ripple_amp) */
    uint32_t lux_params[4];      /* (time_angle [0..1], eBS [0..1], blind_factor, night_vision) float32 bits */
    uint32_t lux_env[4];         /* [0]=nether_abgr, [1]=lux_flags(b0:water,b1:lava,b2:aurora,b3:snow), [2]=far_f32, [3]=gamma_f32 */
};
_Static_assert(sizeof(struct gfx_scene_uniforms) == 256, "gfx_scene_uniforms is 4 cache lines");

/* Main K_MC_GFX request header (192 bytes = 3 cache lines, 64B aligned). */
struct gfx_head {
    uint32_t magic, version;
    uint32_t op;            /* enum gfx_op */
    uint32_t flags;         /* GFX_F_* */
    uint32_t width, height; /* multiples of 16 (e.g. 1280x720, 960x544, 640x368) */
    uint32_t n_tris;        /* RASTER_MESH / QUAD_PIPELINE: tri/quad count */
    uint32_t n_verts;       /* XFORM_CULL: vert count; WORLD_VOXEL_F16: macro_off */
    uint32_t total_bytes;   /* total request block bytes (multiple of 64) */
    uint32_t out_bytes;     /* total output bytes (64B header + framebuffer or verts) */
    uint32_t tris_off;      /* offset of gfx_tri[] / gfx_quad_soa_hdr / vertex FP16 SoA */
    uint32_t atlas_off;     /* offset of inline tex_atlas (0 if none or resident) */
    uint32_t atlas_mask;    /* atlas_w - 1 */
    uint32_t atlas_shift;   /* log2(atlas_w) */
    uint32_t voxel_off;     /* VOXEL_DDA / WORLD_VOXEL_F16 / inline UNIFIED_SCENE voxel offset */
    uint32_t voxel_dims;    /* bits 0..9: nx, 10..19: ny, 20..29: nz */
    /* Cache line 1 (bytes 64..127): 4x4 MVP matrix (float32 bits, column-major, relative to origin_b in UNIFIED) */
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
    uint32_t tris_visible;  /* surviving culled triangles / sections updated */
    uint32_t parts_visible; /* surviving visible particles */
    uint32_t ring_sections; /* active non-empty sections resident in GDDR5 ring */
    uint32_t pad[6];
};
_Static_assert(sizeof(struct gfx_out_hdr) == 64, "gfx_out_hdr is 1 cache line");

struct gfx_ctx {
    const uint8_t *base;
    uint8_t *out;
    uint8_t *scratch;
    uint64_t scratch_bytes;
};

/* Persistent GDDR5 toroidal 3D chunk-section ring exposed by gfx_world.c */
struct gfx_sec_hdr {
    int32_t  cx, sy, cz;
    uint32_t flags; /* bit 0: valid, bit 1: non_empty, bit 2: has_water */
};

struct gfx_world_ring {
    int32_t  ready;
    uint32_t huge_backed;
    uint32_t dim_id;
    uint32_t active_sections;
    struct gfx_sec_hdr *hdr;       /* [GFX_RING_SECS] */
    uint32_t           *tag;       /* [GFX_RING_SECS] 64 KiB L2-hot packed (cx:10|cz:10|sy:8|flg:4) */
    uint32_t           *sec_occ;   /* [GFX_RING_SECS * 2] (64-bit brick occ split lo/hi) */
    uint32_t           *brick_occ; /* [GFX_RING_SECS * 128] (64-bit voxel occ per 4^3 brick) */
    uint32_t           *lod4;      /* [GFX_RING_SECS * 64] (dominant packed u32 per 4^3 brick) */
    uint32_t           *vox;       /* [GFX_RING_SECS * 4096] (256 MiB packed u32 voxels!) */
};

#define GFX_SEC_TAG(cx, sy, cz, flg) \
    (((((uint32_t)(cx)) & 0x3FFu) << 22) | ((((uint32_t)(cz)) & 0x3FFu) << 12) | \
     ((((uint32_t)(sy)) & 0xFFu) << 4) | (((uint32_t)(flg)) & 0x3u))

static inline uint64_t gfx_fb_bytes(uint32_t w, uint32_t h, uint32_t flags)
{
    const uint64_t npx = (uint64_t)w * (uint64_t)h;
    if (flags & GFX_F_HDR_F16) {
        const uint64_t plane = ((npx * 2u) + 63u) & ~(uint64_t)63u;
        return 3u * plane; /* 3 planar FP16 linear HDR channels (R, G, B) */
    }
    return npx * 4u; /* RGBA8888 */
}

/* Precomputed Lux v1.2 per-frame lighting & environment constants (128 B, 64B-aligned, zero x87). */
struct gfx_lux_env {
    uint32_t sun_x, sun_y, sun_z, sun_vis;
    uint32_t moon_vis, sun_h, moon_h, time_br;
    uint32_t light_r, light_g, light_b, rain;
    uint32_t moon_r, moon_g, moon_b, ebs;
    uint32_t amb_up_r, amb_up_g, amb_up_b, thunder;
    uint32_t nether_r, nether_g, nether_b, blind;
    uint32_t far_plane, night_vis, light_dx, light_dy;
    uint32_t light_dz, shadow_fade, lux_flags, dim_id;
} __attribute__((aligned(64)));

/* Adaptive 2x Optical-Flow Frame Generation ABI (GFX_OP_OPTICAL_FLOW = 8, Partition 1 118+1 MVEX cores).
 * Ported directly from MVEX-OpticalFlow (AMD FSR 3 7-level Q6 pyramid + 16x16 SAD search + 3x3 filter
 * + 4-candidate upscale + optional AMD 3x3 weighted smoothing + middle-instant bidirectional vectors). */
#define FLOW_F_RESET    (1u << 0) /* Reset double-buffered pyramid history (first frame / resize) */
#define FLOW_F_SMOOTH   (1u << 1) /* Apply AMD 3x3 weighted vector smoothing before mid-vector pick */
#define FLOW_F_ADAPTIVE (1u << 2) /* Compute adaptive recommend_gen verdict from scene-cut & motion stats */

struct gfx_flow_vec {
    int16_t x, y; /* Motion vector in field-resolution pixels (newer -> older; half applied each way at mid-frame) */
};
_Static_assert(sizeof(struct gfx_flow_vec) == 4, "gfx_flow_vec is 4 bytes");

/* Optical-flow request payload (64 bytes, located at base + sizeof(struct gfx_head) = base + 192). */
struct gfx_flow_req {
    uint32_t lw, lh;        /* Luma field width & height (multiples of 16, 64..1920 x 64..1088) */
    uint32_t flags;         /* FLOW_F_* */
    uint32_t luma_off;      /* 64B-aligned byte offset from base to lw * lh uint8_t luma bytes */
    uint32_t enough_bits;   /* float32 bits: Level-0 early-out SAD threshold (0 -> default 8192.0f) */
    uint32_t scene_l1_q16;  /* Scene-change L1 histogram threshold in Q16 (0 -> default 32768 = 0.50) */
    uint32_t pad[10];
};
_Static_assert(sizeof(struct gfx_flow_req) == 64, "gfx_flow_req is 1 cache line");

/* Optical-flow reply header (64 bytes at out + 0; followed at out + 64 by bw * bh struct gfx_flow_vec). */
struct gfx_flow_out_hdr {
    uint32_t status;        /* 0 = OK */
    uint32_t lw, lh;        /* Luma field dims */
    uint32_t bw, bh;        /* Block grid dims: (lw + 7) / 8, (lh + 7) / 8 */
    uint32_t has_prev;      /* 1 = >= 2 frames landed and mid vectors valid; 0 = first frame */
    uint32_t scene_changed; /* 1 = 9-section histogram L1 exceeded threshold (skip synthetic frame!) */
    uint32_t moved_blocks;  /* Count of blocks with non-zero mid vector */
    uint32_t total_blocks;  /* bw * bh */
    uint32_t avg_mag_q4;    /* Mean vector magnitude (Q4 fixed-point) over moved blocks */
    uint32_t recommend_gen; /* 1 = adaptive gate approves inserting generated mid-frame; 0 = skip */
    uint32_t pad[5];
};
_Static_assert(sizeof(struct gfx_flow_out_hdr) == 64, "gfx_flow_out_hdr is 1 cache line");

/* World ring, Optical-Flow & Lux v1.2 atmosphere module entry points */
int  gfx_world_check(const struct gfx_head *h, const uint8_t *base);
void gfx_world_delta_slice(const struct gfx_head *h, const uint8_t *base, uint8_t *out, int slice, int nslices);
const struct gfx_world_ring *gfx_world_get(void);

int  gfx_flow_check(const struct gfx_head *h, const uint8_t *base);
void gfx_flow_slice(const struct gfx_head *h, const uint8_t *base, uint8_t *out, int slice, int nslices);

void gfx_sin_v(const v16f *x, v16f *out);
void gfx_cos_v(const v16f *x, v16f *out);
void gfx_log2_v(const v16f *x, v16f *out);
void gfx_lux_compute_env(const struct gfx_scene_uniforms *u, struct gfx_lux_env *env);
void gfx_lux_sky_base(const v16f *dx, const v16f *dy, const v16f *dz, const struct gfx_lux_env *env,
                      v16f *out_r, v16f *out_g, v16f *out_b);
void gfx_lux_ambient(const v16f *nx, const v16f *ny, const v16f *nz, const struct gfx_lux_env *env,
                     v16f *out_r, v16f *out_g, v16f *out_b);
void gfx_eval_sky(const v16f *dx, const v16f *dy, const v16f *dz, const struct gfx_scene_uniforms *u,
                  v16f *out_r, v16f *out_g, v16f *out_b);
void gfx_eval_sky_lux(const v16f *dx, const v16f *dy, const v16f *dz, const v16f *dither,
                      const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                      v16f *out_r, v16f *out_g, v16f *out_b);
void gfx_eval_clouds(const v16f *ox, const v16f *oy, const v16f *oz,
                     const v16f *dx, const v16f *dy, const v16f *dz,
                     const v16f *hit_dist, kmask is_hit, const struct gfx_scene_uniforms *u,
                     v16f *io_r, v16f *io_g, v16f *io_b);
void gfx_eval_clouds_lux(const v16f *ox, const v16f *oy, const v16f *oz,
                         const v16f *dx, const v16f *dy, const v16f *dz,
                         const v16f *hit_dist, const v16f *dither, kmask is_hit,
                         const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                         v16f *io_r, v16f *io_g, v16f *io_b);
void gfx_eval_lux_fog(const v16f *dx, const v16f *dy, const v16f *dz, const v16f *dist,
                      const v16f *sky_r, const v16f *sky_g, const v16f *sky_b,
                      kmask any_geo, const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                      v16f *io_r, v16f *io_g, v16f *io_b);

int  gfx_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices);
void gfx_slice(void *arg, int slice, int nslices);
#endif
